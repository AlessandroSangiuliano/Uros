/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -s: a wake of a waiting processor reaches it before its next tick (#738).
 *
 * A processor with nothing to do waits -- in MWAIT, or in HLT where MWAIT is
 * not one -- and is woken by the exchange on its idle word: a store into the
 * line MONITOR armed, or the IPI to a processor halted (x86_64/cpu/idle.c).  A
 * wake that misses leaves it asleep until its next tick, and nothing else
 * notices: the thread it was given runs up to ten milliseconds late.
 *
 * Processor P, not the master, has one thread bound to it, X, which waits on
 * an event; with nothing else to run, P goes through its passes and waits.
 * This thread, on the master, wakes X and watches, in a spin, for X to run:
 * how long that took, on this processor's TSC, and whether P's tick count
 * moved meanwhile, which X notes when it runs.  What the wake found in P's word
 * is read off the master's share of the counts, so each round is one of MWAIT
 * or HLT, and a round in which P was not waiting after all is not counted.
 *
 * A lost wake ends at whatever ends the wait next.  In HLT that is P's tick:
 * under KVM the halt is the host's, which runs P again only for an interrupt
 * of P's own.  In MWAIT it is P's tick on the metal, but under KVM with
 * cpu-pm=on the guest's MWAIT runs on the processor itself and ends at every
 * exit to the host -- a millisecond apart where the host's tick is 1000 Hz, as
 * on victus, ten times sooner than P's tick, so that ablating the read after
 * MONITOR left every round "before its next tick".  So a round in MWAIT is
 * lost when X ran more than a hundredth of a tick after the wake (100 us at
 * 100 Hz, where a wake that worked takes a few), and one in HLT when X met
 * P's tick.
 *
 * Two halves, each asked in its own rounds:
 *
 *   [wait]	P is woken while its word says it waits.
 *   [window]	P is woken while it is held between its last read of the word
 *		and the wait itself: a store there has to end the wait that
 *		follows, MONITOR having armed the line before the read, and an
 *		IPI stays pending until it, interrupts being off.
 *		idle_wake_window_probe() holds P there until the wake has gone;
 *		its call site is the widen's, so without the widen the probe
 *		never fires and this half says NOT ASKED.
 *
 * As in bound_ipi_test, a host that runs P late can make X meet a tick
 * though the wake came: with HLT, P's count of ASTs taken says whether the IPI
 * arrived, and a round where X met the tick with it is the host's.  A round
 * where X met the tick with no AST taken (HLT), or ran late at all (MWAIT), is
 * a lost wake; half the rounds or more lost is WRONG.
 */

#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/time_out.h>		/* timeout_ticks */

#include <cpu/idle_wake_test.h>
#include <cpu/ipi.h>			/* ipi_ast_counts */
#include <cpu/regs.h>			/* cpu_pause */
#include <power_save.h>			/* machine_idle_state, the counts */
#include <time/clock_event.h>		/* clock_event_ticks */
#include <time/tsc.h>			/* rdtsc */

#define	IW_ROUNDS	20	/* rounds of each half */
#define	IW_LATE		100	/* MWAIT: late past a hundredth of a tick */
#define	IW_SPIN_TICKS	50	/* how long the master spins for X */
#define	IW_TRIES	4	/* tries for each round counted */
#define	IW_WAIT		200	/* ticks: two seconds at 100 Hz */
/*
 * The longest the probe holds P: a count of pauses, CPU_SPIN_BUDGET's own unit
 * -- about 26 ms where it lasts 6.6 s (victus under KVM) -- and not a time,
 * because tsc_hz() stays zero where the TSC is not invariant, as under KVM
 * with cpu-pm=on, where a hold timed by it held nothing.  It only matters if
 * the test never lets P go.
 */
#define	IW_HOLD_SPINS	(CPU_SPIN_BUDGET / 256)

static processor_t		iw_p;
static int			iw_cpu = -1;
static int			iw_event;
static thread_t			iw_x;
static volatile int		iw_ready;
static volatile int		iw_ran;
static volatile int		iw_stop;
static volatile int		iw_gone;
static volatile unsigned long	iw_x_tick;	/* P's ticks, when X ran */
static volatile uint64_t	iw_x_asts;	/* P's ASTs, when X ran */
static uint64_t			iw_tick_tsc;	/* the master's TSC a tick */

/* The probe: armed for one processor, once. */
static volatile int		iw_armed_cpu = -1;
static volatile int		iw_in_window;
static volatile int		iw_release;

void
idle_wake_window_probe(int cpu)
{
	uint64_t	n;

	if (cpu != iw_armed_cpu)
		return;
	iw_armed_cpu = -1;
	iw_in_window = 1;
	for (n = 0; !iw_release && n < IW_HOLD_SPINS; n++)
		cpu_pause();
	iw_in_window = 0;
}

static void
iw_x_main(void)
{
	uint64_t	asts, replays;

	thread_bind(current_thread(), iw_p);
	thread_block((void (*)(void)) 0);	/* runs next where it is bound */
	iw_x = current_thread();
	iw_ready = 1;
	for (;;) {
		assert_wait((event_t) &iw_event, FALSE);
		if (iw_stop) {
			clear_wait(current_thread(), THREAD_AWAKENED, FALSE);
			break;
		}
		thread_block((void (*)(void)) 0);
		iw_x_tick = clock_event_ticks(iw_cpu);
		ipi_ast_counts(iw_cpu, &asts, &replays);
		iw_x_asts = asts;
		iw_ran = 1;
	}
	iw_gone = 1;
	thread_terminate_self();
}

static boolean_t
iw_wait_flag(volatile int *v)
{
	natural_t	t0 = timeout_ticks;

	while (*v == 0) {
		if (timeout_ticks - t0 >= IW_WAIT)
			return FALSE;
		mutex_pause();
	}
	return TRUE;
}

/*
 * P held in the window, watched in a spin: P waits there with interrupts off,
 * and a look once a tick left its tick pending through every hold, taken before
 * X could run -- under KVM, 20 rounds of 20 met the tick with the IPI taken.
 * The flag is on a line of its own, not the one P's MONITOR arms.
 */
static boolean_t
iw_spin_flag(volatile int *v)
{
	natural_t	t0 = timeout_ticks;

	while (*v == 0) {
		if (timeout_ticks - t0 >= IW_WAIT)
			return FALSE;
		cpu_pause();
	}
	return TRUE;
}

/* X blocked: waiting, and off P. */
static boolean_t
iw_x_blocked(void)
{
	natural_t	t0 = timeout_ticks;

	while ((iw_x->state & (TH_WAIT | TH_RUN)) != TH_WAIT) {
		if (timeout_ticks - t0 >= IW_WAIT)
			return FALSE;
		cpu_pause();
	}
	return TRUE;
}

/*
 * P's word says it waits.  Read once a tick, not in a spin: a processor that
 * reads the line P's MONITOR armed, again and again, can end P's MWAIT with no
 * store to it -- the SDM allows a wait to end for nothing, and victus's AMD
 * ends it on a read -- and under KVM with cpu-pm=on a spin here left 27 of 47
 * tries with P polling when the wake came, where reading once a tick leaves 6
 * of 26.
 *
 * 🔴 And not right after this processor's tick: under TCG the processors'
 * ticks come together, so P was taking its own then, and its word said polling
 * in every one of 200 looks -- WRONG, "P never waited".  So after each tick
 * this processor waits on its own TSC, reading nothing of P's, a part of a
 * tick that changes from look to look, from a tenth to nine tenths.
 */
static boolean_t
iw_p_waits(void)
{
	natural_t	t0 = timeout_ticks;
	uint64_t	d, w;
	uint32_t	s;
	unsigned	n;

	for (n = 0; ; n++) {
		mutex_pause();
		d = iw_tick_tsc * (10 + (n * 37) % 80) / 100;
		w = rdtsc();
		while (rdtsc() - w < d)
			cpu_pause();
		s = machine_idle_state(iw_cpu);
		if (s == MACHINE_IDLE_MWAIT || s == MACHINE_IDLE_HALTED)
			return TRUE;
		if (timeout_ticks - t0 >= IW_WAIT)
			return FALSE;
	}
}

struct iw_tally {
	unsigned	mwait_fast;	/* MWAIT, X in time */
	unsigned	mwait_lost;	/* MWAIT, X late or after P's tick */
	unsigned	hlt_fast;	/* HLT, X before P's tick */
	unsigned	hlt_late;	/* HLT, after the tick, the AST taken */
	unsigned	hlt_lost;	/* HLT, after the tick, no AST taken */
	unsigned	unwaiting;	/* P was not waiting, or not held */
	unsigned	unheld;		/* [window]: the probe never fired */
	uint64_t	mwait_max;	/* the longest wake in MWAIT, TSC */
	uint64_t	hlt_max;	/* the longest wake in HLT, TSC */
};

/* TSC ticks of this processor, in microseconds. */
static unsigned long
iw_us(uint64_t tsc)
{
	if (iw_tick_tsc == 0)
		return 0;
	return (unsigned long)(tsc * (1000000 / hz) / iw_tick_tsc);
}

/*
 * One round: 1 counted, 0 not counted, -1 stopped (with why).  In [window], P
 * is held by the probe before the wake, and the wake must have gone while it
 * was still held.
 */
static int
iw_round(int window, struct iw_tally *t, const char **stopped)
{
	struct machine_idle_counts	b, a;
	unsigned long			c0;
	uint64_t			a0, replays, t0, lat;
	int				held = 1, met, late;

	if (!iw_x_blocked()) {
		*stopped = "X did not block";
		return -1;
	}
	if (window) {
		iw_release = 0;
		iw_in_window = 0;
		iw_armed_cpu = iw_cpu;
		if (!iw_spin_flag(&iw_in_window)) {
			iw_armed_cpu = -1;
			t->unheld++;
			return 0;
		}
	} else if (!iw_p_waits()) {
		*stopped = "P never waited";
		return -1;
	}

	iw_ran = 0;
	ipi_ast_counts(iw_cpu, &a0, &replays);
	machine_idle_wake_counts_cpu(master_cpu, &b);
	c0 = clock_event_ticks(iw_cpu);
	t0 = rdtsc();
	thread_wakeup((event_t) &iw_event);
	if (window) {
		held = iw_in_window;	/* still held, so the wake went inside */
		iw_release = 1;
	}
	machine_idle_wake_counts_cpu(master_cpu, &a);
	while (!iw_ran && rdtsc() - t0 < IW_SPIN_TICKS * iw_tick_tsc)
		cpu_pause();
	lat = rdtsc() - t0;
	if (!iw_ran && !iw_wait_flag(&iw_ran)) {
		*stopped = "X, woken, did not run";
		return -1;
	}

	met = iw_x_tick != c0;
	late = lat > iw_tick_tsc / IW_LATE;
	if (!held) {
		t->unwaiting++;
		return 0;
	}
	if (a.mwait - b.mwait == 1 && a.knocks == b.knocks) {
		if (met || late)
			t->mwait_lost++;
		else
			t->mwait_fast++;
		if (lat > t->mwait_max)
			t->mwait_max = lat;
		return 1;
	}
	if (a.knocks - b.knocks == 1 && a.mwait == b.mwait) {
		if (lat > t->hlt_max)
			t->hlt_max = lat;
		if (!met)
			t->hlt_fast++;
		else if (iw_x_asts != a0)
			t->hlt_late++;
		else
			t->hlt_lost++;
		return 1;
	}
	t->unwaiting++;		/* polling, not yet waiting, or two wakes */
	return 0;
}

static void
iw_say(const char *half, const struct iw_tally *t, const char *stopped,
       unsigned tries)
{
	unsigned	mw = t->mwait_fast + t->mwait_lost;
	unsigned	hl = t->hlt_fast + t->hlt_late + t->hlt_lost;
	unsigned	asked = mw + hl;
	unsigned	lost = t->mwait_lost + t->hlt_lost;

	if (stopped != NULL)
		printf("idle_wake_test: [%s] WRONG — %s within %u ticks, after "
		       "%u of %u rounds (#738)\n", half, stopped, IW_WAIT, asked,
		       IW_ROUNDS);
	else if (asked == 0 && t->unheld != 0)
		printf("idle_wake_test: [%s] NOT ASKED — the probe never held "
		       "processor %d: no call site in this kernel (the widen "
		       "738-widen-window-before-the-wait adds one) (#738)\n",
		       half, iw_cpu);
	else if (asked == 0)
		printf("idle_wake_test: [%s] NOT ASKED — processor %d was not "
		       "waiting when the wake came in any of %u tries (#738)\n",
		       half, iw_cpu, tries);
	else if (lost * 2 >= asked)
		printf("idle_wake_test: [%s] WRONG — processor %d slept on a wake "
		       "in %u of %u rounds: %u of %u in MWAIT, late past %lu us, "
		       "%u of %u in HLT until its tick with no IPI taken (#738)\n",
		       half, iw_cpu, lost, asked, t->mwait_lost, mw,
		       iw_us(iw_tick_tsc / IW_LATE), t->hlt_lost, hl);
	else if ((lost + t->hlt_late) * 2 >= asked)
		printf("idle_wake_test: [%s] NOT ASKED — processor %d met its "
		       "tick in %u of %u rounds, %u of them with the IPI taken "
		       "late: this host runs it late (#738)\n", half, iw_cpu,
		       lost + t->hlt_late, asked, t->hlt_late);
	else
		printf("idle_wake_test: [%s] PASS — processor %d was woken in "
		       "time in %u of %u rounds, %u in MWAIT and %u in HLT; %u met "
		       "a tick with the IPI late, %u slept on the wake; %u tries "
		       "not counted (#738)\n", half, iw_cpu,
		       t->mwait_fast + t->hlt_fast, asked, mw, hl, t->hlt_late,
		       lost, t->unwaiting + t->unheld);
	if (stopped == NULL && asked != 0)
		printf("idle_wake_test: [%s] the longest wake: %lu us in MWAIT, "
		       "%lu us in HLT, on the waker's TSC (#738)\n", half,
		       iw_us(t->mwait_max), iw_us(t->hlt_max));
}

/*
 * The master's TSC over ten of its ticks: the unit the latency is judged in,
 * since tsc_hz() stays zero where the TSC is not invariant.
 */
static uint64_t
iw_measure_tick(void)
{
	natural_t	t0 = timeout_ticks;
	uint64_t	a;

	while (timeout_ticks == t0)
		cpu_pause();
	a = rdtsc();
	t0 = timeout_ticks;
	while (timeout_ticks - t0 < 10)
		cpu_pause();
	return (rdtsc() - a) / 10;
}

static void
iw_half(int window)
{
	struct iw_tally	t = { 0 };
	const char	*stopped = NULL;
	unsigned	tries, counted = 0;
	int		r;

	for (tries = 0; tries < IW_ROUNDS * IW_TRIES && counted < IW_ROUNDS;
	     tries++) {
		r = iw_round(window, &t, &stopped);
		if (r < 0)
			break;
		counted += (unsigned) r;
		if (window && t.unheld != 0 && counted == 0)
			break;		/* no probe: one try says it */
		mutex_pause();		/* a different phase of P's tick */
	}
	iw_say(window ? "window" : "wait", &t, stopped, tries);
}

void
idle_wake_test(void)
{
	thread_t	self = current_thread();
	int		i, ncpu = 0;

	iw_cpu = -1;
	for (i = 0; i < NCPUS; i++) {
		processor_t p = cpu_to_processor(i);

		if (p == PROCESSOR_NULL || p->state == PROCESSOR_OFF_LINE)
			continue;
		ncpu++;
		if (i != master_cpu)
			iw_cpu = i;
	}
	if (ncpu < 2 || iw_cpu < 0) {
		printf("idle_wake_test: NOT ASKED — %d processor(s): the wake "
		       "has to come from another processor than the one that "
		       "waits (#738)\n", ncpu);
		return;
	}
	iw_p = cpu_to_processor(iw_cpu);
	thread_bind(self, master_processor);
	thread_block((void (*)(void)) 0);

	iw_stop = 0;
	iw_ready = 0;
	iw_gone = 0;
	iw_x = THREAD_NULL;
	if (kernel_thread(kernel_task, iw_x_main, (char *) 0) == THREAD_NULL ||
	    !iw_wait_flag(&iw_ready)) {
		thread_bind(self, PROCESSOR_NULL);
		printf("idle_wake_test: NOT ASKED — X did not reach processor "
		       "%d in %u ticks (#738)\n", iw_cpu, IW_WAIT);
		return;
	}

	iw_tick_tsc = iw_measure_tick();
	printf("idle_wake_test: starting: X, bound to processor %d, woken from "
	       "processor %d, %u rounds while it waits and %u held between its "
	       "last read and its wait; a tick is %llu TSC here (#738)\n",
	       iw_cpu, master_cpu, IW_ROUNDS, IW_ROUNDS,
	       (unsigned long long) iw_tick_tsc);

	iw_half(0);
	iw_half(1);

	iw_stop = 1;
	thread_wakeup((event_t) &iw_event);
	(void) iw_wait_flag(&iw_gone);
	thread_bind(self, PROCESSOR_NULL);
}
