/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * idle_tick_test: what a processor whose tick is stopped still answers for
 * (#1026).
 *
 * That it is stopped at all is time_baseline's verdict, and that no thread
 * runs with it stopped is asked at every switch (cpu_time_check()).  Here,
 * what the tick did for somebody else, and what is left to end a wait:
 *
 * [grace] A grace period ends with nothing to run on any processor.  It moves
 *     on a step at a tick, so the processor that a callback was queued on
 *     ticks until it is over (urmach_rcu_needs_tick()).  This thread, on a
 *     processor not the master's, which wakes every second for itself, lets
 *     every tick stop, queues a callback and sleeps until it has run,
 *     IT_GRACE_MS at most.  NOT ASKED with one processor, where a callback
 *     waits for nobody and is run at once.
 *
 * [back] A thread that runs where the tick was stopped is found by ticks
 *     again, without which its turn has no end.  This thread sleeps IT_NAP_MS
 *     and then spins until IT_BACK_TICKS have come to its processor, IT_BACK_MS
 *     at most.  A processor that neither took a tick nor skipped one while it
 *     slept has a clock that stopped.  NOT ASKED where it took them all.
 *
 * [far] The timer of a processor with its tick stopped is armed for its
 *     queue's next event: not for a look at the queue, which finds nothing
 *     due and is a wakeup for nothing, and no more than a tick past what was
 *     asked, since no tick runs the callout before its precision ends
 *     (CALLOUT_PRECMAX).  This thread, on the master, puts a callout IT_FAR_MS
 *     ahead -- three turns of the queue's wheel -- on the queue of a processor
 *     that sleeps with nothing on its own, looks IT_NAP_MS later at what its
 *     timer is armed for, and takes the callout back.  The processors look at
 *     their queues again first: a callout taken back leaves the timer armed
 *     for it.  Whatever else came on that queue meanwhile is armed for first,
 *     so it is asked IT_FAR_TRIES times.  NOT ASKED with no such processor.
 *
 * [note] What a handler left for an idle processor to say
 *     (machine_idle_note()) is read while every one that is idle sleeps.  This
 *     thread leaves one on the master, which it keeps busy, once every other
 *     processor waits: the master's tick is what wakes one of them for it,
 *     within IT_NOTE_MS.  One that is still on its way to wait, or that wakes
 *     for itself, reads it as it passes, whatever the tick does; so what counts
 *     is that one was woken for it (machine_idle_pokes()), and it is asked
 *     IT_NOTE_TRIES times.  NOT ASKED with no other processor idle, or where
 *     one that passed had read it every time.
 *
 *     It is left IT_NOTE_AFTER_US past a tick, so that the next is near: on
 *     omen's metal the firmware's SMIs end every wait in MWAIT, sixty times a
 *     second (#1188), and in one boot of two there one that passed had read it
 *     each of the five times.
 *
 * [quantum] The turn that the next thread is given goes by the threads that
 *     wait for a processor now, and not by a load that has ended: a tick tells
 *     the processor set, and so does a processor that stops its own without one
 *     (pset_quantum_update()).  Two threads more than there are processors spin
 *     for IT_LOAD_MS and go to sleep at one count of the TSC, and this thread
 *     looks at what the set says IT_AFTER_MS later, where no tick has come to
 *     any processor since the last of them ended.  It is asked IT_LOAD_TRIES
 *     times.  NOT ASKED where one came each time.
 *
 * None is asked where every processor keeps its tick
 * (clock_event_tick_kept()).
 *
 * Every development boot, after callout_test, from machine_processors_ready().
 */
#include <stdint.h>

#include <kern/callout.h>
#include <kern/cpu_number.h>
#include <kern/misc_protos.h>		/* printf */
#include <kern/processor.h>
#include <kern/rcu.h>			/* urmach_call_rcu */
#include <kern/sched.h>			/* BASEPRI_SYSTEM */
#include <kern/sched_prim.h>
#include <kern/task.h>			/* kernel_task */
#include <kern/thread.h>
#include <kern/thread_swap.h>		/* thread_swappable */
#include <kern/time_out.h>
#include <mach/machine.h>		/* machine_slot[] */
#include <cpu/regs.h>			/* cpu_pause */
#include <power_save.h>			/* machine_idle_note, _noted, _state */
#include <time/clock_event.h>
#include <time/idle_tick_test.h>
#include <time/tsc.h>

#define	IT_NAP_MS	45		/* the ticks stop within the first */
#define	IT_GRACE_MS	500		/* two grace periods are four ticks */
#define	IT_BACK_TICKS	3
#define	IT_BACK_MS	500
#define	IT_FAR_MS	3000		/* the wheel turns in 1074 */
#define	IT_FAR_TRIES	5
#define	IT_FAR_OFF_US	2000		/* the two clocks' rates, over it */
#define	IT_NOTE_MS	500
#define	IT_NOTE_TRIES	5
#define	IT_NOTE_AFTER_US 8000		/* of a tick's 10000 */
#define	IT_LOAD_MS	50		/* ticks enough to see it */
#define	IT_LOAD_MORE	2		/* threads that wait */
#define	IT_AFTER_MS	3		/* and a precision more */
#define	IT_LOAD_TRIES	5

static struct urmach_rcu_head	it_head;
static volatile int		it_ran;		/* [grace]'s callback */
static int			it_grace_event;
static int			it_nap_event;	/* nobody signals it */
static struct callout		it_far;
static volatile int		it_far_ran;

/* [quantum]'s threads: what each saw as its spinning ended. */
struct it_loader {
	uint64_t	ticks;			/* of every processor */
	int		quantum;		/* the set's */
	volatile unsigned round;		/* the last that it spun in */
};
static struct it_loader		it_loader[NCPUS + IT_LOAD_MORE];
static unsigned			it_loaders_up;	/* they take their places */
static int			it_load_event;
static volatile unsigned	it_load_round;
static volatile int		it_load_over;
static volatile unsigned	it_load_gone;
static uint64_t			it_load_until;

static void
it_nap(void)
{
	assert_wait((event_t) &it_nap_event, FALSE);
	thread_set_timeout_ns(IT_NAP_MS * 1000000ULL);
	thread_block();
}

static void
it_go(int cpu)
{
	thread_bind(current_thread(), cpu_to_processor(cpu));
	thread_block();			/* runs next where it is bound */
}

static int
it_up(int cpu)
{
	return machine_slot[cpu].is_cpu && machine_slot[cpu].running;
}

/*
 * Another processor, or -1: one that waits, its tick stopped, with nothing on
 * its queue -- of which the queue is asked, and not the timer.
 */
static int
it_sleeper(void)
{
	int	c;

	clock_event_rate_moved();	/* each looks at its queue again */
	for (c = 0; c < NCPUS; c++)
		if (it_up(c) && c != cpu_number() &&
		    clock_event_tick_off((unsigned) c) &&
		    callout_queue_empty(c))
			return c;
	return -1;
}

/* How many times a processor has begun to wait. */
static uint64_t
it_waits(int cpu)
{
	struct machine_idle_counts	n;

	machine_idle_wake_counts_cpu(cpu, &n);
	return n.halts + n.mwaits;
}

/*
 * Every other processor sent round its idle loop and waiting again, all of them
 * in one look, within IT_NOTE_MS.  Each has begun a wait since: one that has
 * answered the call, and has not left the wait that it found it in, still says
 * that it waits.  0 with no other processor, too.
 */
static int
it_others_wait(uint64_t rate)
{
	static uint64_t	before[NCPUS];
	uint64_t	t0;
	uint32_t	s;
	int		c, others = 0, waiting;

	for (c = 0; c < NCPUS; c++)
		if (it_up(c) && c != cpu_number()) {
			before[c] = it_waits(c);
			others++;
		}
	if (others == 0)
		return 0;
	clock_event_rate_moved();
	t0 = rdtsc();
	do {
		cpu_pause();
		waiting = 0;
		for (c = 0; c < NCPUS; c++) {
			if (!it_up(c) || c == cpu_number())
				continue;
			s = machine_idle_state(c);
			waiting += it_waits(c) != before[c] &&
				   (s == MACHINE_IDLE_HALTED ||
				    s == MACHINE_IDLE_MWAIT);
		}
	} while (waiting != others &&
		 rdtsc() - t0 < IT_NOTE_MS * (rate / 1000));
	return waiting == others;
}

static void
it_callback(struct urmach_rcu_head *h)
{
	(void) h;
	it_ran = 1;
	thread_wakeup((event_t) &it_grace_event);
}

/* True when it was asked; *ok whether it passed.  So the others. */
static int
it_grace(int cpu, uint64_t rate, int *ok)
{
	uint64_t	t0, us;
	unsigned	others = 0, stopped = 0;
	int		c, ran;

	if (cpu == master_cpu) {
		printf("idle_tick_test: [grace] NOT ASKED — one processor: a "
		       "callback waits for no other, and is run at once "
		       "(#1026)\n");
		return 0;
	}
	it_nap();
	for (c = 0; c < NCPUS; c++)
		if (c != cpu && it_up(c)) {
			others++;
			stopped += clock_event_tick_off((unsigned) c);
		}
	it_ran = 0;
	t0 = rdtsc();
	urmach_call_rcu(&it_head, it_callback);
	assert_wait((event_t) &it_grace_event, FALSE);
	thread_set_timeout_ns(IT_GRACE_MS * 1000000ULL);
	if (it_ran)
		clear_wait(current_thread(), THREAD_AWAKENED, FALSE);
	thread_block();
	thread_timer_cancel(current_thread());
	ran = it_ran;
	us = (rdtsc() - t0) / (rate / 1000000);
	*ok = ran;
	printf("idle_tick_test: [grace] a callback queued on cpu %d, with "
	       "nothing to run on any, %u of the %u others with their tick "
	       "stopped: %s %llu us on%s (#1026)\n", cpu, stopped, others,
	       ran ? "it ran" : "it had not run", (unsigned long long) us,
	       ran ? "" : " -- WRONG, its grace period does not end");
	while (!it_ran)			/* the head is this test's own */
		it_nap();
	return 1;
}

static int
it_back(int cpu, uint64_t rate, int *ok)
{
	uint64_t	skipped, t0, us;
	unsigned long	c0, ticks;

	skipped = clock_event_ticks_skipped((unsigned) cpu);
	c0 = clock_event_ticks((unsigned) cpu);
	it_nap();
	skipped = clock_event_ticks_skipped((unsigned) cpu) - skipped;
	ticks = clock_event_ticks((unsigned) cpu) - c0;
	if (skipped == 0 && ticks != 0) {
		printf("idle_tick_test: [back] NOT ASKED — cpu %d, with "
		       "nothing to run for %u ms, skipped no tick (#1026)\n",
		       cpu, IT_NAP_MS);
		return 0;
	}
	if (skipped == 0) {
		printf("idle_tick_test: [back] cpu %d took no tick and skipped "
		       "none while this thread slept %u ms -- WRONG, its clock "
		       "has stopped (#1026)\n", cpu, IT_NAP_MS);
		return 1;
	}
	c0 = clock_event_ticks((unsigned) cpu);
	t0 = rdtsc();
	while (clock_event_ticks((unsigned) cpu) - c0 < IT_BACK_TICKS &&
	       rdtsc() - t0 < IT_BACK_MS * (rate / 1000))
		cpu_pause();
	us = (rdtsc() - t0) / (rate / 1000000);
	ticks = clock_event_ticks((unsigned) cpu) - c0;
	*ok = ticks >= IT_BACK_TICKS;
	printf("idle_tick_test: [back] cpu %d skipped %llu ticks while this "
	       "thread slept %u ms, and gave it %lu in the %llu us it then "
	       "ran%s (#1026)\n", cpu, (unsigned long long) skipped, IT_NAP_MS,
	       ticks, (unsigned long long) us,
	       *ok ? "" : " -- WRONG, a turn on it has no end");
	return 1;
}

static void
it_far_fire(void *arg)
{
	(void) arg;
	it_far_ran = 1;
}

static int
it_far_ahead(uint64_t rate, int *ok)
{
	int64_t		us = 0;
	unsigned	try;
	int		c, cpu = -1, good = 0;

	for (try = 0; try < IT_FAR_TRIES && !good; try++) {
		uint64_t	asked, armed;

		it_nap();
		c = it_sleeper();
		if (c < 0)
			continue;
		cpu = c;
		callout_init(&it_far);
		it_far_ran = 0;
		asked = rdtsc() + IT_FAR_MS * (rate / 1000);
		callout_reset_on(&it_far, IT_FAR_MS * 1000000ULL, 0,
				 it_far_fire, (void *) 0, cpu, C_DIRECT_EXEC);
		it_nap();
		armed = clock_event_armed_tsc((unsigned) cpu);
		(void) callout_drain(&it_far);
		us = ((int64_t) (armed - asked)) /
		     (int64_t) (rate / 1000000);
		good = armed != 0 && !it_far_ran && us >= -IT_FAR_OFF_US &&
		       us <= (int64_t) (CALLOUT_PRECMAX / 1000) +
			     IT_FAR_OFF_US;
	}
	if (cpu < 0) {
		printf("idle_tick_test: [far] NOT ASKED — no processor slept "
		       "with nothing on its queue in %u looks (#1026)\n",
		       IT_FAR_TRIES);
		return 0;
	}
	*ok = good;
	printf("idle_tick_test: [far] a callout %u ms ahead on the queue of "
	       "cpu %d, asleep with nothing else on it: its timer armed %lld "
	       "us %s that%s (#1026)\n", IT_FAR_MS, cpu,
	       (long long) (us < 0 ? -us : us), us < 0 ? "before" : "past",
	       good ? "" : us < 0 ? " -- WRONG, it wakes for nothing"
	       : " -- WRONG, more than a tick late");
	return 1;
}

/* This processor's tick has come, and the next is as near as it says. */
static void
it_late_in_a_tick(uint64_t rate)
{
	unsigned	cpu = cpu_number();
	unsigned long	c0 = clock_event_ticks(cpu);
	uint64_t	t0 = rdtsc();

	while (clock_event_ticks(cpu) == c0 &&
	       rdtsc() - t0 < IT_NOTE_MS * (rate / 1000))
		cpu_pause();
	t0 = rdtsc();
	while (rdtsc() - t0 < IT_NOTE_AFTER_US * (rate / 1000000))
		cpu_pause();
}

static int
it_note(uint64_t rate, int *ok)
{
	uint64_t	t0, us = 0;
	uint32_t	pokes;
	unsigned	try, asked = 0;
	int		read = 1;

	for (try = 0; try < IT_NOTE_TRIES && read && !*ok; try++) {
		it_nap();
		it_late_in_a_tick(rate);
		if (!it_others_wait(rate))
			continue;
		asked++;
		pokes = machine_idle_pokes();
		machine_idle_note();
		t0 = rdtsc();
		while (machine_idle_noted() &&
		       rdtsc() - t0 < IT_NOTE_MS * (rate / 1000))
			cpu_pause();
		us = (rdtsc() - t0) / (rate / 1000000);
		read = !machine_idle_noted();
		*ok = read && machine_idle_pokes() != pokes;
	}
	if (asked == 0) {
		printf("idle_tick_test: [note] NOT ASKED — no other processor, "
		       "or not all of them waiting at once (#1026)\n");
		return 0;
	}
	if (read && !*ok) {
		printf("idle_tick_test: [note] NOT ASKED — what cpu %d left "
		       "was read %u time(s) of %u by a processor that woke "
		       "for itself, before a tick woke one for it (#1026)\n",
		       cpu_number(), asked, asked);
		return 0;
	}
	printf("idle_tick_test: [note] what cpu %d left for an idle processor "
	       "to say, the others asleep: %s %llu us on, asked %u time(s)%s "
	       "(#1026)\n", cpu_number(), read ? "read" : "not read",
	       (unsigned long long) us, asked,
	       *ok ? "" : " -- WRONG, no tick wakes one for it");
	return 1;
}

/* The ticks that every processor has taken. */
static uint64_t
it_all_ticks(void)
{
	uint64_t	n = 0;
	int		c;

	for (c = 0; c < NCPUS; c++)
		n += clock_event_ticks((unsigned) c);
	return n;
}

static void
it_loader_main(void)
{
	struct it_loader	*me;
	unsigned		done = 0;

	me = &it_loader[__sync_fetch_and_add(&it_loaders_up, 1)];
	for (;;) {
		assert_wait((event_t) &it_load_event, FALSE);
		if (it_load_round != done || it_load_over)
			clear_wait(current_thread(), THREAD_AWAKENED, FALSE);
		thread_block();
		if (it_load_over)
			break;
		if (it_load_round == done)
			continue;
		done = it_load_round;
		while (rdtsc() < it_load_until)
			cpu_pause();
		me->quantum = default_pset.set_quantum;
		me->ticks = it_all_ticks();
		me->round = done;
	}
	(void) __sync_fetch_and_add(&it_load_gone, 1);
	thread_terminate_self();
}

/* The load of one round, and what the set says after it: 0 if a tick came. */
static int
it_load(unsigned loaders, uint64_t rate, int *loaded, int *after,
	uint64_t *us)
{
	uint64_t	ticks = 0;
	unsigned	i;

	it_nap();			/* every processor's tick has stopped */
	it_load_until = rdtsc() + IT_LOAD_MS * (rate / 1000);
	it_load_round++;
	thread_wakeup((event_t) &it_load_event);
	assert_wait((event_t) &it_nap_event, FALSE);
	thread_set_timeout_ns((IT_LOAD_MS + IT_AFTER_MS) * 1000000ULL);
	thread_block();
	*after = default_pset.set_quantum;
	*us = (rdtsc() - it_load_until) / (rate / 1000000);
	*loaded = default_pset.machine_quantum[0];
	for (i = 0; i < loaders; i++) {
		if (it_loader[i].round != it_load_round)
			return 0;
		if (it_loader[i].quantum < *loaded)
			*loaded = it_loader[i].quantum;
		if (it_loader[i].ticks > ticks)
			ticks = it_loader[i].ticks;
	}
	return *loaded != default_pset.machine_quantum[0] &&
	       it_all_ticks() == ticks;
}

static int
it_quantum(uint64_t rate, int *ok)
{
	unsigned	cpus = 0, loaders = 0, try;
	uint64_t	us = 0;
	thread_t	th;
	int		c, loaded = 0, after = 0, seen = 0;

	for (c = 0; c < NCPUS; c++)
		cpus += it_up(c);
	while (loaders < cpus + IT_LOAD_MORE &&
	       thread_create_at(kernel_task, &th, it_loader_main) ==
	       KERN_SUCCESS) {
		thread_swappable(th, FALSE);
		kernel_thread_start(th, BASEPRI_SYSTEM, PROCESSOR_NULL);
		loaders++;
	}
	for (try = 0; try < IT_LOAD_TRIES && !seen; try++)
		seen = it_load(loaders, rate, &loaded, &after, &us);
	it_load_over = 1;
	thread_wakeup((event_t) &it_load_event);
	while (it_load_gone != loaders)
		it_nap();
	if (!seen) {
		printf("idle_tick_test: [quantum] NOT ASKED — a tick came as "
		       "%u threads ended, or none saw them, %u times "
		       "(#1026)\n", loaders, try);
		return 0;
	}
	*ok = after == default_pset.machine_quantum[0];
	printf("idle_tick_test: [quantum] %u threads spinning for %u ms on %u "
	       "processor(s) had turns of %d ticks, and %llu us after the last "
	       "of them, no tick having come, a turn is of %d%s (#1026)\n",
	       loaders, IT_LOAD_MS, cpus, loaded, (unsigned long long) us,
	       after, *ok ? "" : " -- WRONG, by a load that has ended");
	return 1;
}

void
idle_tick_test(void)
{
	uint64_t	rate = tsc_hz();
	const char	*why = clock_event_tick_kept();
	int		asked = 0, passed = 0, ok, c, cpu = master_cpu;

	if (why != 0) {
		printf("idle_tick_test: NOT ASKED — every processor keeps its "
		       "tick: %s (#1026)\n", why);
		return;
	}
	printf("idle_tick_test: starting: what a processor with its tick "
	       "stopped still answers for (#1026)\n");
	it_go(master_cpu);
	ok = 0;
	if (it_note(rate, &ok)) {
		asked++;
		passed += ok;
	}
	ok = 0;
	if (it_far_ahead(rate, &ok)) {
		asked++;
		passed += ok;
	}
	for (c = 0; c < NCPUS; c++)
		if (c != master_cpu && it_up(c))
			cpu = c;
	it_go(cpu);
	ok = 0;
	if (it_grace(cpu, rate, &ok)) {
		asked++;
		passed += ok;
	}
	ok = 0;
	if (it_back(cpu, rate, &ok)) {
		asked++;
		passed += ok;
	}
	ok = 0;
	if (it_quantum(rate, &ok)) {
		asked++;
		passed += ok;
	}
	thread_bind(current_thread(), PROCESSOR_NULL);
	printf("idle_tick_test: %d of %d arms passed%s\n", passed, asked,
	       passed == asked ? "" : " -- WRONG");
}
