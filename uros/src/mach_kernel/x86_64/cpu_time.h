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
 * ── And its two halves are sampled ─────────────────────────────────────
 *
 * How much a thread ran is measured.  How much of it was in ring 3 and how
 * much in the kernel is asked of the ticks: each counts itself to the half it
 * found the thread in, and what the thread ran is divided as they are
 * (thread_read_times()).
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
#include <kern/thread.h>
#include <time/tsc.h>

/* thread->cpu_usage counts microseconds (thread_info(), kern/thread.c). */
#define	TIMER_RATE	1000000

#define	cpu_time_init(thread)						\
	((void) ((thread)->cpu_time = 0, (thread)->cpu_time_seen = 0,	\
		 (thread)->user_ticks = 0, (thread)->system_ticks = 0,	\
		 (thread)->user_time_told = 0,				\
		 (thread)->system_time_told = 0))

#if	UROS_DEVELOPMENT
extern void	cpu_time_wrong(thread_t old, thread_t fresh, int64_t now)
			__attribute__((__cold__));

/*
 * What each switch finds if every start had its stop: the thread that leaves
 * is being charged, and the one that comes is not.  An account left the other
 * way would be off by the whole TSC from here on.
 */
static __inline__ void
cpu_time_check(thread_t old, thread_t fresh, int64_t now)
{
	if (old->cpu_time >= 0 || fresh->cpu_time < 0)
		cpu_time_wrong(old, fresh, now);
}
#else	/* UROS_DEVELOPMENT */
#define	cpu_time_check(old, fresh, now)	((void) 0)
#endif	/* UROS_DEVELOPMENT */

/* The first thread of a processor, which nobody switches to. */
static __inline__ void
cpu_time_start(thread_t thread)
{
	thread->cpu_time -= (int64_t) rdtsc();
}

/* One reading for the two: no time is charged twice, and none is lost. */
static __inline__ void
cpu_time_switch(thread_t old, thread_t fresh)
{
	int64_t		now = (int64_t) rdtsc();

	cpu_time_check(old, fresh, now);
	old->cpu_time += now;
	fresh->cpu_time -= now;
}

/*
 * The half a tick found the running thread in.  At the tick, on the thread's
 * own processor, so nobody else writes the two counts.  They are halved
 * together when either comes to 2^31, eight months of ticks: how they divide
 * does not change, and the product of one with anything under their sum fits a
 * word (cpu_time_in_user()).
 */
static __inline__ void
cpu_time_sample(thread_t thread, boolean_t usermode)
{
	if (usermode)
		thread->user_ticks++;
	else
		thread->system_ticks++;
	if ((thread->user_ticks | thread->system_ticks) >> 31) {
		thread->user_ticks >>= 1;
		thread->system_ticks >>= 1;
	}
}

#endif	/* _X86_64_CPU_TIME_H_ */
