/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/* disk_probe.c -- see disk_probe.h. */

#include "disk_probe.h"

#include <mach.h>
#include <mach/mach_traps.h>		/* mach_thread_self() */
#include <mach/thread_info.h>
#include <mach/thread_switch.h>
#include <pthread.h>
#include <string.h>
#include <sys/timers.h>

#define THREADS		8
#define ROUNDS		32		/* writes each, and as many reads */
#define MOST_PAGES	16		/* of a command here */
#define COMMAND_MS	30000
#define HELD_MS		300
#define SLOW_MS		1500		/* of a slow disk, to judge by, */
#define SLOW_READS	20		/* and the reads to find them in */
#define SHORT_MS	200		/* of the slow disk's second */
#define SHORT_READS	8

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

/* ---- the ways out of opening ---- */

unsigned int
probe_holds(const struct driver *d)
{
	return d->held.regions + d->held.buffers + d->held.interrupts;
}

/*
 * The tests that find a driver right all go by the one way in, and what is not
 * given back is not given back on the ways out: so each of them is taken.
 */
int
probe_gives_back(const struct probed_opening *o)
{
	struct driver	*d = o->d;
	unsigned int	k, had = 0, kept = 0, not_opened = 0;
	int		opened = -1, whole = 0, ok;

	for (k = 1; k < 32 && !whole; k++) {
		(void)driver_refuse(d, k);
		opened = o->open(o->what);
		whole = driver_refuse(d, 0) != 0;	/* not come to the k-th */
		had = probe_holds(d);
		if (opened < 0) {
			not_opened++;
			kept += had;
		} else {
			o->close(o->what);	/* it did without, or had it all */
			kept += probe_holds(d);
		}
	}
	/* Its registers, its interrupt and its commands' memory, at the least. */
	ok = whole && opened > 0 && not_opened >= 3 && had >= 3 && kept == 0;
	driver_log(d, "%sthe controller opened %u times, each time with the next "
		   "thing it asks for refused: %u times it was not, and the last it "
		   "had all %u of them; %u were kept (#914)", ok ? "" : "WRONG -- ",
		   k - 1, not_opened, had, kept);
	return ok;
}

/* ---- eight threads on the fast disk ---- */

struct writer {
	const struct probed_disk *k;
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
	const struct probed_disk *k = w->k;
	struct driver		*d = k->d;
	struct driver_dma	buf;
	uint64_t		pages[MOST_PAGES], lba;
	volatile uint64_t	*at;
	unsigned int		round, i, n, words, way;
	unsigned int		a_page = PROBE_PAGE / k->sector_bytes;

	w->kr = driver_dma_alloc(d, MOST_PAGES * PROBE_PAGE, &buf);
	if (w->kr != KERN_SUCCESS)
		return NULL;
	at = (volatile uint64_t *)buf.va;
	for (i = 0; i < MOST_PAGES; i++)
		pages[i] = buf.device_addr + i * PROBE_PAGE;

	/* First all of the writes and then the reads, so that what is read was
	 * under other commands, of this thread's and of the others'. */
	for (way = 0; way < 2 && w->kr == KERN_SUCCESS; way++)
		for (round = 0; round < ROUNDS && w->kr == KERN_SUCCESS; round++) {
			n = 1 + (round * 7 + w->me) % MOST_PAGES;
			lba = (uint64_t)(w->me * ROUNDS + round) * MOST_PAGES
			      * a_page;
			words = n * PROBE_PAGE / 8;
			for (i = 0; i < words; i++)
				at[i] = way == 0 ? word(w->me, round, i) : 0;
			w->kr = k->move(k->disk, lba, n * a_page, pages,
					way == 0, COMMAND_MS);
			for (i = 0; way == 1 && i < words; i++)
				w->wrong += at[i] != word(w->me, round, i);
		}
	if (w->kr != KERN_OPERATION_TIMED_OUT)
		driver_dma_free(d, &buf);
	else
		driver_dma_leave(d, &buf);
	return NULL;
}

int
probe_many(const struct probed_disk *k)
{
	struct driver_commands_count	was = k->commands->count, *is;
	struct writer			w[THREADS];
	pthread_t			t[THREADS];
	unsigned int			i, n = 0, wrong = 0;
	kern_return_t			kr = KERN_SUCCESS;
	struct timespec			t0;
	int				ok;

	(void)getclock(TIMEOFDAY, &t0);
	for (i = 0; i < THREADS; i++) {
		w[n] = (struct writer){ .k = k, .me = i, .kr = KERN_FAILURE };
		if (pthread_create(&t[n], NULL, writes_and_reads, &w[n]) == 0)
			n++;
	}
	for (i = 0; i < n; i++) {
		(void)pthread_join(t[i], NULL);
		wrong += w[i].wrong;
		if (kr == KERN_SUCCESS)
			kr = w[i].kr;
	}
	is = &k->commands->count;
	ok = n == THREADS && kr == KERN_SUCCESS && wrong == 0 &&
	     is->given - was.given == THREADS * ROUNDS * 2 &&
	     is->looks - was.looks <= is->given - was.given &&
	     is->at_deadline == was.at_deadline;
	driver_log(k->d, "%s%u threads gave the disk %u commands, %u at a time at the "
		   "most, in %ld ms: 0x%x, %u words read back wrong, %u waited out, "
		   "the disk asked %u times (#914)", ok ? "" : "WRONG -- ", n,
		   (unsigned)(is->given - was.given), k->commands->n,
		   ms_since(&t0), kr,
		   wrong, (unsigned)(is->at_deadline - was.at_deadline),
		   (unsigned)(is->looks - was.looks));
	return ok;
}

/* ---- one command at a time ---- */

int
probe_held_back(const struct probed_disk *k, const uint64_t *page)
{
	struct driver_commands_count	was = k->commands->count;
	struct timespec			t0;
	kern_return_t			kr;
	unsigned int			looks;
	long				took;
	int				ok;

	k->hold(k->disk, 1);
	(void)getclock(TIMEOFDAY, &t0);
	kr = k->move(k->disk, 0, PROBE_PAGE / k->sector_bytes, page, 0, HELD_MS);
	took = ms_since(&t0);
	looks = k->commands->count.looks - was.looks;
	k->hold(k->disk, 0);
	ok = kr == KERN_SUCCESS && looks == 1 && took >= HELD_MS &&
	     k->commands->count.at_deadline == was.at_deadline + 1;
	driver_log(k->d, "%sa read whose interrupt was held back: 0x%x after %ld ms, of "
		   "%d, the disk asked %u time%s (#914)", ok ? "" : "WRONG -- ", kr,
		   took, HELD_MS, looks, looks == 1 ? "" : "s");
	return ok;
}

/* A read past the end, the disk's to refuse; and the next one is carried out. */
int
probe_refused(const struct probed_disk *k, const uint64_t *page)
{
	kern_return_t	past, next;
	char		said[64] = "";
	int		ok;

	past = k->read_past(k->disk, page, COMMAND_MS);
	k->said(k->disk, said, sizeof said);
	next = k->move(k->disk, 0, PROBE_PAGE / k->sector_bytes, page, 0,
		       COMMAND_MS);
	ok = past == KERN_FAILURE && next == KERN_SUCCESS;
	driver_log(k->d, "%sa read past the end of the disk: 0x%x, %s, and the one "
		   "after it 0x%x (#914)", ok ? "" : "WRONG -- ", past, said, next);
	return ok;
}

/*
 * The harness holds this disk to a command a second, so a few of these last as many
 * seconds, and what is judged is what the thread did meanwhile.  That it is slow is
 * the harness's word and not the driver's: QEMU lets its limits go for a moment as
 * another disk of its is reset, and the reads go on until there has been time
 * enough to judge by.
 */
int
probe_slow(const struct probed_disk *k, const uint64_t *pages)
{
	struct driver_commands_count	was = k->commands->count;
	struct timespec			t0;
	kern_return_t			kr = KERN_SUCCESS;
	unsigned int			i, looks;
	long				took = 0, ran;
	int				ok;

	ran = ran_us();
	(void)getclock(TIMEOFDAY, &t0);
	for (i = 0; i < SLOW_READS && took < SLOW_MS && kr == KERN_SUCCESS; i++) {
		kr = k->move(k->disk, i * 64, PROBE_PAGE / k->sector_bytes, pages,
			     0, COMMAND_MS);
		took = ms_since(&t0);
	}
	ran = ran_us() - ran;
	looks = k->commands->count.looks - was.looks;
	if (kr == KERN_SUCCESS && took < SLOW_MS) {
		driver_log(k->d, "NOT ASKED -- %u reads of the slow disk took %ld "
			   "ms, and none of them its second (#914)", i, took);
		return 0;
	}
	ok = kr == KERN_SUCCESS && looks <= i && ran >= 0 &&
	     ran < took * 1000 / 20;
	driver_log(k->d, "%s%u reads of a disk that takes its time: 0x%x in %ld ms, "
		   "of which this thread ran for %ld us, and the disk was asked %u "
		   "times (#914)", ok ? "" : "WRONG -- ", i, kr, took, ran, looks);
	return ok;
}

int
probe_late(const struct probed_disk *k, const uint64_t *pages)
{
	uint32_t	was = k->commands->count.late;
	struct timespec	t0;
	kern_return_t	brief = KERN_SUCCESS, next;
	unsigned int	i;
	long		waited = 0;
	int		ok;

	/* Until one is not done in its time, as probe_slow() says. */
	for (i = 0; i < SHORT_READS && brief == KERN_SUCCESS; i++) {
		(void)getclock(TIMEOFDAY, &t0);
		brief = k->move(k->disk, 640, PROBE_PAGE / k->sector_bytes, pages,
				0, SHORT_MS);
		waited = ms_since(&t0);
	}
	if (brief == KERN_SUCCESS) {
		driver_log(k->d, "NOT ASKED -- %u reads of the slow disk were each "
			   "done in %d ms (#914)", i, SHORT_MS);
		return 0;
	}
	/* It ends all the same, and its interrupt finds nobody: then another. */
	(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 2000);
	next = k->move(k->disk, 0, PROBE_PAGE / k->sector_bytes, pages + 1, 0,
		       COMMAND_MS);
	ok = brief == KERN_OPERATION_TIMED_OUT && waited >= SHORT_MS &&
	     next == KERN_SUCCESS && k->commands->count.late == was + 1;
	driver_log(k->d, "%sa read given %d ms of a disk that takes a second: 0x%x "
		   "after %ld ms by the clock, %u slot lost, and the one after it "
		   "0x%x (#914)", ok ? "" : "WRONG -- ", SHORT_MS, brief, waited,
		   (unsigned)(k->commands->count.late - was), next);
	return ok;
}
