/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -s: a wake of a waiting processor reaches it, and at once (#738).
 *
 * A processor with nothing to do waits -- in MWAIT, or in HLT where MWAIT is
 * not one -- and is woken by the exchange on its idle word: a store into the
 * line MONITOR armed, or the IPI to a processor halted (x86_64/cpu/idle.c).  A
 * wake that misses leaves it asleep until it takes an interrupt for something
 * else, and nothing else notices: the thread it was given runs late, by up to
 * ten milliseconds when that was the processor's next tick, and by as long as
 * it takes since a processor with nothing to run has none (#1026).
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
 * P's tick, or ran more than a tick after the wake, P's stopped (#1026).
 *
 * Five halves, each asked in its own rounds:
 *
 *   [wait]	P is woken while it says it waits.
 *   [window]	P is woken while it is held between its last read of the word
 *		and the wait itself: a store there has to end the wait that
 *		follows, MONITOR having armed the line before the read, and an
 *		IPI stays pending until it, interrupts being off.
 *		idle_wake_window_probe() holds P there until the wake has gone;
 *		its call site is the widen's, so without the widen the probe
 *		never fires and this half says NOT ASKED.
 *   [call]	a cross-call to P while it says it waits: the store in
 *		MWAIT, which ends the wait, and the call's interrupt in HLT.
 *		Lost and judged as a wake is, with P's tick read by the call
 *		itself and P's call interrupts (ipi_call_interrupts()) in place
 *		of its ASTs.
 *   [call poll] a cross-call to P while it polls, just after X blocked
 *		there: the store, which the poll sees, and the call taken as P
 *		leaves the poll.  Later than a hundredth of a tick is lost; a
 *		try in which the poll was over before the call is not counted.
 *   [call busy] a cross-call to P while X spins there with interrupts on:
 *		the call's interrupt, since no store reaches a running thread.
 *		X stops once the call has run or after two of P's ticks, so a
 *		call left for X to finish shows as late.
 *
 * And in every call round the call must run on P once.  Twice is an answer
 * counted twice, which lets a shootdown's sender go on before another target
 * has emptied its TLB (x86_64/cpu/ipi.c, call_gen): one such round is WRONG.
 * idle_wake_retire_probe() holds each [call busy] call open until P is back
 * in its wait, the window a second run would come in; its call site is the
 * widen's (ablations/738-widen-retire-late.patch).
 *
 * As in bound_ipi_test, a host that runs P late can make X meet a tick
 * though the wake came: with HLT, P's count of ASTs taken says whether the IPI
 * arrived, and a round where X met the tick with it is the host's.  Whether one
 * was sent is asked of the processor that sends it (ipi_asts_sent(),
 * ipi_calls_sent()): of P's count alone, an AST that some other thread's wakeup
 * brought in the two seconds after was taken for the one that had been left out
 * (#1122).  A wake that sent none is lost, and so is one whose IPI has not come
 * in IW_WAIT ticks more: one is WRONG, as is a call to P halted or running.
 *
 * With MWAIT, and for a poll, there is no interrupt to look for, and a round in
 * which X ran late is lost by the test's count and may be the host's all the
 * same: half of them or more is WRONG, and fewer are said (#1122).  Little is
 * let through by that.  A wake whose store is not made is lost in every round
 * of [wait], and one that comes between P's read and its MWAIT, which would be
 * lost now and then, is what [window] makes in every round.
 */

#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/time_out.h>		/* timeout_ticks */

#include <cpu/bound_thread.h>
#include <cpu/idle_wake_test.h>
#include <cpu/ipi.h>			/* ipi_ast_counts */
#include <cpu/regs.h>			/* cpu_pause */
#include <power_save.h>			/* machine_idle_state, the counts */
#include <time/clock_event.h>		/* clock_event_ticks */
#include <time/tsc.h>			/* rdtsc */

#define	IW_ROUNDS	20	/* rounds of each half */
#define	IW_LATE		100	/* MWAIT: late past a hundredth of a tick */
/*
 * The cross-calls' late, where the defect each half is there for shows: a
 * call left for X to finish waits one or two of P's ticks, so [call busy] is
 * late past half a tick, and a call the idle loop never takes is never
 * answered at all, so [call poll] is late past a tenth.  Under TCG, on omen,
 * a call that worked took up to 102 us running and 184 us polling, past the
 * hundredth that judges MWAIT.
 */
#define	IW_LATE_POLL	10
#define	IW_LATE_BUSY	2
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

/* The cross-call rounds. */
struct iw_call_rec {
	volatile unsigned	runs;		/* times the call ran on P */
	volatile unsigned long	tick;		/* P's ticks when it last ran */
};

/*
 * Static, not on the sender's stack: a call run once too often, the defect a
 * round looks for, writes here after the sender has moved on.
 */
static struct iw_call_rec		iw_rec;
static struct iw_call_rec * volatile	iw_busy_rec;	/* X spins for it */
static volatile int		iw_x_spin;	/* X spins once woken */
static volatile int		iw_spinning;	/* X is spinning */
static volatile int		iw_retire_armed;
static volatile unsigned	iw_retire_held;	/* calls the probe held */

void
idle_wake_retire_probe(uint64_t mask)
{
	uint64_t	n;
	uint32_t	s;

	if (!iw_retire_armed || iw_cpu < 0 || mask != (1ULL << iw_cpu) ||
	    cpu_number() != master_cpu)
		return;
	iw_retire_armed = 0;
	for (n = 0; n < IW_HOLD_SPINS; n++) {
		s = machine_idle_state(iw_cpu);
		if (s == MACHINE_IDLE_MWAIT || s == MACHINE_IDLE_HALTED)
			break;
		cpu_pause();
	}
	iw_retire_held++;
}

static void
iw_call_fn(void *arg)
{
	struct iw_call_rec	*r = arg;

	r->tick = clock_event_ticks(iw_cpu);
	r->runs++;
}

/*
 * [call busy]: X spins on P with interrupts on until the master's call has
 * run there or P's tick has come twice.
 */
static void
iw_x_spin_for_call(void)
{
	unsigned long		c0 = clock_event_ticks(iw_cpu);
	struct iw_call_rec	*r;

	iw_spinning = 1;
	for (;;) {
		r = iw_busy_rec;
		if (r != NULL && r->runs != 0)
			break;
		if (clock_event_ticks(iw_cpu) - c0 >= 2)
			break;
		cpu_pause();
	}
	iw_spinning = 0;
}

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
	thread_block();	/* runs next where it is bound */
	iw_x = current_thread();
	iw_ready = 1;
	for (;;) {
		assert_wait((event_t) &iw_event, FALSE);
		if (iw_stop) {
			clear_wait(current_thread(), THREAD_AWAKENED, FALSE);
			break;
		}
		thread_block();
		iw_x_tick = clock_event_ticks(iw_cpu);
		ipi_ast_counts(iw_cpu, &asts, &replays);
		iw_x_asts = asts;
		if (iw_x_spin)
			iw_x_spin_for_call();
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

/* A round in which P met its tick first: did its interrupt come at all? */
static boolean_t
iw_irq_came(boolean_t call, uint64_t before)
{
	natural_t	t0 = timeout_ticks;
	uint64_t	n, replays;

	for (;;) {
		if (call)
			n = ipi_call_interrupts(iw_cpu);
		else
			ipi_ast_counts(iw_cpu, &n, &replays);
		if (n != before)
			return TRUE;
		if (timeout_ticks - t0 >= IW_WAIT)
			return FALSE;
		mutex_pause();
	}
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
 * P says it waits, on its own line (machine_idle_state()), which nothing arms.
 * Not the word: a read of the line P's MONITOR armed can end P's MWAIT with no
 * store to it -- the SDM allows a wait to end for nothing, and AMD ends it on a
 * read.  Read here once a tick, the word found P awake when the wake came in 78
 * of 80 tries on pavillion's Zen 2 metal, and under KVM with cpu-pm=on on
 * victus a spin on it left 27 of 47 with P polling.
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
	unsigned	hlt_late;	/* HLT, after the tick, the AST late */
	unsigned	hlt_lost;	/* HLT, the AST unsent or never come */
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
	uint64_t			a0, s0, replays, t0, lat;
	int				held = 1, met, late, sent;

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
	s0 = ipi_asts_sent(master_cpu);
	t0 = rdtsc();
	thread_wakeup((event_t) &iw_event);
	sent = ipi_asts_sent(master_cpu) != s0;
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

	met = iw_x_tick != c0 || lat > iw_tick_tsc;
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
		if (!sent)
			t->hlt_lost++;
		else if (!met)
			t->hlt_fast++;
		else if (iw_x_asts != a0 || iw_irq_came(FALSE, a0))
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
	else if (t->hlt_lost != 0 || lost * 2 >= asked)
		printf("idle_wake_test: [%s] WRONG — processor %d slept on a wake "
		       "in %u of %u rounds: %u of %u in MWAIT, late past %lu us, "
		       "%u of %u in HLT, the IPI not sent or never come "
		       "(#738)\n",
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
		if (t.hlt_lost != 0)
			break;		/* never sent: one says it */
		mutex_pause();		/* a different phase of P's tick */
	}
	iw_say(window ? "window" : "wait", &t, stopped, tries);
}

/*
 * P says POLLING: read in a spin, since the poll lasts some microseconds
 * after X blocked, on P's own line, which a spin does not disturb; once P
 * says it waits, the poll is over and the try is not counted.
 */
static boolean_t
iw_p_polls(void)
{
	natural_t	t0 = timeout_ticks;
	uint32_t	s;

	for (;;) {
		s = machine_idle_state(iw_cpu);
		if (s == MACHINE_IDLE_POLLING)
			return TRUE;
		if (s == MACHINE_IDLE_MWAIT || s == MACHINE_IDLE_HALTED)
			return FALSE;			/* the poll is over */
		if (timeout_ticks - t0 >= 2)
			return FALSE;
		cpu_pause();
	}
}

#define	IW_CALL_WAIT	0	/* [call]: P waits */
#define	IW_CALL_POLL	1	/* [call poll]: P polls */
#define	IW_CALL_BUSY	2	/* [call busy]: X spins on P */

struct iw_ctally {
	unsigned	mwait_fast;	/* [call] MWAIT, in time */
	unsigned	mwait_lost;	/* [call] MWAIT, late or after P's tick */
	unsigned	hlt_fast;	/* [call] HLT, before P's tick */
	unsigned	hlt_late;	/* [call] HLT, after it, its IPI late */
	unsigned	hlt_lost;	/* [call] HLT, its IPI unsent, lost */
	unsigned	fast;		/* [call poll], [call busy]: in time */
	unsigned	lost;		/* [call poll], [call busy]: late */
	unsigned	unsent;		/* [call busy]: the same of its IPI */
	unsigned	twice;		/* rounds whose call ran more than once */
	unsigned	uncounted;	/* P not as the half asks when called */
	uint64_t	mwait_max;	/* the longest calls, TSC */
	uint64_t	hlt_max;
	uint64_t	max;
};

/* The divisor of a tick past which a call of this half is late. */
static unsigned
iw_call_late(int kind)
{
	return kind == IW_CALL_POLL ? IW_LATE_POLL :
	       kind == IW_CALL_BUSY ? IW_LATE_BUSY : IW_LATE;
}

/*
 * One cross-call round: 1 counted, 0 not counted, -1 stopped (with why).
 * The call's latency is the sender's, on this processor's TSC: the call
 * returns once P has answered.
 */
static int
iw_call_round(int kind, struct iw_ctally *t, const char **stopped)
{
	struct machine_idle_counts	b, a;
	unsigned long			c0;
	uint64_t			e0, s0, t0, lat;
	int				met, late, irq, sent;

	if (!iw_x_blocked()) {
		*stopped = "X did not block";
		return -1;
	}
	iw_rec.runs = 0;
	iw_rec.tick = 0;
	if (kind == IW_CALL_WAIT) {
		if (!iw_p_waits()) {
			*stopped = "P never waited";
			return -1;
		}
	} else {
		/* X runs on P: for [call poll] it blocks again at once, and
		 * P polls; for [call busy] it spins until the call has run. */
		iw_busy_rec = kind == IW_CALL_BUSY ? &iw_rec : NULL;
		iw_x_spin = kind == IW_CALL_BUSY;
		iw_spinning = 0;
		iw_ran = 0;
		thread_wakeup((event_t) &iw_event);
		if (!iw_spin_flag(kind == IW_CALL_BUSY ? &iw_spinning : &iw_ran)) {
			iw_x_spin = 0;
			*stopped = "X, woken, did not run";
			return -1;
		}
		if (kind == IW_CALL_POLL && !iw_p_polls()) {
			t->uncounted++;
			return 0;
		}
		iw_retire_armed = kind == IW_CALL_BUSY;
	}

	machine_idle_wake_counts_cpu(master_cpu, &b);
	e0 = ipi_call_interrupts(iw_cpu);
	c0 = clock_event_ticks(iw_cpu);
	s0 = ipi_calls_sent(master_cpu);
	t0 = rdtsc();
	ipi_call_mask(1ULL << iw_cpu, iw_call_fn, &iw_rec);
	lat = rdtsc() - t0;
	sent = ipi_calls_sent(master_cpu) != s0;
	machine_idle_wake_counts_cpu(master_cpu, &a);
	iw_retire_armed = 0;
	irq = ipi_call_interrupts(iw_cpu) != e0;
	met = iw_rec.tick != c0 || lat > iw_tick_tsc;
	late = lat > iw_tick_tsc / iw_call_late(kind);

	if (kind == IW_CALL_BUSY) {
		if (!iw_wait_flag(&iw_ran)) {
			*stopped = "X did not stop spinning";
			return -1;
		}
		iw_x_spin = 0;
		iw_busy_rec = NULL;
	}
	if (iw_rec.runs > 1)
		t->twice++;

	if (kind == IW_CALL_WAIT && a.call_mwait - b.call_mwait == 1) {
		if (met || late)
			t->mwait_lost++;
		else
			t->mwait_fast++;
		if (lat > t->mwait_max)
			t->mwait_max = lat;
		return 1;
	}
	if (kind == IW_CALL_WAIT && a.call_halted - b.call_halted == 1) {
		if (!sent)
			t->hlt_lost++;
		else if (!met)
			t->hlt_fast++;
		else if (irq || iw_irq_came(TRUE, e0))
			t->hlt_late++;
		else
			t->hlt_lost++;
		if (lat > t->hlt_max)
			t->hlt_max = lat;
		return 1;
	}
	if ((kind == IW_CALL_POLL && a.call_polling - b.call_polling == 1) ||
	    (kind == IW_CALL_BUSY && a.call_running - b.call_running == 1)) {
		if (kind == IW_CALL_BUSY &&
		    (!sent || (late && !irq && !iw_irq_came(TRUE, e0))))
			t->unsent++;
		if (late)
			t->lost++;
		else
			t->fast++;
		if (lat > t->max)
			t->max = lat;
		return 1;
	}
	t->uncounted++;		/* P was not as the half asks when called */
	return 0;
}

static void
iw_call_say(int kind, const struct iw_ctally *t, const char *stopped,
	    unsigned tries)
{
	static const char *const	half[] =
	    { "call", "call poll", "call busy" };
	unsigned	mw = t->mwait_fast + t->mwait_lost;
	unsigned	hl = t->hlt_fast + t->hlt_late + t->hlt_lost;
	unsigned	asked = kind == IW_CALL_WAIT ? mw + hl :
				t->fast + t->lost;
	unsigned	lost = kind == IW_CALL_WAIT ?
			       t->mwait_lost + t->hlt_lost : t->lost;

	if (stopped != NULL)
		printf("idle_wake_test: [%s] WRONG — %s within %u ticks, after "
		       "%u of %u rounds (#738)\n", half[kind], stopped, IW_WAIT,
		       asked, IW_ROUNDS);
	else if (t->twice != 0)
		printf("idle_wake_test: [%s] WRONG — the call ran more than once "
		       "on processor %d in %u of %u rounds: an answer counted "
		       "twice (#738)\n", half[kind], iw_cpu, t->twice, asked);
	else if (asked == 0)
		printf("idle_wake_test: [%s] NOT ASKED — processor %d was not "
		       "%s when the call came in any of %u tries (#738)\n",
		       half[kind], iw_cpu, kind == IW_CALL_WAIT ? "waiting" :
		       kind == IW_CALL_POLL ? "polling" : "running X", tries);
	else if (kind == IW_CALL_WAIT &&
		 (t->hlt_lost != 0 || lost * 2 >= asked))
		printf("idle_wake_test: [call] WRONG — processor %d slept on a "
		       "call in %u of %u rounds: %u of %u in MWAIT, late past %lu "
		       "us, %u of %u in HLT, the interrupt not sent or never "
		       "come (#738)\n", iw_cpu, lost, asked, t->mwait_lost, mw,
		       iw_us(iw_tick_tsc / IW_LATE), t->hlt_lost, hl);
	else if (t->unsent != 0 || lost * 2 >= asked)
		printf("idle_wake_test: [%s] WRONG — processor %d, %s, answered "
		       "later than %lu us in %u of %u rounds, the longest %lu "
		       "us, and in %u its interrupt was not sent, or never "
		       "came (#738)\n",
		       half[kind], iw_cpu,
		       kind == IW_CALL_POLL ? "polling" : "running X",
		       iw_us(iw_tick_tsc / iw_call_late(kind)), lost, asked,
		       iw_us(t->max), t->unsent);
	else if (kind == IW_CALL_WAIT && (lost + t->hlt_late) * 2 >= asked)
		printf("idle_wake_test: [call] NOT ASKED — processor %d met its "
		       "tick in %u of %u rounds, %u of them with the interrupt "
		       "taken late: this host runs it late (#738)\n", iw_cpu,
		       lost + t->hlt_late, asked, t->hlt_late);
	else if (kind == IW_CALL_WAIT)
		printf("idle_wake_test: [call] PASS — processor %d answered in "
		       "time in %u of %u rounds, %u by the store in MWAIT and %u "
		       "by the interrupt in HLT, the longest %lu and %lu us; %u "
		       "tries not counted (#738)\n", iw_cpu,
		       t->mwait_fast + t->hlt_fast, asked, mw, hl,
		       iw_us(t->mwait_max), iw_us(t->hlt_max), t->uncounted);
	else
		printf("idle_wake_test: [%s] PASS — processor %d, %s, answered %s "
		       "in time in %u of %u rounds, the longest %lu us; %u tries "
		       "not counted, %u held open (#738)\n", half[kind], iw_cpu,
		       kind == IW_CALL_POLL ? "polling" : "running X",
		       kind == IW_CALL_POLL ? "by the store" : "by the interrupt",
		       t->fast, asked, iw_us(t->max), t->uncounted,
		       iw_retire_held);
}

static void
iw_call_half(int kind)
{
	struct iw_ctally	t = { 0 };
	const char		*stopped = NULL;
	unsigned		tries, counted = 0;
	int			r;

	for (tries = 0; tries < IW_ROUNDS * IW_TRIES && counted < IW_ROUNDS;
	     tries++) {
		r = iw_call_round(kind, &t, &stopped);
		if (r < 0)
			break;
		counted += (unsigned) r;
		if (t.hlt_lost != 0 || t.unsent != 0)
			break;		/* never sent: one says it */
		mutex_pause();		/* a different phase of P's tick */
	}
	iw_call_say(kind, &t, stopped, tries);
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
	thread_block();

	iw_stop = 0;
	iw_ready = 0;
	iw_gone = 0;
	iw_x = THREAD_NULL;
	iw_tick_tsc = iw_measure_tick();
	printf("idle_wake_test: starting: X, bound to processor %d, woken from "
	       "processor %d, and calls to it; %u rounds of [wait], [window], "
	       "[call], [call poll] and [call busy]; a tick is %llu TSC here "
	       "(#738)\n", iw_cpu, master_cpu, IW_ROUNDS,
	       (unsigned long long) iw_tick_tsc);
	if (kernel_thread(kernel_task, iw_x_main, (char *) 0) == THREAD_NULL ||
	    !bound_thread_ran("idle_wake_test", "X", iw_cpu, &iw_ready)) {
		iw_stop = 1;
		thread_wakeup((event_t) &iw_event);
		thread_bind(self, PROCESSOR_NULL);
		return;
	}

	iw_half(0);
	iw_half(1);
	iw_call_half(IW_CALL_WAIT);
	iw_call_half(IW_CALL_POLL);
	iw_call_half(IW_CALL_BUSY);

	iw_stop = 1;
	thread_wakeup((event_t) &iw_event);
	(void) iw_wait_flag(&iw_gone);
	thread_bind(self, PROCESSOR_NULL);
}
