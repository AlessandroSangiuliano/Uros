/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * ahci_probe -- a test module of chora, for an AHCI controller with two disks of
 * its own on it: that a command is slept for until its interrupt (#914), by
 * ahci_ports, which the module that serves disks is made of too (#966).
 *
 * 🔴 IT WRITES, SO IT KNOWS ITS DISKS BY THEIR SERIAL NUMBERS.  Those are the
 * harness's to give (run-x86_64.sh --ahci-probe), and a disk with any other is
 * left alone: every controller of the machine's that nobody else drives may be
 * given to this module, the one with somebody's files on it among them.
 *
 *   both	the controller opened with the first thing it asks for refused, then
 *		the second, until it opens whole, and closed: nothing that it had
 *		is left with it, on any of the ways out;
 *   fast	eight threads write and read back, 32 commands of up to 64 KiB
 *		each and each way, as many at a time as the disk holds: every
 *		byte is the one that was written, and the disk was asked no more
 *		often than it was given commands;
 *		a command whose interrupt is held back is found at its deadline,
 *		the disk asked once;
 *		one that the disk refuses, past its end, fails, and the next is
 *		carried out;
 *   slow	a disk that the harness holds to a command a second: a thread that
 *		reads from it sleeps for as long as it takes, and runs for next to
 *		none of it;
 *		and one that is given less time than that is told so when its time
 *		is up, by the clock.
 *
 * ⚠️ A test module: what it was asked to see and did not is a WRONG.  Its count of
 * those five is the last line of a boot of disks.conf.
 */

#include "ahci_ports.h"
#include "chora_module.h"

#include <mach.h>
#include <mach/mach_traps.h>		/* mach_thread_self() */
#include <mach/thread_info.h>
#include <mach/thread_switch.h>
#include <pthread.h>
#include <string.h>
#include <sys/timers.h>

#define FAST_SERIAL	"UROS-PROBE-FAST"
#define SLOW_SERIAL	"UROS-PROBE-SLOW"

#define THREADS		8
#define ROUNDS		32		/* writes each, and as many reads */
#define MOST_PAGES	16		/* of a command here */
#define COMMAND_MS	30000
#define HELD_MS		300
#define SLOW_READS	3
#define SHORT_MS	200		/* of the slow disk's second */

static struct ahci_hba	hba;

static long
ms_since(const struct timespec *t0)
{
	struct timespec	t;

	if (getclock(TIMEOFDAY, &t) != 0)
		return -1;
	return (long)(t.tv_sec - t0->tv_sec) * 1000
	       + (t.tv_nsec - t0->tv_nsec) / 1000000;
}

/* How long this thread has run, in microseconds, or -1. */
static long
ran_us(void)
{
	struct thread_basic_info	i;
	mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;
	mach_port_t			me = mach_thread_self();
	kern_return_t			kr;

	kr = thread_info(me, THREAD_BASIC_INFO, (thread_info_t)&i, &n);
	(void)mach_port_deallocate(mach_task_self(), me);
	return kr != KERN_SUCCESS ? -1
	       : (long)(i.user_time.seconds + i.system_time.seconds) * 1000000
		 + i.user_time.microseconds + i.system_time.microseconds;
}

static struct ahci_port *
with_serial(const char *serial)
{
	unsigned int	i;

	for (i = 0; i < hba.n; i++)
		if (hba.port[i].sectors != 0 &&
		    strcmp(hba.port[i].serial, serial) == 0)
			return &hba.port[i];
	return NULL;
}

/* ---- the ways out of opening the controller ---- */

static unsigned int
holds(const struct driver *d)
{
	return d->held.regions + d->held.buffers + d->held.interrupts;
}

/*
 * The tests that find a driver right all go by the one way in, and what is not
 * given back is not given back on the ways out: so each of them is taken.  With
 * the controller closed as this begins and as it ends.
 */
static int
gives_back(struct driver *d)
{
	unsigned int	k, had = 0, kept = 0, not_opened = 0;
	int		disks = -1, whole = 0, ok;

	for (k = 1; k < 32 && !whole; k++) {
		(void)driver_refuse(d, k);
		disks = ahci_open(&hba, d);
		whole = driver_refuse(d, 0) != 0;	/* not come to the k-th */
		had = holds(d);
		if (disks < 0) {
			not_opened++;
			kept += had;
		} else {
			ahci_close(&hba);	/* it did without, or had it all */
			kept += holds(d);
		}
	}
	/* The registers, the interrupt and the ports' memory, at the least. */
	ok = whole && disks > 0 && not_opened >= 3 && had >= 3 && kept == 0;
	driver_log(d, "%sthe controller opened %u times, each time with the next "
		   "thing it asks for refused: %u times it was not, and the last it "
		   "had all %u of them; %u were kept (#914)", ok ? "" : "WRONG -- ",
		   k - 1, not_opened, had, kept);
	return ok;
}

/* ---- eight threads on the fast disk ---- */

struct writer {
	struct ahci_port	*p;
	unsigned int		me;
	unsigned int		wrong;		/* words read back that were not */
	kern_return_t		kr;		/* the first refusal */
};

/* A word that no other place, thread or round has. */
static uint64_t
word(unsigned int me, unsigned int round, unsigned int i)
{
	return ((uint64_t)(me + 1) << 48 | (uint64_t)round << 32 | i)
	       * 0x9E3779B97F4A7C15ull;
}

static void *
writes_and_reads(void *arg)
{
	struct writer		*w = arg;
	struct ahci_port	*p = w->p;
	struct driver		*d = p->hba->d;
	struct driver_dma	buf;
	uint64_t		pages[MOST_PAGES], lba;
	volatile uint64_t	*at;
	unsigned int		round, i, n, words, way;
	unsigned int		a_page = AHCI_PAGE / p->sector_bytes;

	w->kr = driver_dma_alloc(d, MOST_PAGES * AHCI_PAGE, &buf);
	if (w->kr != KERN_SUCCESS)
		return NULL;
	at = (volatile uint64_t *)buf.va;
	for (i = 0; i < MOST_PAGES; i++)
		pages[i] = buf.device_addr + i * AHCI_PAGE;

	/* First all of the writes and then the reads, so that what is read was
	 * under other commands, of this thread's and of the others'. */
	for (way = 0; way < 2 && w->kr == KERN_SUCCESS; way++)
		for (round = 0; round < ROUNDS && w->kr == KERN_SUCCESS; round++) {
			n = 1 + (round * 7 + w->me) % MOST_PAGES;
			lba = (uint64_t)(w->me * ROUNDS + round) * MOST_PAGES
			      * a_page;
			words = n * AHCI_PAGE / 8;
			for (i = 0; i < words; i++)
				at[i] = way == 0 ? word(w->me, round, i) : 0;
			w->kr = ahci_move(p, lba, n * a_page, pages, way == 0,
					  COMMAND_MS);
			for (i = 0; way == 1 && i < words; i++)
				w->wrong += at[i] != word(w->me, round, i);
		}
	if (w->kr != KERN_OPERATION_TIMED_OUT)
		driver_dma_free(d, &buf);
	return NULL;
}

static int
many(struct driver *d, struct ahci_port *p)
{
	struct driver_commands_count	was = p->commands.count, *is;
	struct writer			w[THREADS];
	pthread_t			t[THREADS];
	unsigned int			i, n = 0, wrong = 0;
	kern_return_t			kr = KERN_SUCCESS;
	struct timespec			t0;
	int				ok;

	(void)getclock(TIMEOFDAY, &t0);
	for (i = 0; i < THREADS; i++) {
		w[n] = (struct writer){ .p = p, .me = i, .kr = KERN_FAILURE };
		if (pthread_create(&t[n], NULL, writes_and_reads, &w[n]) == 0)
			n++;
	}
	for (i = 0; i < n; i++) {
		(void)pthread_join(t[i], NULL);
		wrong += w[i].wrong;
		if (kr == KERN_SUCCESS)
			kr = w[i].kr;
	}
	is = &p->commands.count;
	ok = n == THREADS && kr == KERN_SUCCESS && wrong == 0 &&
	     is->given - was.given == THREADS * ROUNDS * 2 &&
	     is->looks - was.looks <= is->given - was.given &&
	     is->at_deadline == was.at_deadline;
	driver_log(d, "%s%u threads gave the disk %u commands, %u at a time at the "
		   "most, in %ld ms: 0x%x, %u words read back wrong, %u waited out, "
		   "the disk asked %u times (#914)", ok ? "" : "WRONG -- ", n,
		   (unsigned)(is->given - was.given), p->depth, ms_since(&t0), kr,
		   wrong, (unsigned)(is->at_deadline - was.at_deadline),
		   (unsigned)(is->looks - was.looks));
	return ok;
}

/* ---- one command at a time ---- */

static int
held_back(struct driver *d, struct ahci_port *p, const uint64_t *page)
{
	struct driver_commands_count	was = p->commands.count;
	struct timespec			t0;
	kern_return_t			kr;
	unsigned int			looks;
	long				took;
	int				ok;

	ahci_hold_interrupts(p, 1);
	(void)getclock(TIMEOFDAY, &t0);
	kr = ahci_move(p, 0, AHCI_PAGE / p->sector_bytes, page, 0, HELD_MS);
	took = ms_since(&t0);
	looks = p->commands.count.looks - was.looks;
	ahci_hold_interrupts(p, 0);
	ok = kr == KERN_SUCCESS && looks == 1 && took >= HELD_MS &&
	     p->commands.count.at_deadline == was.at_deadline + 1;
	driver_log(d, "%sa read whose interrupt was held back: 0x%x after %ld ms, of "
		   "%d, the disk asked %u time%s (#914)", ok ? "" : "WRONG -- ", kr,
		   took, HELD_MS, looks, looks == 1 ? "" : "s");
	return ok;
}

/* A read past the end, which ahci_move() would not give: the disk's to refuse. */
static int
refused(struct driver *d, struct ahci_port *p, const uint64_t *page)
{
	struct ahci_port	was = *p;
	kern_return_t		past, next;
	uint32_t		is, tfd;
	int			ok;

	p->sectors += 1024;
	past = ahci_move(p, was.sectors + 8, AHCI_PAGE / p->sector_bytes, page, 0,
			 COMMAND_MS);
	p->sectors = was.sectors;
	is = p->error.is;
	tfd = p->error.tfd;
	next = ahci_move(p, 0, AHCI_PAGE / p->sector_bytes, page, 0, COMMAND_MS);
	ok = past == KERN_FAILURE && next == KERN_SUCCESS;
	driver_log(d, "%sa read past the end of the disk: 0x%x, PxIS 0x%08x and "
		   "PxTFD 0x%08x, and the one after it 0x%x (#914)",
		   ok ? "" : "WRONG -- ", past, (unsigned)is, (unsigned)tfd, next);
	return ok;
}

/*
 * The harness holds this disk to a command a second, so all but the first of
 * these last about one.  What is judged is what the thread did meanwhile.
 */
static int
slow(struct driver *d, struct ahci_port *p, const uint64_t *page)
{
	struct driver_commands_count	was = p->commands.count;
	struct timespec			t0;
	kern_return_t			kr = KERN_SUCCESS, brief;
	unsigned int			i, looks;
	long				took, ran, waited;
	int				ok;

	ran = ran_us();
	(void)getclock(TIMEOFDAY, &t0);
	for (i = 0; i < SLOW_READS && kr == KERN_SUCCESS; i++)
		kr = ahci_move(p, i * 64, AHCI_PAGE / p->sector_bytes, page, 0,
			       COMMAND_MS);
	took = ms_since(&t0);
	ran = ran_us() - ran;
	looks = p->commands.count.looks - was.looks;
	ok = kr == KERN_SUCCESS && took >= 1000 && looks <= SLOW_READS &&
	     ran >= 0 && ran < took * 1000 / 20;
	driver_log(d, "%s%u reads of a disk that takes its time: 0x%x in %ld ms, of "
		   "which this thread ran for %ld us, and the disk was asked %u "
		   "times (#914)", ok ? "" : "WRONG -- ", i, kr, took, ran, looks);

	(void)getclock(TIMEOFDAY, &t0);
	brief = ahci_move(p, 640, AHCI_PAGE / p->sector_bytes, page, 0, SHORT_MS);
	waited = ms_since(&t0);
	if (brief != KERN_OPERATION_TIMED_OUT || waited < SHORT_MS) {
		driver_log(d, "WRONG -- a read given %d ms of a disk that takes a "
			   "second: 0x%x after %ld (#914)", SHORT_MS, brief,
			   waited);
		return 0;
	}
	/* It ends all the same, and its interrupt finds nobody: then another. */
	(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 2000);
	kr = ahci_move(p, 0, AHCI_PAGE / p->sector_bytes, page + 1, 0, COMMAND_MS);
	driver_log(d, "%sa read given %d ms of a disk that takes a second: 0x%x "
		   "after %ld ms by the clock, %u slot lost, and the one after it "
		   "0x%x (#914)", kr == KERN_SUCCESS ? "" : "WRONG -- ", SHORT_MS,
		   brief, waited, (unsigned)p->commands.count.late, kr);
	return ok && kr == KERN_SUCCESS;
}

static int
ahci_probe_attach(struct driver *d)
{
	struct ahci_port	*fast, *drowsy;
	struct driver_dma	buf;
	uint64_t		pages[2];
	int			disks = ahci_open(&hba, d), right = 0;

	if (disks > 0 && with_serial(FAST_SERIAL) != NULL) {
		ahci_close(&hba);
		right = gives_back(d);
		disks = ahci_open(&hba, d);
	}
	if (disks < 0) {
		driver_log(d, "WRONG -- the controller was not opened (#914)");
		return -1;
	}
	fast = with_serial(FAST_SERIAL);
	drowsy = with_serial(SLOW_SERIAL);
	if (fast == NULL && drowsy == NULL) {
		/* Held, idle, rather than refused: the HAL would start this module
		 * on it again and again. */
		driver_log(d, "%d disks here and none of the probe's: nothing was "
			   "read from them or written to them", disks);
		return 0;
	}
	if (fast == NULL || drowsy == NULL ||
	    driver_dma_alloc(d, 2 * AHCI_PAGE, &buf) != KERN_SUCCESS) {
		driver_log(d, "WRONG -- one of the probe's two disks, or memory for "
			   "it, is missing (#914)");
		ahci_close(&hba);
		return -1;
	}
	pages[0] = buf.device_addr;
	pages[1] = buf.device_addr + AHCI_PAGE;
	right += many(d, fast) + held_back(d, fast, pages)
		 + refused(d, fast, pages) + slow(d, drowsy, pages);
	/* The slow disk was given up on in the middle of a read: its page may be
	 * written until the controller is reset, and is given back after that. */
	ahci_close(&hba);
	driver_dma_free(d, &buf);
	if (holds(d) != 0) {
		driver_log(d, "WRONG -- closed, and %u things of its are kept "
			   "(#914)", holds(d));
		right = 0;
	}
	/* The run's last line, and the module stays: refused, the HAL would start
	 * it again and again. */
	driver_log(d, "%d of 5 questions of its disks passed%s", right,
		   right == 5 ? "" : " -- WRONG");
	return 0;
}

/* Any AHCI controller. */
CHORA_DRIVES(CHORA_DRIVES_PCI_CLASS(0x010601, 0xffffff));

const struct chora_module_ops ahci_probe_chora_ops = {
	.name	= "ahci_probe",
	.attach	= ahci_probe_attach,
};
