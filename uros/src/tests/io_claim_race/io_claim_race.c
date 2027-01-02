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
 * round: both send READY and wait for the other's READY -- a barrier, which
 * also says when both go in -- both call device_io_port_claim() on the same
 * eight ports, both exchange their results WHILE STILL HOLDING whatever they
 * got, and only then does the winner give the range back.  `a' judges: one
 * KERN_SUCCESS and one KERN_NO_ACCESS is a round that behaved; two successes
 * is the table torn -- two tasks holding one range at once; two refusals is a
 * range nobody could take, which is the retire-after-grace gone wrong.
 *
 * ── Whether the two claims met (#1124) ──
 *
 * The messages of a round arrive tens of microseconds apart, and a claim that
 * finds the table at rest waits a tick inside its call (#1105), as nearly all
 * did: a boot could play its 400 rounds and never have the two at the table
 * together, and it passed the same.  So each READY says when its sender goes
 * in, by the processor's counter, and both go in at the later of the two
 * times; every eighth round comes after a pause in which the slots come back;
 * and each RESULT says when its call began and ended.  The rounds in which
 * both calls were in the kernel at one moment, and neither waited for a slot,
 * are counted.  None is NOT ASKED.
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
 *
 * ── And what an ended task leaves (#1210) ──
 *
 * Arm [6], also `a' alone: a task that is ended as it asks for a range of
 * ports, an interrupt line or a DMA buffer leaves none of them taken.  See
 * ask_after_the_end().
 *
 * ── And what has been given back (#1105) ──
 *
 * A slot of the kernel's tables rests for a grace period once what was in it
 * is given back (#538), and whoever finds a table with no other waits for it:
 * nobody is refused for want of a slot that nobody has.  Seven rounds of [1] in
 * eight go by without a pause, and there are three slots for them where uart.so
 * has one, so most of them find the table at rest.  Arm [9], `a' alone, asks
 * the table of DMA buffers.  See ask_at_rest().
 *
 * ── And a third role, `console' (#1213) ──
 *
 * `io_claim_race console', in a list where nobody speaks beside it (fb.conf):
 * arms [7] and [8], what the kernel's console does with COM1 after two tasks
 * have claimed it and given it back at one moment.  See ask_console().
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/port.h>
#include <mach/thread_switch.h>
#include <mach/bootstrap.h>
#include <mach/mach_host.h>
#include <mach/host_info.h>
#include <mach/mach_klog.h>		/* host_get_log (arm [8]) */
#include <mach/clock.h>
#include <mach/clock_types.h>
#include <mach/notify.h>		/* the other half's death (#1124) */

#include <stdio.h>
#include <string.h>

#include <sa_mach.h>
#include <mach_init.h>			/* mach_task_self_init (arm [6]) */
#include <device/device_types.h>	/* DEVICE_DMA_NO_BDF (arm [6]) */
#include <servers/netname.h>
#include <servers/netname_defs.h>
#include <servers/netname_wait.h>	/* netname_wait() (#1124) */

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

/*
 * #1124, in ticks of the processor's counter.  A half goes in this long after
 * it has said so, by when the other has been woken with the message: a tenth
 * of a millisecond at 4 GHz.  And a call shorter than the second has not waited
 * for a slot, which takes a tick of the clock, ten milliseconds.
 */
#define	RACE_LEAD	400000u
#define	RACE_UNWAITED	4000000u

#define	RESTED_EVERY	8u	/* one round in so many comes after ... */
#define	RESTED_MS	40	/* ... a pause longer than a grace period */

struct race_msg {
	mach_msg_header_t	head;
	NDR_record_t		ndr;
	natural_t		round;
	natural_t		value;
	uint64_t		from;	/* READY: when the sender goes in */
	uint64_t		until;	/* RESULT: the call, from and until */
};

struct race_rcv {
	struct race_msg		msg;
	mach_msg_trailer_t	trailer;
};

static uint64_t
race_tsc(void)
{
	return __builtin_ia32_rdtsc();
}

static int
tell(mach_port_t peer, int id, unsigned round, unsigned value, uint64_t from,
     uint64_t until)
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
	m.from = from;
	m.until = until;

	return mach_msg(&m.head, MACH_SEND_MSG, sizeof(m), 0, MACH_PORT_NULL,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)
		== MACH_MSG_SUCCESS;
}

/*
 * The other half's next message, waited for until it comes: 1, and *m, when it
 * is the one with this id and round.  A half that has ended sends none, and
 * then what comes here is the notification that watch() asked for (#1124).
 * The wait had five seconds, by which a slow half and one that had gone were
 * the same, and neither was WRONG.
 */
static int
hear(mach_port_t mine, int id, unsigned round, struct race_msg *m)
{
	struct race_rcv r;

	memset(&r, 0, sizeof(r));
	if (mach_msg(&r.msg.head, MACH_RCV_MSG, 0, sizeof(r), mine,
		     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)
	    != MACH_MSG_SUCCESS)
		return 0;
	*m = r.msg;
	return m->head.msgh_id == id && m->round == round;
}

/* `peer' dead is a message on `mine', at once if it is dead already. */
static int
watch(mach_port_t peer, mach_port_t mine)
{
	mach_port_t	previous = MACH_PORT_NULL;

	if (mach_port_request_notification(mach_task_self(), peer,
					   MACH_NOTIFY_DEAD_NAME, TRUE, mine,
					   MACH_MSG_TYPE_MAKE_SEND_ONCE,
					   &previous) != KERN_SUCCESS)
		return 0;
	if (MACH_PORT_VALID(previous))
		(void) mach_port_deallocate(mach_task_self(), previous);
	return 1;
}

/*
 * #1009: a window by a clock, its waits only pacing it.  They were counted --
 * 400 x 50 ms, waited += 10 -- and since 963ca2cc a timed wait lasts a tick
 * more: the 20 s were 24, [3]'s 2 s were 4, and the times the lines said were
 * the counts.  A clock refused counts the waits, as before.
 *
 * #1124: by the clock that never goes back.  The realtime one read a tick
 * below an earlier reading of its own, the difference was taken for unsigned,
 * and the twenty seconds in which the other half was looked for were over at
 * once, in two boots of a sweep.
 */
static int
race_clock(tvalspec_t *tv)
{
	static mach_port_t	clock_port = MACH_PORT_NULL;

	if (clock_port == MACH_PORT_NULL
	    && host_get_clock_service(mach_host_self(), URMACH_MONOTONIC_CLOCK,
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

/*
 * A name, waited for until it is checked in (#1124): what bootstrap.conf lists
 * checks in, and one that never does leaves this program started with no count
 * of its arms, which run-x86_64.sh fails a boot for.  It was looked up for
 * twenty seconds, and then the other half, or the HAL, was NOT ASKED.  Null
 * where the name server would not have it waited for.
 */
static mach_port_t
find(const char *name)
{
	mach_port_t	p = MACH_PORT_NULL;

	if (netname_wait(name_server_port, name, &p) != KERN_SUCCESS)
		return MACH_PORT_NULL;
	return p;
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
#define	OWNED_WAIT_MS		50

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
		printf("io_claim_race: [4] WRONG — the HAL could not be asked "
		       "where the devices' windows are (#1124)\n");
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

	race_window_start(&owned, OWNED_WAIT_MS);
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

	/* The premise, as the kernel sees it: the window is not ours.  A window
	 * that is another's by the kernel's table and is read all the same is
	 * WRONG, whatever the claims below would answer (#1124). */
	kr = device_io_port_read(device, win, 4, &v);
	if (kr != KERN_NO_ACCESS && still_another_tasks(device, bdf)) {
		printf("io_claim_race: [4] WRONG — a read of 0x%x, inside "
		       "%u:%u.%u's window, answered kr=%d, and another task "
		       "holds it (#1124)\n", win, bdf >> 8,
		       (bdf >> 3) & 0x1F, bdf & 7, (int)kr);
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

/*
 * ── [6] A call records nothing for a task that has ended (#1210) ──
 *
 * What a task holds of the devices is taken back once, as it ends, when its
 * threads have stopped.  One that is asleep inside a call has stopped too, and
 * goes on with the call afterwards: what that recorded for the task was there
 * for good, since nobody looks for it again, and whoever came next was refused
 * it.
 *
 * The task is a child that asks for a thing and gives it back, over and over,
 * and it is ended as it does: for a range of ports, an interrupt line, a DMA
 * buffer.  The ports and the line must be there for this program after each
 * child, and once all of them have gone.  A buffer that stays is refused to
 * nobody: a development kernel says of it, as the next task ends, that it is
 * recorded for one that had ended.
 *
 * ⚠️ In most boots the end finds no child inside the window, and the arm passes
 * whichever way the kernel does it.  1210-widen-a-call-outlives-its-task holds
 * the window open for tasks of the children's name, and what the ablations over
 * it take out is caught here.
 *
 * The second parallel port's range and the floppy controller's line: no driver
 * here wants either, and both are claimed only, the ports never read or
 * written.
 */
#define	AFTER_ROUNDS	8		/* children for each kind */
#define	AFTER_NAME	"ended as it asks"
#define	AFTER_PORT	0x278
#define	AFTER_COUNT	3
#define	AFTER_LINE	6
#define	AFTER_BYTES	4096
#define	AFTER_STACK	(16 * 1024)
#define	AFTER_LOOK_MS	1		/* between two looks at a child */
#define	AFTER_LOOKS	3000		/* and how many there are */

enum after_kind { AFTER_PORTS, AFTER_IRQ, AFTER_BUFFER, AFTER_KINDS };

static const char *const	after_what[AFTER_KINDS] = {
	"a range of ports", "an interrupt line", "a DMA buffer"
};

/* The one page a child shares with this program. */
struct after_page {
	volatile unsigned	given;		/* asks answered yes */
};

static struct after_page	*after;
static mach_port_t		after_device;	/* the same name in a child */
static int			after_alone;	/* there is one processor */

/* One of the three asked for, and given back at once if it is given. */
static kern_return_t
after_ask(enum after_kind kind, mach_port_t port)
{
	natural_t	released = 0, klog_from = 0;
	vm_address_t	kva = 0, dma = 0;
	uint64_t	id = 0;
	kern_return_t	kr;

	switch (kind) {
	case AFTER_PORTS:
		kr = device_io_port_claim(after_device, AFTER_PORT, AFTER_COUNT,
					  &released, &klog_from);
		if (kr == KERN_SUCCESS)
			(void) device_io_port_unclaim(after_device, AFTER_PORT);
		break;
	case AFTER_IRQ:
		kr = device_intr_register(after_device, AFTER_LINE, port,
					  MACH_MSG_TYPE_MAKE_SEND);
		if (kr == KERN_SUCCESS)
			(void) device_intr_unregister(after_device, AFTER_LINE);
		break;
	default:
		kr = device_dma_alloc(after_device, DEVICE_DMA_NO_BDF,
				      AFTER_BYTES, &kva, &dma, &id);
		if (kr == KERN_SUCCESS)
			(void) device_dma_free(after_device, DEVICE_DMA_NO_BDF,
					       kva, AFTER_BYTES);
	}
	return kr;
}

/* A child's thread.  It has this program's memory, a copy of its own, and a
 * right to the device port under the same name. */
static void
after_child(int kind)
{
	mach_port_t	port = MACH_PORT_NULL;

	mach_task_self_init();
	(void) mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				  &port);
	for (;;) {
		if (after_ask((enum after_kind)kind, port) == KERN_SUCCESS)
			after->given++;
		if (after_alone)
			(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
					     1);
	}
}

/* A child of this program, whose one thread begins at from(arg).  Its name is
 * what a widen of the kernel knows it by. */
static kern_return_t
child_start(const char *name, void (*from)(int), int arg, mach_port_t *childp,
	    mach_port_t *thp)
{
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	vm_address_t			stack = 0;
	kern_return_t			kr;

	*childp = MACH_PORT_NULL;
	*thp = MACH_PORT_NULL;
	kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0, TRUE,
			 childp);
	if (kr == KERN_SUCCESS)
		kr = urmach_task_set_name(*childp, (char *)name,
					  strlen(name) + 1);
	if (kr == KERN_SUCCESS)
		kr = mach_port_insert_right(*childp, after_device, after_device,
					    MACH_MSG_TYPE_COPY_SEND);
	if (kr == KERN_SUCCESS)
		kr = vm_allocate(*childp, &stack, AFTER_STACK, TRUE);
	if (kr == KERN_SUCCESS)
		kr = thread_create(*childp, thp);
	if (kr == KERN_SUCCESS)
		kr = thread_get_state(*thp, x86_64_THREAD_STATE,
				      (thread_state_t)&state, &count);
	if (kr == KERN_SUCCESS) {
		/* As a call leaves it, with its argument in rdi. */
		state.rip = (uint64_t)(uintptr_t)from;
		state.rsp = (uint64_t)(stack + AFTER_STACK - 8);
		state.rdi = (uint64_t)arg;
		kr = thread_set_state(*thp, x86_64_THREAD_STATE,
				      (thread_state_t)&state, count);
	}
	if (kr == KERN_SUCCESS)
		kr = thread_resume(*thp);
	return kr;
}

/* Waited for until a child has been given one, which `given' says, or is
 * blocked inside its first ask, in two looks running.  Zero when neither
 * came. */
static int
goes_in(mach_port_t th, const volatile unsigned *given)
{
	unsigned	looks;
	int		still = 0;

	for (looks = 0; *given == 0 && still < 2 && looks < AFTER_LOOKS;
	     looks++) {
		thread_basic_info_data_t	info;
		mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;

		if (thread_info(th, THREAD_BASIC_INFO, (thread_info_t)&info, &n)
		    == KERN_SUCCESS && info.run_state != TH_STATE_RUNNING)
			still++;
		else
			still = 0;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				     AFTER_LOOK_MS);
	}
	return *given != 0 || still == 2;
}

/* A child ended, and its rights given up. */
static void
child_end(mach_port_t child, mach_port_t th)
{
	if (th != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), th);
	if (child != MACH_PORT_NULL) {
		(void) task_terminate(child);
		(void) mach_port_deallocate(mach_task_self(), child);
	}
}

/* A page that this program's children share with it, or null. */
static void *
shared_page(void)
{
	vm_address_t	page = 0;

	if (vm_allocate(mach_task_self(), &page, vm_page_size, TRUE)
	    != KERN_SUCCESS
	    || vm_inherit(mach_task_self(), page, vm_page_size,
			  VM_INHERIT_SHARE) != KERN_SUCCESS)
		return 0;
	return (void *)page;
}

/* A child that asks for one of the three, ended as it does.  `in' counts those
 * that had come as far as asking. */
static kern_return_t
after_one(enum after_kind kind, unsigned round, unsigned *in)
{
	mach_port_t	child, th;
	kern_return_t	kr;

	after->given = 0;
	kr = child_start(AFTER_NAME, after_child, (int)kind, &child, &th);
	if (kr == KERN_SUCCESS) {
		*in += goes_in(th, &after->given);
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				     1 + round % 4);
	}
	child_end(child, th);
	return kr;
}

/* This program is who comes next. */
static kern_return_t
after_next(enum after_kind kind, mach_port_t port)
{
	return kind == AFTER_BUFFER ? KERN_SUCCESS : after_ask(kind, port);
}

/* The children of one kind, and this program after each.  Zero when it was
 * refused, or a child could not be started. */
static int
after_all_of(enum after_kind kind, mach_port_t port, unsigned *in)
{
	kern_return_t	kr = after_next(kind, port), kr_start = KERN_SUCCESS;
	unsigned	round;

	for (round = 0; kr == KERN_SUCCESS && round < AFTER_ROUNDS; round++) {
		kr_start = after_one(kind, round, in);
		if (kr_start != KERN_SUCCESS)
			break;
		kr = after_next(kind, port);
	}
	if (kr_start != KERN_SUCCESS)
		printf("io_claim_race: [6] WRONG — a child to ask for %s could "
		       "not be started (kr=%d) (#1210)\n", after_what[kind],
		       (int)kr_start);
	else if (kr != KERN_SUCCESS)
		printf("io_claim_race: [6] WRONG — children are ended as they "
		       "ask for %s, and after %u of them it is refused to who "
		       "comes next (kr=%d): one that has ended has it "
		       "(#1210)\n", after_what[kind], round, (int)kr);
	return kr == KERN_SUCCESS && kr_start == KERN_SUCCESS;
}

static void
ask_after_the_end(mach_port_t device, int *passed, int *arms)
{
	mach_port_t	port = MACH_PORT_NULL;
	unsigned	in = 0;

	(*arms)++;

	after_device = device;
	after_alone = processors() < 2;
	after = shared_page();
	if (after == 0
	    || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				  &port) != KERN_SUCCESS) {
		printf("io_claim_race: [6] WRONG — no page to share with a "
		       "child, or no port (#1210)\n");
		return;
	}

	if (!after_all_of(AFTER_PORTS, port, &in)
	    || !after_all_of(AFTER_IRQ, port, &in)
	    || !after_all_of(AFTER_BUFFER, port, &in))
		return;

	if (in == 0) {
		printf("io_claim_race: [6] NOT ASKED — none of %u children "
		       "came as far as asking (#563)\n",
		       AFTER_KINDS * AFTER_ROUNDS);
		(*arms)--;
		return;
	}
	printf("io_claim_race: [6] %u children were ended, %u of them as they "
	       "asked for ports, a line or a DMA buffer, and the ports and the "
	       "line were there after each (#1210)\n",
	       AFTER_KINDS * AFTER_ROUNDS, in);
	(*passed)++;
}

/*
 * ── [9] Nobody is refused a buffer for what others gave back (#1105) ──
 *
 * A task waits for the slots that it gave back itself, once they and what it
 * holds are its whole share (#610).  For those of others nobody waited: with
 * the table full of them, whoever asked was told that there was no room, and
 * held nothing -- cap_test, in two boots of a merge test, behind the children
 * of [6].
 *
 * So REST_CHILDREN children take their whole share and give it back, one after
 * another and all of them alive, and then this program asks for one buffer.
 * That is more than the table has slots, so that where it is done in less than
 * a grace period the table is all at rest before the end.  Each has to be
 * given what it asks for.
 *
 * ⚠️ On a slow machine the first slots are back by the time that the last is
 * wanted, and the arm passes whichever way the kernel does it.  And at one
 * processor no slot rests.  610-widen-slots-rest-longer keeps them at rest.
 */
#define	REST_NAME	"gives its share back"
#define	REST_CHILDREN	5
#define	REST_SHARE	16		/* DEVICE_MAX_REGIONS_PER_TASK */

/* The page that a child shares with this program. */
struct rest_page {
	volatile unsigned	given;		/* buffers, before a refusal */
	volatile kern_return_t	kr;		/* the last answer */
	volatile unsigned	done;		/* and all given back */
};

static struct rest_page	*rest;

/* One buffer asked for, at *kva. */
static kern_return_t
rest_ask(vm_address_t *kva)
{
	vm_address_t	dma = 0;
	uint64_t	id = 0;

	*kva = 0;
	return device_dma_alloc(after_device, DEVICE_DMA_NO_BDF, AFTER_BYTES,
				kva, &dma, &id);
}

/* A child's thread: see above. */
static void
rest_child(int unused)
{
	vm_address_t	kva[REST_SHARE];
	unsigned	n = 0;
	kern_return_t	kr = KERN_SUCCESS;

	(void) unused;
	mach_task_self_init();
	while (n < REST_SHARE && (kr = rest_ask(&kva[n])) == KERN_SUCCESS)
		n++;
	rest->given = n;
	rest->kr = kr;
	while (n-- != 0)
		(void) device_dma_free(after_device, DEVICE_DMA_NO_BDF, kva[n],
				       AFTER_BYTES);
	rest->done = 1;
	for (;;)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1000);
}

/* What the table holds, for a line that says who was refused. */
static void
rest_refused(const char *who, unsigned given, kern_return_t kr)
{
	natural_t	total = 0, in_use = 0, ignore = 0;

	(void) device_dma_table(after_device, &total, &in_use, &ignore,
				&ignore);
	printf("io_claim_race: [9] WRONG — %s had %u buffers and was refused "
	       "the next (kr=%d), after others gave all of theirs back: %u of "
	       "the table's %u slots are held (#1105)\n", who, given, (int)kr,
	       (unsigned)in_use, (unsigned)total);
}

static void
ask_at_rest(mach_port_t device, int *passed, int *arms)
{
	mach_port_t		child[REST_CHILDREN], th[REST_CHILDREN];
	struct race_window	rw;
	vm_address_t		kva = 0;
	kern_return_t		kr = KERN_SUCCESS;
	unsigned		n, looks;
	int			good = 1;

	(*arms)++;

	after_device = device;
	rest = shared_page();
	if (rest == 0) {
		printf("io_claim_race: [9] WRONG — no page to share with a "
		       "child (#1105)\n");
		return;
	}

	race_window_start(&rw, AFTER_LOOK_MS);
	for (n = 0; good && n < REST_CHILDREN; n++) {
		rest->done = 0;
		kr = child_start(REST_NAME, rest_child, 0, &child[n], &th[n]);
		for (looks = 0; kr == KERN_SUCCESS && !rest->done
				&& looks < AFTER_LOOKS; looks++)
			(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
					     AFTER_LOOK_MS);
		good = kr == KERN_SUCCESS && rest->done
		       && rest->kr == KERN_SUCCESS;
		if (kr != KERN_SUCCESS || !rest->done)
			printf("io_claim_race: [9] WRONG — child %u of %u %s "
			       "(kr=%d) (#1105)\n", n + 1, REST_CHILDREN,
			       kr != KERN_SUCCESS ? "could not be started"
			       : "never gave its buffers back", (int)kr);
		else if (!good)
			rest_refused("a child", rest->given, rest->kr);
	}
	if (good) {
		kr = rest_ask(&kva);
		good = kr == KERN_SUCCESS;
		if (good)
			(void) device_dma_free(device, DEVICE_DMA_NO_BDF, kva,
					       AFTER_BYTES);
		else
			rest_refused("this program", 0, kr);
	}
	if (good) {
		printf("io_claim_race: [9] %u tasks were given %u buffers each "
		       "and gave them back, one after another, and this one "
		       "was given one after them, in %u ms (#1105)\n",
		       REST_CHILDREN, REST_SHARE, race_window_ms(&rw));
		(*passed)++;
	}
	while (n-- != 0)
		child_end(child[n], th[n]);
}

/*
 * ── [7], [8] COM1 and the kernel's console (#1213) ──
 *
 * The console writes to COM1 until a task claims it, and takes it back when
 * the task gives it back or ends.  It is told of each after the table of claims
 * has changed, and of two changes at one moment it could be told in the other
 * order.
 *
 *   [7] a child gives the port back as this program claims it: the port is this
 *       program's, and the console must have stepped back from it;
 *   [8] a child is ended as it claims the port: it is nobody's, and the console
 *       must write to it.
 *
 * What the console does is read in what a claim is answered, the place in the
 * kernel's log where the console stepped back.  An identical claim made again
 * is answered the same place, and a later one if the console has had the port
 * meanwhile ([7]).  And what is said while the port is nobody's comes before
 * the place that the next claim is answered, unless the console had stepped
 * back already, for nobody ([8]).
 *
 * ⚠️ While a task has the port what the kernel's console is given to say goes
 * to its log alone, and these arms do not bring it to the wire: they are for a
 * list where nobody speaks beside them, and say nothing themselves but with
 * the port given back.
 *
 * In most boots [8]'s child is out of the window when it is ended, since it
 * does not sleep there, and the arm passes whichever way the kernel does it.
 * 1213-widen-the-console-told-late holds the window open.
 */
#define	COM1_PORT	0x3F8
#define	COM1_COUNT	8
#define	CONS_ROUNDS	4		/* of each arm */
#define	CONS_SPINS	2000		/* looks before the first nap */
#define	CONS_NAPS	3000		/* and naps, of a millisecond */
#define	CONS_LATE_MS	100		/* for a call that is still under way */

/* What [7]'s child is asked, in turns of two: the odd to claim the port, the
 * even to give it back. */
struct cons_page {
	volatile unsigned	asked;	/* the turn that is asked */
	volatile unsigned	done;	/* the last that the child has done */
	volatile unsigned	refused;	/* one that it could not do */
};

static struct cons_page	*cons;

/* One look more: the first ones without giving the processor away, where the
 * other party has one of its own.  Zero when they are over. */
static int
cons_breath(unsigned *looks)
{
	if (after_alone || *looks >= CONS_SPINS)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
	return (*looks)++ < CONS_SPINS + CONS_NAPS;
}

/* COM1 claimed, asked again while another has it. */
static kern_return_t
cons_claim(natural_t *released, natural_t *klog_from)
{
	unsigned	looks = 0;
	kern_return_t	kr;

	do {
		kr = device_io_port_claim(after_device, COM1_PORT, COM1_COUNT,
					  released, klog_from);
	} while (kr == KERN_NO_ACCESS && cons_breath(&looks));
	return kr;
}

/* [7]'s child. */
static void
cons_giver(int unused)
{
	natural_t	released, klog_from;
	unsigned	turn, looks;
	kern_return_t	kr;

	(void) unused;
	mach_task_self_init();
	for (turn = 1; ; turn++) {
		for (looks = 0; cons->asked < turn; )
			(void) cons_breath(&looks);
		if (turn % 2 != 0)
			kr = cons_claim(&released, &klog_from);
		else
			kr = device_io_port_unclaim(after_device, COM1_PORT);
		if (kr != KERN_SUCCESS)
			cons->refused = turn;
		cons->done = turn;
	}
}

/* [8]'s child. */
static void
cons_taker(int unused)
{
	natural_t	released, klog_from;

	(void) unused;
	mach_task_self_init();
	(void) cons_claim(&released, &klog_from);
	cons->done = 1;
	for (;;)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1000);
}

/* The child has done what turn `turn' asks.  Zero if it could not. */
static int
cons_done(unsigned turn)
{
	unsigned	looks = 0;

	while (cons->done < turn)
		if (!cons_breath(&looks))
			return 0;
	return cons->refused == 0;
}

/* Is `said' in the kernel's log from `from' on? */
static int
cons_log_has(natural_t from, const char *said)
{
	static klog_data_t	buf;
	mach_msg_type_number_t	cnt = sizeof (buf);
	natural_t		next;
	size_t			n = strlen(said), i;

	if (host_get_log(mach_host_self(), from, buf, &cnt, &next)
	    != KERN_SUCCESS)
		return 0;
	for (i = 0; i + n <= cnt; i++)
		if (memcmp(&buf[i], said, n) == 0)
			return 1;
	return 0;
}

static void
ask_console_claimed(int *passed, int *arms)
{
	mach_port_t	child, th;
	natural_t	released = 0, first = 0, again = 0;
	unsigned	round;
	int		ok = 1, taken = 0;

	(*arms)++;
	memset(cons, 0, sizeof (*cons));
	if (child_start(AFTER_NAME, cons_giver, 0, &child, &th) != KERN_SUCCESS)
		ok = 0;
	for (round = 1; ok && !taken && round <= CONS_ROUNDS; round++) {
		cons->asked = 2 * round - 1;
		ok = cons_done(2 * round - 1);
		if (!ok)
			break;
		cons->asked = 2 * round;
		ok = cons_claim(&released, &first) == KERN_SUCCESS;
		if (!ok)
			break;
		ok = cons_done(2 * round)
		  && cons_claim(&released, &again) == KERN_SUCCESS;
		taken = ok && again != first;
		(void) device_io_port_unclaim(after_device, COM1_PORT);
	}
	child_end(child, th);

	if (taken)
		printf("io_claim_race: [7] WRONG — COM1 was claimed as another "
		       "task gave it back, and the kernel's console took it "
		       "after that: two write to it (round %u of %u) (#1213)\n",
		       round - 1, CONS_ROUNDS);
	else if (!ok)
		printf("io_claim_race: [7] WRONG — the task that is to give "
		       "COM1 back did not, or the port was not to be had "
		       "after it (round %u of %u) (#1213)\n", round,
		       CONS_ROUNDS);
	else {
		printf("io_claim_race: [7] COM1 was claimed as another task "
		       "gave it back, %u times, and the kernel's console did "
		       "not touch it after that (#1213)\n", CONS_ROUNDS);
		(*passed)++;
	}
}

static void
ask_console_ended(int *passed, int *arms)
{
	mach_port_t	child, th;
	natural_t	released = 0, from = 0;
	unsigned	round, in = 0;
	char		said[64];
	int		ok = 1, silent = 0;

	(*arms)++;
	for (round = 1; ok && !silent && round <= CONS_ROUNDS; round++) {
		memset(cons, 0, sizeof (*cons));
		ok = child_start(AFTER_NAME, cons_taker, 0, &child, &th)
		     == KERN_SUCCESS;
		if (ok)
			in += goes_in(th, &cons->done);
		child_end(child, th);
		if (!ok)
			break;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				     CONS_LATE_MS);
		(void) snprintf(said, sizeof (said), "io_claim_race: COM1 is "
				"nobody's, %u of %u", round, CONS_ROUNDS);
		printf("%s\n", said);
		ok = cons_claim(&released, &from) == KERN_SUCCESS;
		silent = ok && cons_log_has(from, said);
		(void) device_io_port_unclaim(after_device, COM1_PORT);
	}

	if (silent)
		printf("io_claim_race: [8] WRONG — a task was ended as it "
		       "claimed COM1, and the port is nobody's: what the "
		       "kernel's console said then is in its log alone (task "
		       "%u of %u) (#1213)\n", round - 1, CONS_ROUNDS);
	else if (!ok)
		printf("io_claim_race: [8] WRONG — a task to claim COM1 could "
		       "not be started, or the port was not to be had after "
		       "it (task %u of %u) (#1213)\n", round, CONS_ROUNDS);
	else if (in == 0) {
		printf("io_claim_race: [8] NOT ASKED — none of %u tasks came "
		       "as far as claiming COM1 (#563)\n", CONS_ROUNDS);
		(*arms)--;
	} else {
		printf("io_claim_race: [8] %u tasks were ended as they claimed "
		       "COM1, and after each the kernel's console writes to it "
		       "(#1213)\n", in);
		(*passed)++;
	}
}

/* The third role: see above, and fb.conf. */
static int
ask_console(mach_port_t device)
{
	natural_t	released = 0, klog_from = 0;
	mach_port_t	nobody;
	int		passed = 0, arms = 0, i;
	kern_return_t	kr;

	/*
	 * Who has spoken until now is the name server, which makes notices for
	 * itself as it starts and says each as it takes it.  It takes what
	 * comes to it in order, so it has said those once it has answered a
	 * question, and those that they brought once it has answered another.
	 */
	for (i = 0; i < 2; i++)
		(void) netname_look_up(name_server_port, "",
				       "io_claim_race console", &nobody);

	printf("io_claim_race: started, for the console's port (#1213)\n");
	after_device = device;
	after_alone = processors() < 2;
	cons = shared_page();
	if (cons == 0) {
		printf("io_claim_race: [7] WRONG — no page to share with a "
		       "child (#1213)\n");
		printf("io_claim_race: 0 of 2 arms passed -- WRONG\n");
		return 1;
	}

	kr = cons_claim(&released, &klog_from);
	if (kr == KERN_SUCCESS)
		(void) device_io_port_unclaim(device, COM1_PORT);
	if (kr != KERN_SUCCESS || released == 0) {
		printf("io_claim_race: [7], [8] NOT ASKED — %s (kr=%d) (#563)"
		       "\n", kr != KERN_SUCCESS ? "COM1 is another task's" :
		       "the kernel's console is not on COM1", (int)kr);
	} else {
		ask_console_claimed(&passed, &arms);
		ask_console_ended(&passed, &arms);
	}
	printf("io_claim_race: %d of %d arms passed%s\n", passed, arms,
	       passed == arms ? "" : " -- WRONG");
	return passed == arms ? 0 : 1;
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
	unsigned	torn = 0, empty = 0, odd_refusal = 0;
	struct odd_loser odd[ODD_NAMED];
	kern_return_t	empty_kr[2] = { 0, 0 };	/* the first round's */
	unsigned	behaved = 0, met = 0;
	unsigned	my_wins = 0;
	unsigned	elapsed = 0;
	struct race_window played;
	int		passed = 0, arms = 0, peer_gone = 0, out_of_time = 0;

	kr = bootstrap_ports(bootstrap_port, &host, &device, &lw, &lp, &sec);
	if (kr != KERN_SUCCESS)
		_exit(1);
	printf_init(device);

	if (strcmp(role, "console") == 0)
		return ask_console(device);
	if (judge)
		printf("io_claim_race: started (#538)\n");

	if (name_server_port == MACH_PORT_NULL) {
		if (judge) {
			printf("io_claim_race: WRONG — no name server port, "
			       "so the two halves cannot find each other\n");
			printf("io_claim_race: 0 of 7 arms passed -- WRONG\n");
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
		printf("io_claim_race: WRONG — could not register \"%s\"\n",
		       judge ? NAME_A : NAME_B);
		if (judge)
			printf("io_claim_race: 0 of 7 arms passed -- WRONG\n");
		return 1;
	}

	peer = find(judge ? NAME_B : NAME_A);
	if (peer == MACH_PORT_NULL || !watch(peer, mine)) {
		printf("io_claim_race: WRONG — \"%s\", the other half, could "
		       "not be %s (#1124)\n", judge ? NAME_B : NAME_A,
		       peer == MACH_PORT_NULL ? "waited for" : "watched");
		if (judge) {
			/* [1] to [3] are its own and the other half's.  [4],
			 * [5], [6] and [9] need no other half, so they are
			 * still asked. */
			arms += 3;
			ask_bar_overlap(device, &passed, &arms);
			ask_kernel_rulers(device, &passed, &arms);
			ask_after_the_end(device, &passed, &arms);
			ask_at_rest(device, &passed, &arms);
			printf("io_claim_race: %d of %d arms passed%s\n",
			       passed, arms, passed == arms ? "" : " -- WRONG");
		}
		return 1;
	}

	ncpu = processors();
	race_window_start(&played, 0);

	/*
	 * [1] The race.  Every round: barrier, claim, exchange, winner
	 * releases, judge.  The READY message carries a flag: 1 means "I play
	 * no more", so both halves stop together when either has played all its
	 * rounds or runs out of time.  And it says when its sender goes in
	 * (#1124): at the later of the two times, on two processors or more.
	 *
	 * 🔴 AND THE LAST ROUND HAS A BARRIER AFTER IT TOO (#1160).  It had
	 * none, and [3] asked for the range while the other half could still
	 * hold what it had won in that round: a claim leaked, said the arm.
	 */
	for (round = 0; ; round++) {
		struct race_msg	his;
		unsigned	last;
		uint64_t	at, in, out, no_later;
		natural_t	released = 0, klog_from = 0;
		kern_return_t	peer_kr;

		elapsed = race_window_ms(&played) / 1000;
		last = round == ROUNDS || elapsed >= BUDGET_S;

		if (!last && round % RESTED_EVERY == RESTED_EVERY - 1)
			(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
					     RESTED_MS);

		at = race_tsc() + RACE_LEAD;
		if (!tell(peer, MSG_READY, round, last, at, 0)
		    || !hear(mine, MSG_READY, round, &his)) {
			peer_gone = 1;
			break;
		}
		if (last || his.value) {
			out_of_time = round < ROUNDS;
			break;
		}

		if (judge && round != 0 && round % PROGRESS_EVERY == 0)
			printf("io_claim_race: %u rounds in %u s\n", round,
			       elapsed);

		/* Two counters that do not agree are waited for no longer than
		 * four times what two that do would ask. */
		if (his.from > at)
			at = his.from;
		no_later = race_tsc() + 4 * RACE_LEAD;
		if (ncpu >= 2)
			while ((in = race_tsc()) < at && in < no_later)
				__builtin_ia32_pause();

		in = race_tsc();
		kr = device_io_port_claim(device, RACE_PORT, RACE_COUNT,
					  &released, &klog_from);
		out = race_tsc();
		if (kr == KERN_SUCCESS)
			my_wins++;

		/* Exchange while still holding: see the header. */
		if (!tell(peer, MSG_RESULT, round, (unsigned)kr, in, out)
		    || !hear(mine, MSG_RESULT, round, &his)) {
			if (kr == KERN_SUCCESS)
				(void) device_io_port_unclaim(device, RACE_PORT);
			peer_gone = 1;
			break;
		}
		peer_kr = (kern_return_t)his.value;

		/* The next round's READY from this side is sent after this
		 * release, and the peer claims only after hearing it. */
		if (kr == KERN_SUCCESS)
			(void) device_io_port_unclaim(device, RACE_PORT);

		if (!judge)
			continue;

		if (in < his.until && his.from < out && out - in < RACE_UNWAITED
		    && his.until - his.from < RACE_UNWAITED)
			met++;

		{
			unsigned wins = (kr == KERN_SUCCESS)
				      + (peer_kr == KERN_SUCCESS);

			if (wins == 1) {
				kern_return_t loser = (kr == KERN_SUCCESS)
					? peer_kr : kr;

				behaved++;
				if (loser != KERN_NO_ACCESS) {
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
			else {
				if (empty++ == 0) {
					empty_kr[0] = kr;
					empty_kr[1] = peer_kr;
				}
			}
		}
	}

	if (!judge) {
		/* The other half says nothing the harness reads; the judge
		 * has both results.  It only records that it took part. */
		printf("io_claim_race b: %u rounds, won %u%s\n", round, my_wins,
		       peer_gone ? " -- WRONG, the other half ended (#1124)"
		       : "");
		return 0;
	}

	/* What was actually played, for every line below. */
	if (round < ROUNDS)
		printf("io_claim_race: %u of %u rounds played in %u s%s\n",
		       round, ROUNDS, elapsed,
		       out_of_time ? " — the time budget ended them" : "");

	arms++;
	if (peer_gone) {
		printf("io_claim_race: [1] WRONG — the other half ended, or "
		       "answered another round than it was asked, after %u "
		       "rounds, %u of them with one winner (#1124)\n", round,
		       behaved);
	} else if (torn != 0 || empty != 0) {
		printf("io_claim_race: [1] WRONG — in %u rounds the table was "
		       "torn %u time%s (two winners) and empty %u time%s (no "
		       "winner)\n", round, torn, torn == 1 ? "" : "s", empty,
		       empty == 1 ? "" : "s");
		if (empty != 0)
			printf("io_claim_race:     the first with no winner: a "
			       "was refused with %s and b with %s (#1105)\n",
			       claim_code_name(empty_kr[0]),
			       claim_code_name(empty_kr[1]));
	} else if (behaved == 0) {
		printf("io_claim_race: [1] NOT ASKED — no round was played in "
		       "%u s (#563)\n", elapsed);
		arms--;
	} else if (ncpu < 2) {
		printf("io_claim_race: [1] NOT ASKED — %u rounds, one winner "
		       "each, on %u processor (#563)\n", round, ncpu);
		printf("io_claim_race:     the scheduler serialised the two "
		       "claims; ask with -smp 2 or more\n");
		arms--;
	} else if (met == 0) {
		printf("io_claim_race: [1] NOT ASKED — %u rounds on %u "
		       "processors, one winner each, and in none were the two "
		       "claims in the kernel at one moment, with a slot for "
		       "each (#1124)\n", round, ncpu);
		arms--;
	} else {
		printf("io_claim_race: [1] %u rounds on %u processors, one "
		       "winner each — two writers never took one slot\n",
		       round, ncpu);
		printf("io_claim_race:     in %u of them the two claims were "
		       "in the kernel at one moment, with a slot for each "
		       "(#1124)\n", met);
		printf("io_claim_race:     a won %u, b won %u, with no pause "
		       "between two rounds (#1105)\n", my_wins,
		       behaved - my_wins);
		passed++;
	}

	/*
	 * [2] The loser was told WHY.  A refusal for the right reason is
	 * KERN_NO_ACCESS -- "another task holds it".  Any other code would
	 * mean a bad argument or a defect wearing the same outcome.
	 *
	 * KERN_RESOURCE_SHORTAGE is such a one: the loser had come first,
	 * found every free slot at rest, and was told that the table was full
	 * while the winner, a moment later, found one back (#602).  It waits
	 * for the slot now, and then finds the winner's claim (#1105).
	 */
	if (!peer_gone) {
		arms++;
		if (odd_refusal == 0) {
			printf("io_claim_race: [2] every loser was refused "
			       "with KERN_NO_ACCESS and nothing else\n");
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
	 * answering.  Asked whether the other half stayed or not: what a task
	 * holds is taken back before its ports die, and so before this one is
	 * told of its end (#1124).  The slots of the last rounds may all be at
	 * rest, and the kernel waits for one (#1105): KERN_NO_ACCESS is a claim
	 * still holding the range.
	 */
	arms++;
	{
		natural_t	released = 0, klog_from = 0;

		kr = device_io_port_claim(device, RACE_PORT, RACE_COUNT,
					  &released, &klog_from);
		if (kr == KERN_SUCCESS
		    && device_io_port_unclaim(device, RACE_PORT)
		       == KERN_SUCCESS) {
			printf("io_claim_race: [3] the range is free after the "
			       "last round — no claim leaked\n");
			passed++;
		} else
			printf("io_claim_race: [3] WRONG — the range is not "
			       "clean after the rounds (claim kr=%d, %s)\n",
			       (int)kr, claim_code_name(kr));
	}

	ask_bar_overlap(device, &passed, &arms);
	ask_kernel_rulers(device, &passed, &arms);
	ask_after_the_end(device, &passed, &arms);
	ask_at_rest(device, &passed, &arms);

	printf("io_claim_race: %d of %d arms passed%s\n", passed, arms,
	       passed == arms ? "" : " -- WRONG");
	return (passed == arms) ? 0 : 1;
}
