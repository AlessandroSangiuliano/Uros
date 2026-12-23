/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What a thread has been charged, read (#788).  The accounts are
 * <machine/cpu_time.h>'s: counts of the TSC, one word each, negative while
 * they run.
 */

#include <stdint.h>

#include <mach/time_value.h>
#include <kern/cpu_time.h>
#include <kern/misc_protos.h>		/* panic */
#include <kern/thread.h>
#include <kern/thread_act.h>
#include <time/tsc.h>

/*
 * A thread's two accounts, in counts of the TSC: each its word, and the clock
 * besides while it runs.
 *
 * Nothing holds the thread still, and it may be running on another processor.
 * So the clock is read first and the words after it: an account that stops in
 * between is read as it was left, and one that starts in between, short by the
 * time since.  Off, then, by no more than this takes, or than that processor
 * takes from reading its clock to writing the word -- tens of nanoseconds, or
 * as long as a hypervisor keeps either of the two from its next step -- and by
 * the difference of the two processors' TSCs.  A thread that asks about itself
 * is alone with its accounts, and what it reads is exact.
 */
static void
cpu_time_read(thread_t thread, uint64_t *user_p, uint64_t *total_p)
{
	thread_act_t		act = thread->top_act;
	volatile int64_t	*totalp = &thread->cpu_time;
	int64_t			now = (int64_t) rdtsc_ordered();
	int64_t			total, user = 0;

	__asm__ volatile("lfence" ::: "memory");
	total = *totalp;
	if (act != THR_ACT_NULL)	/* the reaper's, it has none (#749) */
		user = *(volatile int64_t *) &act->mact.pcb->user_time;

	if (total < 0)
		total += now;
	if (user < 0)
		user += now;
	*total_p = total < 0 ? 0 : (uint64_t) total;
	*user_p = user < 0 ? 0 : (uint64_t) user;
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
 * the later one the smaller, which cpu_time_read()'s nanoseconds, and the one
 * change of the TSC's rate at its refinement, could otherwise make it.
 *
 * The thread is locked, which is what keeps what was said.
 */
void
thread_read_times(
	thread_t	thread,
	time_value_t	*user_time_p,
	time_value_t	*system_time_p)
{
	uint64_t	user, total, hz = tsc_span_hz();

	cpu_time_read(thread, &user, &total);
	user = cpu_time_usec(user, hz);
	total = cpu_time_usec(total, hz);
	if (total < thread->user_time_told + thread->system_time_told)
		total = thread->user_time_told + thread->system_time_told;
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
	uint64_t	user, total, usec, seen = thread->cpu_time_seen;

	cpu_time_read(thread, &user, &total);
	usec = cpu_time_usec(total, tsc_span_hz());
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
	int64_t		user = old->top_act->mact.pcb->user_time;
	const char	*why;

	if (old->cpu_time >= 0)
		why = "the thread that leaves was not being charged";
	else if (fresh->cpu_time < 0)
		why = "the thread that comes is being charged already";
	else if (user < 0)
		why = "a way into the kernel did not stop the account of ring 3";
	else
		why = "a way back to ring 3 did not start the account of it";
	panic("a processor switches from thread %p to thread %p, and %s: the "
	      "accounts are %lld and %lld counts of the TSC, %lld in ring 3, "
	      "and the TSC is at %lld (#788)", old, fresh, why,
	      (long long) old->cpu_time, (long long) fresh->cpu_time,
	      (long long) user, (long long) now);
}
#endif	/* UROS_DEVELOPMENT */
