/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Two tasks claim the same I/O range at the same instant, many times, and
 * exactly one of them must win every time (#538).
 *
 * ── Why a test and not twenty green boots ──
 *
 * A torn table is rare by nature.  #511's specimen -- `claimed by task 0x0'
 * -- appeared twice in ten boots only once a claim entry had grown seven
 * times bigger, and before that in none of eighty.  So the evidence that the
 * writers are serialised has to be a PRESENCE: a program that puts two
 * processors on the same slot on purpose, over and over, and reports the
 * count.  Twenty boots that happened not to collide say nothing (#538,
 * done-when 7).
 *
 * ── What it does ──
 *
 * The same binary runs twice, as `a' and as `b', from bootstrap.conf.  Each
 * registers a port under its name and finds the other's.  Then, for every
 * round: both send READY and wait for the other's READY -- a barrier that
 * puts the two claims as close together as two tasks can be put -- both call
 * device_io_port_claim() on the same eight ports, both exchange their results
 * WHILE STILL HOLDING whatever they got, and only then does the winner give
 * the range back.  `a' judges: one KERN_SUCCESS and one KERN_NO_ACCESS is a
 * round that behaved; two successes is the table torn -- two tasks holding
 * one range at once; two refusals is a range nobody could take, which is the
 * retire-after-grace gone wrong.
 *
 * 🔥 THE ORDER OF RELEASE AND EXCHANGE IS THE TEST.  The first version had
 * the winner release BEFORE the exchange, and on one processor -- where the
 * two claims are serialised by the scheduler -- the second claimant found the
 * range free and won too: four hundred rounds, four hundred "torn", and not
 * one of them was.  A test that cannot tell "both held it at once" from "both
 * held it in turn" is a test of the scheduler.
 *
 * ⚠️ The range is COM3's, 0x3E8..0x3EF, and it is never touched -- claimed
 * and released only.  COM1 is uart.so's and would refuse both (#497); COM2
 * is char_test's control port.
 *
 * ── The third word (#563) ──
 *
 * On one processor the two claims are serialised by the scheduler, and a
 * run that never collided has not asked the question.  So with fewer than
 * two processors available and nothing wrong observed, the race arm says
 * NOT ASKED; with two or more it says PASS or WRONG.  The default harness
 * boots one processor, so a default boot reads NOT ASKED here, which is the
 * truth and not a failure; `run-x86_64.sh 180 -smp 4' asks it.
 *
 * ── And one question that is not a race (#577) ──
 *
 * Arm [4], asked by `a' alone after the rounds, on any number of processors:
 * a legacy claim inside the I/O window of a PCI device another task holds is
 * refused.  It lives here because this is the program that claims legacy
 * ranges for a living; see ask_bar_overlap().
 *
 * ── And the kernel's rulers (#508) ──
 *
 * Arm [5], also `a' alone: the 8254 and port 0x61, its channel-2 gate, are
 * the kernel's, and a claim that touches them -- whole, one register in, or
 * reaching them from below -- is refused.  See ask_kernel_rulers().
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/port.h>
#include <mach/thread_switch.h>
#include <mach/bootstrap.h>
#include <mach/mach_host.h>
#include <mach/host_info.h>
#include <mach/clock.h>
#include <mach/clock_types.h>

#include <stdio.h>
#include <string.h>

#include <sa_mach.h>
#include <servers/netname.h>
#include <servers/netname_defs.h>

#include "device_master.h"		/* MIG: device_io_port_claim/unclaim */
#include "hal_server.h"			/* struct hal_device_info (arm [4]) */
#include "hal.h"			/* the user half of hal.defs (arm [4]) */

extern mach_port_t	name_server_port;
extern mach_port_t	bootstrap_port;

/*
 * COM3's window: never written, only claimed.  Not COM1, which is uart.so's
 * and would refuse both halves (#497); and not COM2, which the first version
 * used -- char_test's third arm pokes COM2's scratch register as its
 * "unclaimed" control, and found it claimed by this test four hundred times
 * in a row.  Two tests that share a port are one test that fails.
 */
#define	RACE_PORT	0x3E8u
#define	RACE_COUNT	8u

/*
 * Rounds, and a clock on them (#516).  Four hundred rounds is the number;
 * twenty seconds is the budget, and the budget wins.  Under KVM the rounds
 * take a second or two.  Under TCG on one processor, with pthread_test's
 * sweeps competing for that processor, the first boot of this test managed
 * 355 rounds in fifteen minutes -- not because a round is slow but because
 * two tasks passing messages get few time slices while another program
 * computes.  A test that cannot finish in that world reports nothing; one
 * that stops at the budget reports how far it got, which is the number the
 * harness can read.  A progress line every hundred rounds is what tells a
 * watcher the difference between slow and stuck.
 */
#define	ROUNDS		400u
#define	BUDGET_S	20u
#define	PROGRESS_EVERY	100u

#define	NAME_A		"io_claim_race_a"
#define	NAME_B		"io_claim_race_b"

#define	MSG_READY	5380
#define	MSG_RESULT	5381

#define	FIND_MS		20000		/* the peer has 20 s to appear */
#define	FIND_WAIT_MS	50
#define	RCV_TIMEOUT_MS	5000

/*
 * A breath between rounds, and why it is not a courtesy.  A released slot
 * is RETIRING until a grace period has passed (#538), and a round here is
 * a few messages -- shorter than a grace period on a busy machine.  Four
 * slots, one of them uart.so's, hammered without a pause would run the
 * table out of reusable slots, and both claimants would be told
 * KERN_RESOURCE_SHORTAGE: not a torn table, a full one.  A tick lets every
 * processor report a quiescent state between rounds, at its own tick: it was
 * a millisecond, which lasted a tick until #1025 counted timeouts in
 * nanoseconds, and a millisecond is less than a grace period.  Rounds where
 * it still happens are counted apart, so that a starved table cannot be
 * mistaken for a torn one in either direction.
 */
#define	BREATH_MS	10

/*
 * [3]'s wait for a table full of retiring slots (#602).  A grace period is a
 * few ticks; two seconds is many of them on any machine this runs on, so a
 * slot still retiring at the end is one that never comes back.
 */
#define	RETIRE_STEP_MS	10
#define	RETIRE_WAIT_MS	2000

struct race_msg {
	mach_msg_header_t	head;
	NDR_record_t		ndr;
	natural_t		round;
	natural_t		value;
};

struct race_rcv {
	struct race_msg		msg;
	mach_msg_trailer_t	trailer;
};

static int
tell(mach_port_t peer, int id, unsigned round, unsigned value)
{
	struct race_msg m;

	memset(&m, 0, sizeof(m));
	m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.head.msgh_size = sizeof(m);
	m.head.msgh_remote_port = peer;
	m.head.msgh_local_port = MACH_PORT_NULL;
	m.head.msgh_id = id;
	m.ndr = NDR_record;
	m.round = round;
	m.value = value;

	return mach_msg(&m.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(m),
			0, MACH_PORT_NULL, RCV_TIMEOUT_MS, MACH_PORT_NULL)
		== MACH_MSG_SUCCESS;
}

/* Returns 1 and fills value when a message with this id and round arrives. */
static int
hear(mach_port_t mine, int id, unsigned round, unsigned *value)
{
	struct race_rcv r;

	memset(&r, 0, sizeof(r));
	if (mach_msg(&r.msg.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
		     sizeof(r), mine, RCV_TIMEOUT_MS, MACH_PORT_NULL)
	    != MACH_MSG_SUCCESS)
		return 0;
	if (r.msg.head.msgh_id != id || r.msg.round != round)
		return 0;
	*value = (unsigned)r.msg.value;
	return 1;
}

/*
 * #1009: a window by the realtime clock, its waits only pacing it.  They were
 * counted -- 400 x 50 ms, waited += 10 -- and since 963ca2cc a timed wait
 * lasts a tick more: the 20 s were 24, [3]'s 2 s were 4, and the times the
 * lines said were the counts.  A clock refused counts the waits, as before.
 */
static int
race_clock(tvalspec_t *tv)
{
	static mach_port_t	clock_port = MACH_PORT_NULL;

	if (clock_port == MACH_PORT_NULL
	    && host_get_clock_service(mach_host_self(), REALTIME_CLOCK,
				      &clock_port) != KERN_SUCCESS)
		return 0;
	return clock_get_time(clock_port, tv) == KERN_SUCCESS;
}

struct race_window {
	tvalspec_t	t0;
	int		clocked;
	unsigned	waits, step_ms;
};

static void
race_window_start(struct race_window *w, unsigned step_ms)
{
	w->clocked = race_clock(&w->t0);
	w->waits = 0;
	w->step_ms = step_ms;
}

static unsigned
race_window_ms(struct race_window *w)
{
	tvalspec_t	tv;

	if (w->clocked && race_clock(&tv))
		return (unsigned)((tv.tv_sec - w->t0.tv_sec) * 1000 +
				  ((long)tv.tv_nsec - (long)w->t0.tv_nsec) /
				  1000000);
	return w->waits * w->step_ms;
}

static void
race_window_wait(struct race_window *w)
{
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, w->step_ms);
	w->waits++;
}

static mach_port_t
find(const char *name)
{
	mach_port_t		p = MACH_PORT_NULL;
	struct race_window	w;

	for (race_window_start(&w, FIND_WAIT_MS); ; race_window_wait(&w)) {
		if (netname_look_up(name_server_port, "", (char *)name, &p)
		    == NETNAME_SUCCESS && p != MACH_PORT_NULL)
			return p;
		if (race_window_ms(&w) >= FIND_MS)
			return MACH_PORT_NULL;
	}
}

/* Seconds since the clock service's epoch; 0 if the service is absent. */
/*
 * #620: from mach_host_self().  The clock service is the host port's to give,
 * and host_priv goes only to the servers bootstrap.conf names with -H.
 */
static unsigned
seconds_now(void)
{
	tvalspec_t		tv;

	if (!race_clock(&tv))
		return 0;
	return (unsigned)tv.tv_sec;
}

static unsigned
processors(void)
{
	host_basic_info_data_t	hi;
	mach_msg_type_number_t	c = HOST_BASIC_INFO_COUNT;

	/* host_info, not host_statistics: HOST_BASIC_INFO is host_info's
	 * flavour (kern/host.c:218), and the other call answered 1 on a
	 * four-processor boot. */
	if (host_info(mach_host_self(), HOST_BASIC_INFO,
		      (host_info_t)&hi, &c) != KERN_SUCCESS)
		return 1;
	return hi.avail_cpus > 0 ? (unsigned)hi.avail_cpus : 1u;
}

/*
 * ── [4] A legacy claim inside another task's I/O window is refused ──
 *
 * check_io_port() asks the I/O windows of the PCI claims BEFORE the legacy
 * table, so a legacy range inside a window another task holds used to be
 * granted and then refused, port by port, to the task it had been granted to:
 * a claim that succeeds and never delivers.  device_io_port_claim() refuses it
 * now (#577), and this arm asks.
 *
 * The window is virtio-blk's, the boot disk's: the block server holds it for
 * the whole boot, which is what makes it ANOTHER task's claim for as long as
 * the arm runs.  It is found through the HAL, because this program may not
 * read configuration space, and the claim is waited for with
 * device_dma_owned(), which answers from the kernel's own claim table -- a HAL
 * match is not a claim, and the HAL's BOUND comes after the probe.
 *
 * ⚠️ The premise is checked with a READ of the window's first register, which
 * on a legacy virtio device is the host-feature word: read-only, so if the
 * premise is false and the read goes through, nothing on the device changes.
 * Never +0x13, the ISR, whose read is an acknowledge.
 *
 * Two questions -- the whole window, and eight ports straddling its first
 * port -- so that overlap is asked and not only containment; and a control,
 * the eight ports just below the window, which overlap nothing and must be
 * granted, so that a claim path refusing everything cannot pass.  The answers
 * are collected first and judged only after the premise is asked again: a
 * window let go of in the middle would make a grant look like the defect.
 */
#define	VIRTIO_VENDOR		0x1AF4u
#define	OWNED_MS		20000u	/* by the clock (#1009) */

static struct hal_device_info	hal_devs[HAL_MAX_DEVICES];

struct overlap_ask {
	unsigned int	port, count;
	kern_return_t	claim;		/* what device_io_port_claim said */
	kern_return_t	read;		/* under a grant: a read of the window */
};

/* Is any I/O region of any device in [port, port + count)? */
static int
io_range_is_a_window(unsigned int n, unsigned int port, unsigned int count)
{
	unsigned int	i, b;

	for (i = 0; i < n; i++)
		for (b = 0; b < hal_devs[i].n_bars; b++) {
			const struct pci_bar_region *r = &hal_devs[i].bars[b];

			if (!(r->flags & PCI_REGION_IO))
				continue;
			if ((uint64_t)port + count <= r->base
			    || (uint64_t)port >= r->base + r->size)
				continue;
			return 1;
		}
	return 0;
}

/*
 * Ask for one range.  A grant is given back at once -- for a range over the
 * window, after finding out what it was worth: a read of the window's first
 * register under it.  The control covers no part of the window, so there is
 * nothing under it to read.
 */
static void
ask_claim(mach_port_t device, struct overlap_ask *a, unsigned int win,
	  int over_window)
{
	natural_t	released = 0, klog_from = 0, v = 0;

	a->read = KERN_SUCCESS;
	a->claim = device_io_port_claim(device, a->port, a->count,
					&released, &klog_from);
	if (a->claim != KERN_SUCCESS)
		return;
	if (over_window)
		a->read = device_io_port_read(device, win, 4, &v);
	(void) device_io_port_unclaim(device, a->port);
}

static int
still_another_tasks(mach_port_t device, unsigned int bdf)
{
	natural_t	by_other = 0;

	return device_dma_owned(device, bdf, &by_other) == KERN_SUCCESS
	    && by_other == 1;
}

/*
 * Arm [5] (#508): the kernel's rulers cannot be claimed.
 *
 * The 8254 and its gate are at the same ports on every PC, so this needs no
 * table.  Three shapes, because a check against the base alone is the
 * mistake #497 recorded: the whole chip, one register in, and a range that
 * reaches the gate from the port below it.  Each must be refused with
 * KERN_NO_ACCESS; anything granted is given straight back, and it is only
 * ever claimed, never read or written.
 *
 * ⚠️ The PM timer is a ruler too, but its port is wherever the FADT put it,
 * which a task cannot read.  The kernel's line "legacy ports the kernel
 * keeps" asks that one of the same function the claim path asks.
 */
static void
ask_kernel_rulers(mach_port_t device, int *passed, int *arms)
{
	static const struct {
		unsigned int	port;
		unsigned int	count;
	} ask[] = {
		{ 0x40, 4 },	/* the 8254 */
		{ 0x43, 1 },	/* its command register alone */
		{ 0x60, 2 },	/* from below, reaching the gate at 0x61 */
	};
	unsigned int	i, released, klog_from, bad = 0;
	kern_return_t	kr;

	(*arms)++;

	for (i = 0; i < sizeof(ask) / sizeof(ask[0]); i++) {
		kr = device_io_port_claim(device, ask[i].port, ask[i].count,
					  &released, &klog_from);
		if (kr == KERN_NO_ACCESS)
			continue;
		bad++;
		if (kr == KERN_SUCCESS) {
			(void) device_io_port_unclaim(device, ask[i].port);
			printf("io_claim_race: [5] WRONG — 0x%x..0x%x was "
			       "GRANTED, and it covers a ruler the kernel "
			       "measures time with (#508)\n", ask[i].port,
			       ask[i].port + ask[i].count - 1);
		} else
			printf("io_claim_race: [5] WRONG — 0x%x..0x%x was "
			       "refused with kr=%d, not KERN_NO_ACCESS\n",
			       ask[i].port, ask[i].port + ask[i].count - 1,
			       (int)kr);
	}

	if (bad != 0)
		return;

	printf("io_claim_race: [5] 0x40..0x43, 0x43 alone and 0x60..0x61 "
	       "refused with KERN_NO_ACCESS — the 8254 and its gate are the "
	       "kernel's rulers (#508)\n");
	(*passed)++;
}

static void
ask_bar_overlap(mach_port_t device, int *passed, int *arms)
{
	vm_offset_t		buf = 0;
	mach_msg_type_number_t	bytes = 0;
	unsigned int		n = 0, i, b, bdf = 0;
	unsigned int		win = 0, size = 0, bad = 0;
	natural_t		v;
	struct race_window	owned;
	mach_port_t		hal;
	kern_return_t		kr;
	struct overlap_ask	ask[3];
	int			found = 0;

	(*arms)++;

	hal = find("hal");
	if (hal == MACH_PORT_NULL
	    || hal_list_devices(hal, &buf, &bytes, &n) != KERN_SUCCESS) {
		printf("io_claim_race: [4] NOT ASKED — the HAL could not be "
		       "asked where the devices' windows are (#563)\n");
		(*arms)--;
		return;
	}
	if (n > HAL_MAX_DEVICES)
		n = HAL_MAX_DEVICES;
	if (n > 0)
		memcpy(hal_devs, (const void *)buf,
		       (size_t)n * sizeof(struct hal_device_info));
	if (bytes != 0)
		(void) vm_deallocate(mach_task_self(), buf, bytes);

	for (i = 0; i < n && !found; i++) {
		if ((hal_devs[i].vendor_device & 0xFFFFu) != VIRTIO_VENDOR
		    || (hal_devs[i].class_rev >> 24) != 0x01u)
			continue;
		for (b = 0; b < hal_devs[i].n_bars && !found; b++) {
			const struct pci_bar_region *r = &hal_devs[i].bars[b];

			if (!(r->flags & PCI_REGION_IO) || r->size < 8
			    || r->base < 8)
				continue;
			win  = (unsigned int)r->base;
			size = (unsigned int)r->size;
			bdf  = (hal_devs[i].bus << 8) | (hal_devs[i].slot << 3)
			     | hal_devs[i].func;
			found = 1;
		}
	}
	if (!found) {
		printf("io_claim_race: [4] NOT ASKED — no virtio-blk controller "
		       "with an I/O window in the HAL's registry (#563)\n");
		(*arms)--;
		return;
	}
	if (io_range_is_a_window(n, win - 8, 8)) {
		printf("io_claim_race: [4] NOT ASKED — 0x%x..0x%x, the control "
		       "range, is inside some device's window on this board "
		       "(#563)\n", win - 8, win - 1);
		(*arms)--;
		return;
	}

	race_window_start(&owned, FIND_WAIT_MS);
	while (!still_another_tasks(device, bdf) &&
	       race_window_ms(&owned) < OWNED_MS)
		race_window_wait(&owned);
	if (!still_another_tasks(device, bdf)) {
		printf("io_claim_race: [4] NOT ASKED — %u:%u.%u was not claimed "
		       "by another task within %u ms (#563)\n", bdf >> 8,
		       (bdf >> 3) & 0x1F, bdf & 7, race_window_ms(&owned));
		(*arms)--;
		return;
	}

	/* The premise, as the kernel sees it: the window is not ours. */
	kr = device_io_port_read(device, win, 4, &v);
	if (kr != KERN_NO_ACCESS) {
		printf("io_claim_race: [4] NOT ASKED — a read of 0x%x, inside "
		       "%u:%u.%u's window, answered kr=%d, and another task's "
		       "window is refused (#563)\n", win, bdf >> 8,
		       (bdf >> 3) & 0x1F, bdf & 7, (int)kr);
		(*arms)--;
		return;
	}

	ask[0].port = win;	ask[0].count = size;
	ask[1].port = win - 4;	ask[1].count = 8;
	ask[2].port = win - 8;	ask[2].count = 8;
	for (i = 0; i < 3; i++)
		ask_claim(device, &ask[i], win, i < 2);

	if (!still_another_tasks(device, bdf)) {
		printf("io_claim_race: [4] NOT ASKED — %u:%u.%u stopped being "
		       "another task's while the arm ran (#563)\n", bdf >> 8,
		       (bdf >> 3) & 0x1F, bdf & 7);
		(*arms)--;
		return;
	}
	/*
	 * 🔴 THE TWO OVERLAPS ARE JUDGED BEFORE THE CONTROL CAN EXCUSE THE ARM.
	 * On a kernel with the defect each of them is GRANTED and given back,
	 * and on more than one processor a slot given back stays retiring for
	 * a grace period -- so it is the defect itself that can fill the legacy
	 * table and starve the control, and judging the control first could
	 * turn a regressed kernel into NOT ASKED.  That is read from the code,
	 * not seen: two -smp 4 boots of the old kernel with the old order both
	 * said WRONG.  The fixed kernel answers an overlap before it looks for
	 * a slot, so any answer but KERN_NO_ACCESS there is WRONG, a full table
	 * included.
	 */
	for (i = 0; i < 2; i++) {
		if (ask[i].claim == KERN_NO_ACCESS)
			continue;
		bad++;
		if (ask[i].claim == KERN_SUCCESS)
			printf("io_claim_race: [4] WRONG — device_io_port_claim"
			       "(0x%x, 0x%x) inside %u:%u.%u's window, which "
			       "another task holds, answered KERN_SUCCESS; a read "
			       "of 0x%x under it then answered kr=%d — a claim "
			       "that never delivers (#577)\n", ask[i].port,
			       ask[i].count, bdf >> 8, (bdf >> 3) & 0x1F, bdf & 7,
			       win, (int)ask[i].read);
		else
			printf("io_claim_race: [4] WRONG — device_io_port_claim"
			       "(0x%x, 0x%x) over %u:%u.%u's window was refused "
			       "with kr=%d, not KERN_NO_ACCESS\n", ask[i].port,
			       ask[i].count, bdf >> 8, (bdf >> 3) & 0x1F, bdf & 7,
			       (int)ask[i].claim);
	}
	if (bad != 0) {
		/* What the control got, so a boot on more than one processor
		 * records whether the defect had starved it. */
		printf("io_claim_race: [4]     the control, 0x%x..0x%x, "
		       "answered kr=%d\n", win - 8, win - 1,
		       (int)ask[2].claim);
		return;
	}

	if (ask[2].claim == KERN_RESOURCE_SHORTAGE) {
		printf("io_claim_race: [4] NOT ASKED — both overlaps were "
		       "refused, but the control claim found the legacy table "
		       "full, so a claim path refusing everything would look "
		       "the same (#563)\n");
		(*arms)--;
		return;
	}
	if (ask[2].claim != KERN_SUCCESS) {
		printf("io_claim_race: [4] WRONG — 0x%x..0x%x, which overlaps no "
		       "window, was refused (kr=%d)\n", win - 8, win - 1,
		       (int)ask[2].claim);
		return;
	}

	printf("io_claim_race: [4] 0x%x..0x%x and 0x%x..0x%x overlap %u:%u.%u's "
	       "I/O window, which another task holds — both refused with "
	       "KERN_NO_ACCESS; 0x%x..0x%x beside it was granted and given "
	       "back\n", win, win + size - 1, win - 4, win + 3, bdf >> 8,
	       (bdf >> 3) & 0x1F, bdf & 7, win - 8, win - 1);
	(*passed)++;
}

/*
 * #602: the odd losers, named.  The count alone could not tell the two cases
 * the comment at [2] lists -- a full table and a bad argument -- apart, and it
 * was all [2] ever kept.
 */
#define	ODD_NAMED	8

struct odd_loser {
	unsigned	round;
	char		who;		/* 'a' or 'b' */
	kern_return_t	code;
};

static const char *
claim_code_name(kern_return_t code)
{
	switch (code) {
	case KERN_RESOURCE_SHORTAGE:	return "KERN_RESOURCE_SHORTAGE";
	case KERN_INVALID_ARGUMENT:	return "KERN_INVALID_ARGUMENT";
	case KERN_NO_ACCESS:		return "KERN_NO_ACCESS";
	case KERN_SUCCESS:		return "KERN_SUCCESS";
	default:			return "a code this test does not name";
	}
}

int
main(int argc, char **argv)
{
	const char	*role = (argc > 1 && argv[1] != 0) ? argv[1] : "a";
	int		judge = (strcmp(role, "a") == 0);
	mach_port_t	host = MACH_PORT_NULL, device = MACH_PORT_NULL;
	mach_port_t	lw = MACH_PORT_NULL, lp = MACH_PORT_NULL, sec = MACH_PORT_NULL;
	mach_port_t	mine = MACH_PORT_NULL, peer;
	mach_port_t	sig = MACH_PORT_NULL;
	kern_return_t	kr;
	unsigned	round, ncpu;
	unsigned	torn = 0, empty = 0, starved = 0, half_starved = 0, odd_refusal = 0;
	struct odd_loser odd[ODD_NAMED];
	unsigned	behaved = 0;
	unsigned	my_wins = 0;
	unsigned	t0, elapsed = 0;
	int		passed = 0, arms = 0, peer_gone = 0, out_of_time = 0;

	kr = bootstrap_ports(bootstrap_port, &host, &device, &lw, &lp, &sec);
	if (kr != KERN_SUCCESS)
		_exit(1);
	printf_init(device);

	if (judge)
		printf("io_claim_race: started (#538)\n");

	if (name_server_port == MACH_PORT_NULL) {
		if (judge) {
			printf("io_claim_race: WRONG — no name server port, "
			       "so the two halves cannot find each other\n");
			printf("io_claim_race: 0 of 5 arms passed -- WRONG\n");
		}
		return 1;
	}

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &mine) != KERN_SUCCESS
	    || mach_port_insert_right(mach_task_self(), mine, mine,
				      MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS
	    || urmach_netname_signature(&sig) != KERN_SUCCESS	/* #744 */
	    || netname_check_in(name_server_port, (char *)(judge ? NAME_A
							         : NAME_B),
				sig, mine) != NETNAME_SUCCESS) {
		if (judge) {
			printf("io_claim_race: WRONG — could not register "
			       "\"%s\"\n", judge ? NAME_A : NAME_B);
			printf("io_claim_race: 0 of 5 arms passed -- WRONG\n");
		}
		return 1;
	}

	peer = find(judge ? NAME_B : NAME_A);
	if (peer == MACH_PORT_NULL) {
		if (judge) {
			printf("io_claim_race: [1] NOT ASKED — the other half "
			       "never registered, so the question was never "
			       "put (#563)\n");
			/* [4] and [5] need no other half, so they are
			 * still asked. */
			ask_bar_overlap(device, &passed, &arms);
			ask_kernel_rulers(device, &passed, &arms);
			printf("io_claim_race: %d of %d arms passed%s\n",
			       passed, arms, passed == arms ? "" : " -- WRONG");
			return (passed == arms) ? 0 : 1;
		}
		return 0;
	}

	ncpu = processors();
	t0 = seconds_now();

	/*
	 * [1] The race.  Every round: barrier, claim, winner releases,
	 * exchange, judge.  The READY message carries a flag: 1 means "this
	 * is the last round I will play", so both halves stop together when
	 * either runs out of time.
	 */
	for (round = 0; round < ROUNDS; round++) {
		unsigned	got, peer_kr, last;
		natural_t	released = 0, klog_from = 0;

		elapsed = seconds_now() - t0;
		last = (elapsed >= BUDGET_S) ? 1u : 0u;

		if (!tell(peer, MSG_READY, round, last)
		    || !hear(mine, MSG_READY, round, &got)) {
			peer_gone = 1;
			break;
		}
		if (last || got) {
			out_of_time = 1;
			break;
		}

		if (judge && round != 0 && round % PROGRESS_EVERY == 0)
			printf("io_claim_race: %u rounds in %u s\n", round,
			       elapsed);

		kr = device_io_port_claim(device, RACE_PORT, RACE_COUNT,
					  &released, &klog_from);
		if (kr == KERN_SUCCESS)
			my_wins++;

		/* Exchange while still holding: see the header. */
		if (!tell(peer, MSG_RESULT, round, (unsigned)kr)
		    || !hear(mine, MSG_RESULT, round, &peer_kr)) {
			if (kr == KERN_SUCCESS)
				(void) device_io_port_unclaim(device, RACE_PORT);
			peer_gone = 1;
			break;
		}

		/* The next round's READY from this side is sent after this
		 * release, and the peer claims only after hearing it. */
		if (kr == KERN_SUCCESS)
			(void) device_io_port_unclaim(device, RACE_PORT);

		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				     BREATH_MS);

		if (!judge)
			continue;

		{
			unsigned wins = (kr == KERN_SUCCESS)
				      + (peer_kr == KERN_SUCCESS);

			if (wins == 1) {
				kern_return_t loser = (kr == KERN_SUCCESS)
					? (kern_return_t)peer_kr : kr;

				behaved++;
				if (loser == KERN_RESOURCE_SHORTAGE)
					half_starved++;
				else if (loser != KERN_NO_ACCESS) {
					if (odd_refusal < ODD_NAMED) {
						odd[odd_refusal].round = round;
						odd[odd_refusal].who =
						    (kr == KERN_SUCCESS) ? 'b' : 'a';
						odd[odd_refusal].code = loser;
					}
					odd_refusal++;
				}
			} else if (wins == 2)
				torn++;
			else if (kr == KERN_RESOURCE_SHORTAGE
				 && (kern_return_t)peer_kr
				    == KERN_RESOURCE_SHORTAGE)
				starved++;
			else
				empty++;
		}
	}

	if (!judge) {
		/* The other half says nothing the harness reads; the judge
		 * has both results.  It only records that it took part. */
		printf("io_claim_race b: %u rounds, won %u\n", round, my_wins);
		return 0;
	}

	/* What was actually played, for every line below. */
	if (round < ROUNDS)
		printf("io_claim_race: %u of %u rounds played in %u s%s\n",
		       round, ROUNDS, elapsed,
		       out_of_time ? " — the time budget ended them" : "");

	arms++;
	if (peer_gone) {
		printf("io_claim_race: [1] NOT ASKED — the other half went "
		       "quiet after %u rounds; the question was put %u times "
		       "and answered %u (#563)\n", round, round, behaved);
		arms--;
	} else if (torn != 0 || empty != 0) {
		printf("io_claim_race: [1] WRONG — in %u rounds the table was "
		       "torn %u time%s (two winners) and empty %u time%s "
		       "(no winner, neither for want of a slot)\n", round,
		       torn, torn == 1 ? "" : "s", empty, empty == 1 ? "" : "s");
	} else if (behaved == 0) {
		printf("io_claim_race: [1] NOT ASKED — every one of %u rounds "
		       "found the table full of retiring slots; no round could "
		       "have two winners because none had one (#563)\n",
		       round);
		arms--;
	} else if (ncpu < 2) {
		printf("io_claim_race: [1] NOT ASKED — %u rounds, one winner "
		       "each, on %u processor (#563)\n", round, ncpu);
		printf("io_claim_race:     the scheduler serialised the two "
		       "claims; ask with -smp 2 or more\n");
		arms--;
	} else {
		printf("io_claim_race: [1] %u rounds on %u processors, one "
		       "winner each — two writers never took one slot\n",
		       round, ncpu);
		printf("io_claim_race:     a won %u, b won %u, %u rounds found "
		       "the table full of retiring slots, and in %u more the "
		       "loser found it full and the winner a slot that had just "
		       "retired\n", my_wins, behaved - my_wins, starved,
		       half_starved);
		passed++;
	}

	/*
	 * [2] The loser was told WHY.  A refusal for the right reason is
	 * KERN_NO_ACCESS -- "another task holds it".  Any other code would
	 * mean a bad argument or a defect wearing the same outcome.
	 *
	 * Except one, and it is not a refusal of this round's claim: the
	 * table full, KERN_RESOURCE_SHORTAGE, beside a winner (#602).  The
	 * two claims are scanned one after the other under device_table_lock.
	 * The first found no claim to overlap and every free slot still
	 * retiring, and was told so; a slot finished retiring before the
	 * second scanned, and the second won.  Counted apart, like the rounds
	 * where both found the table full, and said beside them in [1].
	 */
	if (!peer_gone) {
		arms++;
		if (odd_refusal == 0 && half_starved == 0) {
			printf("io_claim_race: [2] every loser was refused "
			       "with KERN_NO_ACCESS and nothing else\n");
			passed++;
		} else if (odd_refusal == 0) {
			printf("io_claim_race: [2] every loser was refused "
			       "with KERN_NO_ACCESS, or found the table full "
			       "before the winner found a slot that had just "
			       "retired (%u round%s, #602)\n", half_starved,
			       half_starved == 1 ? "" : "s");
			passed++;
		} else {
			unsigned i;

			printf("io_claim_race: [2] WRONG — %u loser%s refused "
			       "with a code other than KERN_NO_ACCESS\n",
			       odd_refusal, odd_refusal == 1 ? " was" : "s were");
			for (i = 0; i < odd_refusal && i < ODD_NAMED; i++)
				printf("io_claim_race:     round %u: %c lost and "
				       "was refused with %s (kr=%d) (#602)\n",
				       odd[i].round, odd[i].who,
				       claim_code_name(odd[i].code),
				       (int) odd[i].code);
		}
	}

	/*
	 * [3] Nothing leaked.  After the last round the range must be free:
	 * a claim that succeeds now, and a release that finds it, say that
	 * every winner's release was honoured and no retired slot is still
	 * answering.  Asked whether the peer stayed or not.
	 *
	 * 🔴 A FULL TABLE IS NOT A LEAK (#602).  The last round's release left
	 * its slot RETIRING until a grace period passes (#538), and on a busy
	 * machine the other free slots may be retiring too: the control claim
	 * is then told KERN_RESOURCE_SHORTAGE -- the table full, not the range
	 * held -- which is the answer [2] already counts apart beside a
	 * winner.  Judged as a leak, it said WRONG once in 70,888 boots (run
	 * 39908257267, entry 50, TCG at four processors).  So a full table is
	 * asked again across the grace period, and only a range still refused
	 * at the end of it, or refused for any other reason, is a leak:
	 * KERN_NO_ACCESS is a claim still holding it.
	 */
	arms++;
	{
		natural_t		released = 0, klog_from = 0;
		unsigned		waited = 0;
		struct race_window	rw;

		kr = device_io_port_claim(device, RACE_PORT, RACE_COUNT,
					  &released, &klog_from);
		/*
		 * #1009: a patience, counted: the grace periods are the
		 * kernel's to run, a number of chances given it and not a
		 * time; the clock only says how long they took.  Bounded by a
		 * second of the clock, act_test's rpc_pair_start() lost its
		 * thread at one processor under TCG (27/11).
		 */
		race_window_start(&rw, RETIRE_STEP_MS);
		while (kr == KERN_RESOURCE_SHORTAGE
		       && rw.waits < RETIRE_WAIT_MS / RETIRE_STEP_MS) {
			race_window_wait(&rw);
			kr = device_io_port_claim(device, RACE_PORT,
						  RACE_COUNT, &released,
						  &klog_from);
		}
		if (rw.waits != 0)
			waited = race_window_ms(&rw);
		if (kr == KERN_SUCCESS
		    && device_io_port_unclaim(device, RACE_PORT)
		       == KERN_SUCCESS) {
			if (waited == 0)
				printf("io_claim_race: [3] the range is free "
				       "after the last round — no claim "
				       "leaked\n");
			else
				printf("io_claim_race: [3] the range is free "
				       "after the last round — no claim "
				       "leaked; the table was full of retiring "
				       "slots for %u ms first (#602)\n", waited);
			passed++;
		} else if (kr == KERN_RESOURCE_SHORTAGE)
			printf("io_claim_race: [3] WRONG — the table was still "
			       "full after %u of the %u waits of %u ms the test "
			       "gives it, %u ms, many grace periods: a retired "
			       "slot never came back (#602)\n", rw.waits,
			       (unsigned)(RETIRE_WAIT_MS / RETIRE_STEP_MS),
			       (unsigned)RETIRE_STEP_MS, waited);
		else
			printf("io_claim_race: [3] WRONG — the range is not "
			       "clean after the rounds (claim kr=%d, %s)\n",
			       (int)kr, claim_code_name(kr));
	}

	ask_bar_overlap(device, &passed, &arms);
	ask_kernel_rulers(device, &passed, &arms);

	printf("io_claim_race: %d of %d arms passed%s\n", passed, arms,
	       passed == arms ? "" : " -- WRONG");
	return (passed == arms) ? 0 : 1;
}
