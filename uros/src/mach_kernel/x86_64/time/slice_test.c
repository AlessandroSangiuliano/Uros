/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * slice_test.c — a slice ends at its deadline (#1027)
 *
 * What a thread may have before one as good as it takes over is a time, and
 * ends where that time does.  It was counted in the ticks that found the
 * thread, so a slice ended at a tick: up to ten milliseconds off.
 *
 * A and B, equals, are bound to one processor and spin, each reading the TSC:
 * where a turn began and where it ended is what they read, and nothing the
 * scheduler keeps.  They stand at the worst priority that a timesharing thread
 * has, where what they use no longer tells them apart.  This thread, better
 * than both and bound with them, starts them and sleeps.
 *
 * [whole] A and B are made ready one to eight milliseconds after a tick, and a
 *     whole slice of each is timed.  A turn off by more than ST_OFF_US ended
 *     somewhere else: at a tick, it is off by five milliseconds one time with
 *     another.  More than one in four is WRONG; fewer are the host's, which
 *     stops a virtual processor for longer than that.
 *
 * [idle] The same of two that a callout makes ready on their processor while it
 *     has nothing to run: the thread that an idle processor is given has a
 *     slice of its own, and not what the idle thread had, which is none.
 *
 * [left] A slice goes on with what was left of it.  This thread wakes in the
 *     middle of A's, runs for a while and sleeps again: A must have the rest,
 *     and no more, before B has the processor.  Judged as [whole].
 *
 * [over] A thread that wakes where an equal has had its slice and nobody was
 *     waiting has the processor at once.  A spins past the end of its slice
 *     while B sleeps, and B is woken by a callout in the clock's interrupt,
 *     which notes the time.  Half of the wakes or more later than ST_OFF_US is
 *     WRONG.
 *
 * [tick] A slice that ends a few microseconds past an interrupt of the clock's
 *     ends with it, and takes none of its own: as one as long as a tick does
 *     each time, begun as a tick ended the slice before.  This thread's is
 *     made to end ST_NEAR_US past what the timer is armed for, ST_TICKS times,
 *     and the interrupts around that are counted: two in more than one time of
 *     four is WRONG.  Counted over the turns of two threads, it was the host's
 *     lateness that told: one interrupt 60 us late, and every turn after it
 *     ended too far from the tick (13 of 21 under KVM on omen, 29/12).
 *
 * [short] A round-robin thread has a quantum of its own, and it may be shorter
 *     than a tick: A and B have ST_SHORT_US each.  Judged as [whole].
 *
 * [once] An interrupt programs the processor's timer once, the one that ends a
 *     slice too, whose next deadline is known only when the next thread is.
 *     The timer's interrupts and the times that it was programmed are counted
 *     over [short]'s slices, whose ends come before the next tick: more of the
 *     second than of the first by half of the slices is WRONG.
 *
 * [kept] A thread whose return handlers are to run as its slice ends loses the
 *     end no more than the handlers: ast_taken() runs these and leaves, and
 *     what else it had taken from the processor's word was gone.  This thread
 *     raises the two together, and looks at the word after it: the end must be
 *     there still.  An interrupt may take it in between, so it is asked
 *     ST_KEPT times, and gone more than half of them is WRONG.
 *
 * NOT ASKED where the tick alone ends a slice (clock_event_by_deadline()).
 *
 * -k, after turn_test.
 */

#include <stdint.h>

#include <kern/ast.h>
#include <kern/callout.h>
#include <kern/cpu_number.h>
#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/time_out.h>

#include <mach/policy.h>
#include <mach/mach_host_server.h>	/* thread_set_policy */

#include <cpu/bound_thread.h>
#include <cpu/regs.h>			/* cpu_pause */
#include <time/clock_event.h>
#include <time/slice_test.h>
#include <time/tsc.h>

#define	ST_SLICE_NS	(sched_slice_us * 1000ULL)
#define	ST_PHASES	8		/* a turn begins this many ways */
#define	ST_PHASE_US	1000		/* past a tick, one and the next */
#define	ST_OFF_US	1000		/* an end this far off is a tick's */
#define	ST_NAPS		8		/* [over] */
#define	ST_NAP_MORE_NS	1100000ULL	/* each, on top of a slice and half */
#define	ST_NEAR_US	40		/* [tick]: past the interrupt, */
#define	ST_TICKS	20		/* and how many times */
#define	ST_KEPT		20
#define	ST_SHORT_US	3000		/* [short]'s and [once]'s slices */
#define	ST_MANY		40		/* and how many */
#define	ST_WAIT_MS	10000		/* for what comes */
#define	ST_TURNS	64
#define	ST_RESULTS	(2 * ST_PHASES)

static processor_t	st_on;			/* where the three run */
static int		st_event[2];
static int		st_nap_event;		/* nobody signals it */
static volatile int	st_parked[2], st_gone[2];
static volatile int	st_stop, st_over, st_leave;

/* The turns, in the order they began, as the thread that had each saw it. */
static struct st_turn {
	volatile uint64_t	begin, end;
} st_turn[ST_TURNS];
static volatile int	st_turns;
static volatile int	st_owner;

/* [over]: when B was made ready, and how long after it ran. */
static struct callout	st_callout;
static volatile uint64_t st_fired;
static volatile uint64_t st_late[ST_NAPS];
static volatile int	st_naps;

static int64_t		st_off[ST_RESULTS];
static int		st_offs;
static int		st_wrong, st_unasked;
static thread_t		st_who[2];

static uint64_t
st_us(uint64_t tsc)
{
	return tsc / (tsc_hz() / 1000000);
}

static uint64_t
st_tsc(uint64_t ns)
{
	return ns / 1000 * (tsc_hz() / 1000000);
}

static void
st_nap(uint64_t ns)
{
	assert_wait((event_t) &st_nap_event, FALSE);
	thread_set_timeout_ns(ns);
	thread_block();
}

/* One that spins, writing down the turns it has. */
static void
st_spin(int me)
{
	int		mine = -1;
	uint64_t	now;

	while (!st_stop) {
		now = rdtsc();
		if (st_owner == me) {
			if (mine >= 0)
				st_turn[mine].end = now;
			continue;
		}
		st_owner = me;
		mine = st_turns < ST_TURNS ? st_turns : -1;
		if (mine < 0)
			continue;
		now = rdtsc();		/* that one is of its last turn */
		st_turn[mine].begin = st_turn[mine].end = now;
		st_turns = mine + 1;
	}
}

static void
st_fire(void *arg)
{
	(void) arg;
	st_fired = rdtsc();
	thread_wakeup((event_t) &st_callout);
}

/* [over]'s B: it sleeps past the end of A's slice, each time a little more. */
static void
st_sleeps(uint64_t slice)
{
	int	i;

	for (i = 0; i < ST_NAPS; i++) {
		st_fired = 0;
		assert_wait((event_t) &st_callout, FALSE);
		(void) callout_reset_on(&st_callout,
				slice + slice / 2 + i * ST_NAP_MORE_NS, 0,
				st_fire, (void *) 0, cpu_number(),
				C_DIRECT_EXEC);
		thread_block();
		st_late[i] = rdtsc() - st_fired;
		st_naps = i + 1;
	}
	(void) callout_drain(&st_callout);
	st_stop = 1;
}

static void
st_thread(int me)
{
	st_who[me] = current_thread();
	thread_bind(current_thread(), st_on);
	thread_block();			/* runs next where it is bound */
	thread_set_own_priority(LPRI);
	for (;;) {
		assert_wait((event_t) &st_event[me], FALSE);
		st_parked[me] = 1;
		thread_block();
		if (st_leave)
			break;
		if (st_over && me == 1)
			st_sleeps(ST_SLICE_NS);
		else
			st_spin(me);
	}
	st_gone[me] = 1;
	thread_terminate_self();
}

static void
st_a(void)
{
	st_thread(0);
}

static void
st_b(void)
{
	st_thread(1);
}

static int
st_both(volatile int *what)
{
	int	ms;

	for (ms = 0; !(what[0] && what[1]); ms += 10) {
		if (ms >= ST_WAIT_MS)
			return 0;
		st_nap(10000000ULL);
	}
	return 1;
}

/* This long after a tick, with nothing noted yet. */
static void
st_past_a_tick(uint64_t after)
{
	unsigned	cpu = (unsigned) cpu_number();
	unsigned long	ticks = clock_event_ticks(cpu);
	uint64_t	t0 = rdtsc(), most = st_tsc(100000000ULL);

	while (clock_event_ticks(cpu) == ticks && rdtsc() - t0 < most)
		cpu_pause();
	for (t0 = rdtsc(); rdtsc() - t0 < after; )
		cpu_pause();
	st_stop = st_turns = st_naps = 0;
	st_owner = -1;
	st_parked[0] = st_parked[1] = 0;
}

static void
st_ready(void *arg)
{
	(void) arg;
	thread_wakeup((event_t) &st_event[0]);
	thread_wakeup((event_t) &st_event[1]);
}

/* A and B ready, this long after a tick; they run as this thread sleeps. */
static void
st_begin(uint64_t after)
{
	st_past_a_tick(after);
	st_ready((void *) 0);
}

static int
st_end(void)
{
	st_stop = 1;
	return st_both(st_parked);
}

/* How far a turn's end was from the deadline of its slice, kept sorted. */
static void
st_note(int64_t off)
{
	int	i;

	if (st_offs == ST_RESULTS)
		return;
	for (i = st_offs++; i > 0 && st_off[i - 1] > off; i--)
		st_off[i] = st_off[i - 1];
	st_off[i] = off;
}

static int64_t
st_signed_us(int64_t tsc)
{
	return tsc < 0 ? -(int64_t) st_us((uint64_t) -tsc) :
	       (int64_t) st_us((uint64_t) tsc);
}

static void
st_verdict(const char *arm, unsigned slice, const char *what, unsigned want)
{
	unsigned	i, far = 0;
	int64_t		us;
	int		wrong;

	if ((unsigned) st_offs < want) {
		st_unasked++;
		printf("slice_test: [%s] NOT ASKED — %d turns of %u came to "
		       "their end (#1027)\n", arm, st_offs, want);
		return;
	}
	for (i = 0; i < (unsigned) st_offs; i++) {
		us = st_signed_us(st_off[i]);
		far += us > ST_OFF_US || us < -ST_OFF_US;
	}
	wrong = far * 4 > (unsigned) st_offs;
	st_wrong += wrong;
	printf("slice_test: [%s] a slice is %u us: %d turns%s ended %lld us "
	       "past it, from %lld to %lld, %u of them more than %u off%s "
	       "(#1027)\n", arm, slice, st_offs, what,
	       (long long) st_signed_us(st_off[st_offs / 2]),
	       (long long) st_signed_us(st_off[0]),
	       (long long) st_signed_us(st_off[st_offs - 1]), far, ST_OFF_US,
	       wrong ? " -- WRONG, not where its deadline is" : "");
}

static int
st_whole(void)
{
	uint64_t	slice = st_tsc(ST_SLICE_NS);
	int		i, t;

	st_offs = 0;
	for (i = 0; i < ST_PHASES; i++) {
		st_begin(st_tsc((i + 1) * ST_PHASE_US * 1000ULL));
		st_nap(ST_SLICE_NS * 5 / 2);
		if (!st_end())
			return 0;
		for (t = 0; t < 2 && t + 1 < st_turns; t++)
			st_note((int64_t) (st_turn[t].end - st_turn[t].begin -
					   slice));
	}
	st_verdict("whole", ST_SLICE_NS / 1000,
		   ", begun 1 to 8 ms past a tick,", ST_PHASES);
	return 1;
}

static int
st_idle(void)
{
	uint64_t	slice = st_tsc(ST_SLICE_NS);
	int		i, t;

	st_offs = 0;
	for (i = 0; i < ST_PHASES; i++) {
		st_past_a_tick(0);
		(void) callout_reset_on(&st_callout,
					(i + 1) * ST_PHASE_US * 1000ULL, 0,
					st_ready, (void *) 0, cpu_number(),
					C_DIRECT_EXEC);
		st_nap(ST_PHASES * ST_PHASE_US * 1000ULL + ST_SLICE_NS * 5 / 2);
		(void) callout_drain(&st_callout);
		if (!st_end())
			return 0;
		for (t = 0; t < 2 && t + 1 < st_turns; t++)
			st_note((int64_t) (st_turn[t].end - st_turn[t].begin -
					   slice));
	}
	st_verdict("idle", ST_SLICE_NS / 1000, ", begun on an idle processor,",
		   ST_PHASES);
	return 1;
}

static int
st_left(void)
{
	uint64_t	slice = st_tsc(ST_SLICE_NS), t0, ran;
	int		i;

	st_offs = 0;
	for (i = 0; i < ST_PHASES; i++) {
		st_begin(st_tsc((i + 1) * ST_PHASE_US * 1000ULL));
		st_nap(ST_SLICE_NS * 2 / 5);
		for (t0 = rdtsc(); rdtsc() - t0 < slice * 3 / 10; )
			cpu_pause();
		ran = st_turns;		/* one, if A's is not over */
		t0 = rdtsc() - t0;
		st_nap(ST_SLICE_NS * 3 / 2);
		if (!st_end())
			return 0;
		if (ran == 1 && st_turns > 1)
			st_note((int64_t) (st_turn[0].end - st_turn[0].begin -
					   t0 - slice));
	}
	st_verdict("left", ST_SLICE_NS / 1000,
		   ", each left for a while in the middle,", ST_PHASES / 2);
	return 1;
}

static int
st_past(void)
{
	unsigned	late = 0;
	uint64_t	us, sum = 0, worst = 0;
	int		i, naps, wrong;

	/* Asleep until B is done: a wake of this thread's cuts A's slice. */
	st_over = 1;
	st_begin(0);
	st_nap((ST_SLICE_NS * 5 / 2 + ST_NAPS * ST_NAP_MORE_NS) * ST_NAPS);
	for (i = 0; i < ST_WAIT_MS / 10 && st_naps < ST_NAPS; i++)
		st_nap(10000000ULL);
	naps = st_naps;
	if (naps < ST_NAPS) {
		st_unasked++;
		printf("slice_test: [over] NOT ASKED — B woke %d times of %d "
		       "(#1027)\n", naps, ST_NAPS);
	}
	i = st_end();
	st_over = 0;
	if (!i || naps < ST_NAPS)
		return i;
	for (i = 0; i < ST_NAPS; i++) {
		us = st_us(st_late[i]);
		late += us > ST_OFF_US;
		sum += us;
		if (us > worst)
			worst = us;
	}
	wrong = late * 2 >= ST_NAPS;
	st_wrong += wrong;
	printf("slice_test: [over] a thread woken past the end of its equal's "
	       "slice ran %u us later, %u at most, %u times of %d more than %u"
	       "%s (#1027)\n", (unsigned) (sum / ST_NAPS), (unsigned) worst,
	       late, ST_NAPS, ST_OFF_US, wrong ? " -- WRONG, at a tick" : "");
	return 1;
}

static int
st_near(void)
{
	unsigned	cpu = (unsigned) cpu_number();
	processor_t	me = cpu_to_processor(cpu);
	uint64_t	past = st_tsc(ST_NEAR_US * 1000ULL), next, came;
	int		i, asked = 0, two = 0, wrong;
	spl_t		s;

	for (i = 0; i < 4 * ST_TICKS && asked < ST_TICKS; i++) {
		s = splsched();
		came = clock_event_interrupts(cpu);
		next = clock_event_armed_tsc(cpu);
		if (next > rdtsc() + past)
			me->slice_end = next + past;
		else
			next = 0;
		splx(s);
		if (next == 0) {
			st_nap(1000000ULL);
			continue;
		}
		asked++;
		while (rdtsc() < next + 10 * past)
			cpu_pause();
		two += clock_event_interrupts(cpu) - came > 1;
	}
	if (asked < ST_TICKS) {
		st_unasked++;
		printf("slice_test: [tick] NOT ASKED — %d interrupts of the "
		       "clock's of %d were far enough ahead (#1027)\n", asked,
		       ST_TICKS);
		return 1;
	}
	wrong = two * 4 > ST_TICKS;
	st_wrong += wrong;
	printf("slice_test: [tick] a slice that was to end %u us past an "
	       "interrupt of the clock's took one of its own %d times of %d%s "
	       "(#1027)\n", ST_NEAR_US, two, ST_TICKS,
	       wrong ? " -- WRONG, so near an end is worth none" : "");
	return 1;
}

static int
st_kept(void)
{
	int	i, cpu, kept = 0, wrong;
	spl_t	s;

	for (i = 0; i < ST_KEPT; i++) {
		s = splsched();
		mp_disable_preemption();
		cpu = cpu_number();
		ast_on(cpu, AST_APC | AST_QUANTUM);
		mp_enable_preemption();
		ast_taken(FALSE, AST_APC | AST_PREEMPT, s);
		kept += (need_ast[cpu] & AST_QUANTUM) != 0;
		thread_block();		/* and it is taken here */
	}
	wrong = kept * 2 < ST_KEPT;
	st_wrong += wrong;
	printf("slice_test: [kept] a slice's end that came with return "
	       "handlers to run was there after them %d times of %d%s "
	       "(#1027)\n", kept, ST_KEPT,
	       wrong ? " -- WRONG, lost until the next tick" : "");
	return 1;
}

/* A's policy, and B's: round robin, where they stand, a short quantum. */
static int
st_round_robin(thread_t th)
{
	policy_rr_base_data_t	base;
	policy_rr_limit_data_t	limit;

	base.base_priority = limit.max_priority = LPRI;
	base.quantum = ST_SHORT_US / 1000;
	return thread_set_policy(th, th->processor_set, POLICY_RR,
				 (policy_base_t) &base, POLICY_RR_BASE_COUNT,
				 (policy_limit_t) &limit,
				 POLICY_RR_LIMIT_COUNT) == KERN_SUCCESS;
}

static int
st_once(void)
{
	unsigned	cpu = (unsigned) cpu_number();
	uint64_t	fired, set, slice = st_tsc(ST_SHORT_US * 1000ULL);
	int		turns, wrong, t;

	if (!st_round_robin(st_who[0]) || !st_round_robin(st_who[1])) {
		st_unasked++;
		printf("slice_test: [short], [once] NOT ASKED — A and B are "
		       "not round robin (#1027)\n");
		return 1;
	}
	st_begin(st_tsc(ST_PHASE_US * 1000ULL));
	fired = clock_event_interrupts(cpu);
	set = clock_event_programs(cpu);
	st_nap(ST_MANY * ST_SHORT_US * 1000ULL);
	fired = clock_event_interrupts(cpu) - fired;
	set = clock_event_programs(cpu) - set;
	turns = st_turns;
	if (!st_end())
		return 0;
	st_offs = 0;
	for (t = 0; t + 1 < turns; t++)
		st_note((int64_t) (st_turn[t].end - st_turn[t].begin - slice));
	st_verdict("short", ST_SHORT_US, " of round-robin threads",
		   ST_RESULTS / 2);
	if (turns < ST_MANY / 2) {
		st_unasked++;
		printf("slice_test: [once] NOT ASKED — %d turns in the time of "
		       "%d (#1027)\n", turns, ST_MANY);
		return 1;
	}
	wrong = set > fired + (unsigned) turns / 2;
	st_wrong += wrong;
	printf("slice_test: [once] over %d turns cpu %u's timer gave %llu "
	       "interrupts and was programmed %llu times%s (#1027)\n", turns,
	       cpu, (unsigned long long) fired, (unsigned long long) set,
	       wrong ? " -- WRONG, more than once for one" : "");
	return 1;
}

void
slice_test(void)
{
	int	i;

	if (tsc_hz() < 1000000) {
		printf("slice_test: NOT ASKED — no TSC rate to time a slice by "
		       "(#1027)\n");
		return;
	}
	if (!clock_event_by_deadline()) {
		printf("slice_test: NOT ASKED — the tick alone ends a slice "
		       "here (#1027)\n");
		return;
	}
	/* The last processor there is: the master where it is the only one. */
	st_on = master_processor;
	for (i = 0; i < NCPUS; i++) {
		processor_t	p = cpu_to_processor(i);

		if (p != PROCESSOR_NULL && p->state != PROCESSOR_OFF_LINE)
			st_on = p;
	}
	st_wrong = st_unasked = st_leave = st_over = 0;
	callout_init(&st_callout);
	printf("slice_test: starting on processor %d (#1027)\n",
	       st_on->slot_num);
	thread_bind(current_thread(), st_on);
	thread_block();
	if (kernel_thread(kernel_task, st_a, (char *) 0) == THREAD_NULL ||
	    kernel_thread(kernel_task, st_b, (char *) 0) == THREAD_NULL ||
	    !bound_thread_ran("slice_test", "A", st_on->slot_num,
			      &st_parked[0]) ||
	    !bound_thread_ran("slice_test", "B", st_on->slot_num,
			      &st_parked[1])) {
		st_leave = st_stop = 1;
		thread_wakeup((event_t) &st_event[0]);
		thread_wakeup((event_t) &st_event[1]);
		thread_bind(current_thread(), PROCESSOR_NULL);
		return;
	}
	i = st_whole() && st_idle() && st_left() && st_past() && st_near() &&
	    st_kept() && st_once();
	st_leave = st_stop = 1;
	thread_wakeup((event_t) &st_event[0]);
	thread_wakeup((event_t) &st_event[1]);
	if (!i || !st_both(st_gone)) {
		st_wrong++;
		printf("slice_test: A or B did not come to its end in ten "
		       "seconds -- WRONG (#1027)\n");
	}
	thread_bind(current_thread(), PROCESSOR_NULL);
	printf("slice_test: %s (#1027)\n", st_wrong ? "WRONG" :
	       st_unasked ? "NOT ASKED, an arm or more" : "PASS");
}
