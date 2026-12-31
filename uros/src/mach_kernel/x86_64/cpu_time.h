/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * <machine/cpu_time.h> for x86-64 (#788): the processor time a thread is
 * charged, by the TSC at every switch.
 *
 * ── The account is one word, and its sign says whether it runs ─────────
 *
 * thread->cpu_time, in counts of the TSC, is started by taking the TSC from it
 * and stopped by adding the TSC to it.  Stopped, it holds what was counted,
 * which is not negative.  Running, it holds that less the reading it was
 * started at, which is: the TSC counts from the machine's reset, and nothing
 * has run for longer.  So a switch is an addition to one word of each thread;
 * there is no stamp and no current timer beside it to keep; and a reader on
 * another processor finds the word before the change or after it, and never
 * half of one.
 *
 * What stops an account was read on the processor that started it, since a
 * thread leaves its processor through a switch.  So what is charged asks
 * nothing of the other processors' TSCs.  Reading an account that runs on
 * another processor does: it is off by as much as the two TSCs are apart.
 *
 * The time of an interrupt is the interrupted thread's.
 *
 * ── A processor's time, by what it did (#1026) ─────────────────────────
 *
 * The ticks counted it, one each, and a processor with nothing to run has none.
 * But its idle thread has an account like any other, so how long it has been
 * idle is known, and how long it has been busy is the rest of the time since it
 * started.  What it was busy with is asked of the ticks, as for a thread: each
 * that finds it so gives the state that it finds, CPU_STATE_*, what the
 * processor has been busy since one did last (cpu_load_sample()).
 *
 * ── And a thread's two halves are sampled ──────────────────────────────
 *
 * How much a thread ran is measured.  How much of it was in ring 3 and how
 * much in the kernel is asked of the ticks: each gives the half it finds the
 * thread in what the thread has run since the tick that found it last, and
 * what the thread ran is divided as the two are (thread_read_times()).
 *
 * What it has run, and not a tick's 10 ms: a thread is not found by a tick at
 * every 10 ms it runs.  A virtual processor that its host stops for half a
 * second has one tick for all of it, and a thread found at each of its wakes
 * may have run a hundredth of 10 ms since the last.  Where every tick counted
 * the same, a second in the kernel was told as a third ring 3's after the one
 * (time_test's [11] on OMEGA), and as half ring 3's after the other ([14]).
 *
 * Measuring that too takes a reading of the TSC at every way into the kernel
 * from ring 3 and at every way back.  It was built, and it is in this branch's
 * history (f7833c483) with what it cost, by ipc_bench on OMEGA under KVM: a
 * system call that does nothing went from 36 ns to 53, and an RPC in one call
 * from 660 ns to 725, where the reading at the switch alone makes it 688.
 *
 * What the ticks lose against it, the same programs run on the two kernels:
 * nothing where a thread keeps to one half, or stays in each for long.  Of a
 * loop of system calls a quarter of a microsecond long, the ticks give the
 * kernel 85 parts of a hundred, and the readings gave it 72.
 */

#ifndef _X86_64_CPU_TIME_H_
#define _X86_64_CPU_TIME_H_

#include <stdint.h>

#include <uros_development.h>
#include <kern/cpu_number.h>
#include <kern/thread.h>
#include <time/clock_event.h>		/* clock_event_tick_off */
#include <time/tsc.h>

/* thread->cpu_usage counts microseconds (thread_info(), kern/thread.c). */
#define	TIMER_RATE	1000000

#define	cpu_time_init(thread)						\
	((void) ((thread)->cpu_time = 0, (thread)->cpu_time_seen = 0,	\
		 (thread)->user_sampled = 0, (thread)->system_sampled = 0, \
		 (thread)->user_time_told = 0,				\
		 (thread)->system_time_told = 0))

#if	UROS_DEVELOPMENT
extern void	cpu_time_wrong(thread_t old, thread_t fresh, int64_t now)
			__attribute__((__cold__));
extern void	cpu_time_tick_wrong(thread_t thread, int64_t now)
			__attribute__((__cold__));
extern void	cpu_time_no_tick(thread_t old, thread_t fresh)
			__attribute__((__cold__));

/*
 * What each switch finds if every start had its stop: the thread that leaves
 * is being charged, and the one that comes is not.  An account left the other
 * way would be off by the whole TSC from here on.
 *
 * And that the one that comes will be found by ticks (#1026): a processor's
 * tick is stopped while it runs its idle thread and nothing else, and a thread
 * that found it stopped would run for as long as it liked.
 */
static __inline__ void
cpu_time_check(thread_t old, thread_t fresh, int64_t now)
{
	if (old->cpu_time >= 0 || fresh->cpu_time < 0)
		cpu_time_wrong(old, fresh, now);
	if (clock_event_tick_off((unsigned) cpu_number()))
		cpu_time_no_tick(old, fresh);
}

/* And each tick: the thread it finds is the one being charged. */
static __inline__ void
cpu_time_check_tick(thread_t thread, int64_t now)
{
	if (thread->cpu_time >= 0)
		cpu_time_tick_wrong(thread, now);
}
#else	/* UROS_DEVELOPMENT */
#define	cpu_time_check(old, fresh, now)	((void) 0)
#define	cpu_time_check_tick(thread, now)	((void) 0)
#endif	/* UROS_DEVELOPMENT */

extern void	cpu_load_start(uint64_t now);
extern void	cpu_load_sample(int cpu, int state);
extern unsigned	cpu_load_said_wrong(unsigned *cases);	/* time_baseline's */

/*
 * The first thread of a processor, which nobody switches to; and the
 * processor's own time is counted from here.
 */
static __inline__ void
cpu_time_start(thread_t thread)
{
	uint64_t	now = rdtsc();

	thread->cpu_time -= (int64_t) now;
	cpu_load_start(now);
}

/*
 * One reading for the two: no time is charged twice, and none is lost.  And for
 * their slices, whose clock it is too (#1027).
 */
static __inline__ unsigned long
cpu_time_switch(thread_t old, thread_t fresh)
{
	int64_t		now = (int64_t) rdtsc();

	cpu_time_check(old, fresh, now);
	old->cpu_time += now;
	fresh->cpu_time -= now;
	return (unsigned long) now;
}

/*
 * What the running thread has run since the tick that found it last, given to
 * the half this one finds it in: the two together are all it had run then.
 *
 * At the tick, on the thread's own processor, so nobody else writes the two;
 * and one of them a tick, so a reader on another processor finds them as they
 * were before it or as they are after it.
 */
static __inline__ void
cpu_time_sample(thread_t thread, boolean_t usermode)
{
	int64_t		now = (int64_t) rdtsc();
	uint64_t	since;

	cpu_time_check_tick(thread, now);
	since = (uint64_t) (thread->cpu_time + now)
		- (thread->user_sampled + thread->system_sampled);
	if (usermode)
		thread->user_sampled += since;
	else
		thread->system_sampled += since;
}

#endif	/* _X86_64_CPU_TIME_H_ */
