/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What a thread has been charged, read (#788).  The account is
 * <machine/cpu_time.h>'s: counts of the TSC, one word, negative while it runs;
 * and what the ticks say of how it divides.
 */

#include <stdint.h>

#include <mach/time_value.h>
#include <kern/cpu_time.h>
#include <kern/misc_protos.h>		/* panic */
#include <kern/task.h>			/* kernel_task */
#include <kern/thread.h>
#include <kern/thread_act.h>
#include <time/tsc.h>

/*
 * What a thread has run, in counts of the TSC: its word, and the clock besides
 * while it runs.
 *
 * Nothing holds the thread still, and it may be running on another processor.
 * So the clock is read first and the word after it: an account that stops in
 * between is read as it was left, and one that starts in between, short by the
 * time since.  Off, then, by no more than this takes, or than that processor
 * takes from reading its clock to writing the word -- tens of nanoseconds, or
 * as long as a hypervisor keeps either of the two from its next step -- and by
 * the difference of the two processors' TSCs.  A thread that asks about itself
 * is alone with its account, and what it reads is exact.
 */
static uint64_t
cpu_time_read(thread_t thread)
{
	int64_t		now = (int64_t) rdtsc_ordered();
	int64_t		total;

	__asm__ volatile("lfence" ::: "memory");
	total = *(volatile int64_t *) &thread->cpu_time;
	if (total < 0)
		total += now;
	return total < 0 ? 0 : (uint64_t) total;
}

/*
 * Counts of the TSC as microseconds, split so that nothing overflows; none
 * before the TSC has a rate, which is before any thread runs.
 */
static uint64_t
cpu_time_usec(uint64_t counts, uint64_t hz)
{
	if (hz == 0)
		return 0;
	return counts / hz * 1000000 + counts % hz * 1000000 / hz;
}

/*
 * How much of `total' was in ring 3, as the ticks divided what the thread had
 * run at the last of them (cpu_time_sample()); what it has run since is taken
 * to divide the same.  A thread no tick has found yet has run little, and
 * nothing says where: it is given as ring 3's, and as the kernel's for a
 * thread that is the kernel's own.  32 bits of the two say how they divide, a
 * millisecond off in a month of running, and nothing overflows.
 */
static uint64_t
cpu_time_in_user(thread_t thread, uint64_t total)
{
	thread_act_t	act = thread->top_act;	/* none at the reaper (#749) */
	uint64_t	user = *(volatile uint64_t *) &thread->user_sampled;
	uint64_t	sampled = user
			+ *(volatile uint64_t *) &thread->system_sampled;
	unsigned	drop;

	if (sampled == 0)
		return act != THR_ACT_NULL && act->task == kernel_task
		       ? 0 : total;
	if (sampled >> 32) {
		drop = 32 - __builtin_clzll(sampled);
		user >>= drop;
		sampled >>= drop;
	}
	return total / sampled * user + total % sampled * user / sampled;
}

static void
cpu_time_value(uint64_t usec, time_value_t *tv)
{
	tv->seconds = (integer_t) (usec / 1000000);
	tv->microseconds = (integer_t) (usec % 1000000);
}

/*
 * What the thread has been charged, to the moment of asking whether it runs or
 * not.  The two halves are the whole of it, and neither is ever less than this
 * said before: a program that takes one reading from another is not to find
 * the later one the smaller.  Every tick changes how the whole is divided, back
 * as well as forward, and cpu_time_read()'s nanoseconds and the one change of
 * the TSC's rate, at its refinement, could change the whole.
 *
 * The thread is locked, which is what keeps what was said.
 */
void
thread_read_times(
	thread_t	thread,
	time_value_t	*user_time_p,
	time_value_t	*system_time_p)
{
	uint64_t	user, total;

	total = cpu_time_usec(cpu_time_read(thread), tsc_span_hz());
	if (total < thread->user_time_told + thread->system_time_told)
		total = thread->user_time_told + thread->system_time_told;
	user = cpu_time_in_user(thread, total);
	if (user > total - thread->system_time_told)
		user = total - thread->system_time_told;
	if (user < thread->user_time_told)
		user = thread->user_time_told;
	thread->user_time_told = user;
	thread->system_time_told = total - user;
	cpu_time_value(user, user_time_p);
	cpu_time_value(total - user, system_time_p);
}

/*
 * What the thread has been charged since this was last asked of it, in
 * microseconds.  The difference of two totals and not the total of a
 * difference: a thread that runs for less than a microsecond at a time is
 * charged for all of them.  Nothing where the total is not past the last one:
 * the refinement gives the TSC a slightly higher rate, once.
 */
unsigned
cpu_time_delta(
	thread_t	thread)
{
	uint64_t	usec, seen = thread->cpu_time_seen;

	usec = cpu_time_usec(cpu_time_read(thread), tsc_span_hz());
	if (usec <= seen)
		return 0;
	thread->cpu_time_seen = usec;
	return (unsigned) (usec - seen);
}

#if	UROS_DEVELOPMENT
void
cpu_time_wrong(
	thread_t	old,
	thread_t	fresh,
	int64_t		now)
{
	panic("a processor switches from thread %p to thread %p, and %s: the "
	      "accounts are %lld and %lld counts of the TSC, and the TSC is at "
	      "%lld (#788)", old, fresh, old->cpu_time >= 0
	      ? "the thread that leaves was not being charged"
	      : "the thread that comes is being charged already",
	      (long long) old->cpu_time, (long long) fresh->cpu_time,
	      (long long) now);
}

void
cpu_time_tick_wrong(
	thread_t	thread,
	int64_t		now)
{
	panic("a tick finds thread %p running, and it is not being charged: its "
	      "account is %lld counts of the TSC, and the TSC is at %lld (#788)",
	      thread, (long long) thread->cpu_time, (long long) now);
}
#endif	/* UROS_DEVELOPMENT */
