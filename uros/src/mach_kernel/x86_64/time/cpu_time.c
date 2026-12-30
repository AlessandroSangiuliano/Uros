/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What a thread has been charged, read (#788).  The account is
 * <machine/cpu_time.h>'s: counts of the TSC, one word, negative while it runs;
 * and what the ticks say of how it divides.  And what a processor has done
 * with its time, from its idle thread's account (#1026).
 */

#include <stdint.h>

#include <cpus.h>
#include <mach/machine.h>		/* CPU_STATE_* */
#include <mach/time_value.h>
#include <kern/cpu_number.h>
#include <kern/cpu_time.h>
#include <kern/misc_protos.h>		/* panic */
#include <kern/processor.h>		/* idle_thread */
#include <kern/task.h>			/* kernel_task */
#include <kern/thread.h>
#include <kern/thread_act.h>
#include <kern/time_out.h>		/* hz */
#include <sync/atomic.h>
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
	uint64_t	user = *(volatile uint64_t *) &thread->user_sampled;
	uint64_t	sampled = user
			+ *(volatile uint64_t *) &thread->system_sampled;
	unsigned	drop;

	if (sampled == 0)
		return thread->task == kernel_task ? 0 : total;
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

/*
 * ── A processor's time, by what it did (#1026) ───────────────────────────
 *
 * In counts of the TSC: when it started; how much of what it has been busy has
 * been given to a state, and what each has been given.  CPU_STATE_IDLE's is
 * what threads that count as idle ran, depressed or at the lowest priority
 * (hertz_tick()): the idle thread's own time is in its account.  And in ticks,
 * the most that was said of each.
 */
struct cpu_load {
	uint64_t		start;
	volatile uint64_t	found;
	volatile uint64_t	given[CPU_STATE_MAX];
	volatile uint32_t	said[CPU_STATE_MAX];
} __attribute__((aligned(64)));

static struct cpu_load	cpu_load[NCPUS];

/*
 * What no tick has found.  A processor whose bursts all end before the next
 * tick is busy and never found so, and what it did would be nobody's; past
 * this many ticks of it, it is given to the kernel by whoever reads.  A burst
 * that a tick may find is found within one tick's worth of them on the whole,
 * and goes eight without once in three thousand.
 */
#define	CPU_LOAD_UNFOUND	8

void
cpu_load_start(uint64_t now)
{
	cpu_load[cpu_number()].start = now;
}

/*
 * What a processor has been busy until now, and what it has been idle.  The
 * idle thread's account is read as cpu_time_read() reads one, and may be off by
 * as little; what is given is the difference of two totals, so an error in one
 * is taken back by the next.  Nothing of one that has not started, and all of
 * it busy until it has an idle thread: the boot processor ticks before
 * start_kernel_threads() makes them.
 */
static uint64_t
cpu_load_busy(
	int		cpu,
	uint64_t	*idle)
{
	uint64_t	start = cpu_load[cpu].start, all;
	thread_t	t = cpu_to_processor(cpu)->idle_thread;

	*idle = 0;
	if (start == 0)
		return 0;
	all = rdtsc_ordered() - start;
	if (t != THREAD_NULL)
		*idle = cpu_time_read(t);
	return all > *idle ? all - *idle : 0;
}

/*
 * To `state', what the processor has been busy since somebody last gave it: a
 * tick on it, or a reader anywhere.  Each part of it is given once, by the one
 * that moves `found' past it.
 */
static void
cpu_load_give(
	int		cpu,
	uint64_t	busy,
	int		state)
{
	struct cpu_load	*l = &cpu_load[cpu];
	uint64_t	found = l->found, seen;

	while (busy > found) {
		seen = atomic_cmpxchg64(&l->found, found, busy);
		if (seen == found) {
			(void) atomic_add64(&l->given[state], busy - found);
			return;
		}
		found = seen;
	}
}

/* At the tick: what it found the processor doing. */
void
cpu_load_sample(
	int	cpu,
	int	state)
{
	uint64_t	idle;

	if (current_thread() != cpu_to_processor(cpu)->idle_thread)
		cpu_load_give(cpu, cpu_load_busy(cpu, &idle), state);
}

/*
 * `ticks', or what was said before if that is more: a tick is of more counts
 * once the TSC's rate has been refined upwards (tsc_refined()), and an idle
 * thread's account read from another processor may come out a little short.  A
 * caller takes the difference of two answers, which is unsigned.
 */
static natural_t
cpu_load_said(
	volatile uint32_t	*said,
	uint32_t		ticks)
{
	uint32_t	most = *said, seen;

	while ((int32_t) (ticks - most) > 0) {
		seen = atomic_cmpxchg32(said, most, ticks);
		if (seen == most)
			return ticks;
		most = seen;
	}
	return most;
}

/*
 * How many of its cases that gets wrong: a boot sees a rate refined upwards, or
 * an account that comes out short, by chance alone.
 */
unsigned
cpu_load_said_wrong(unsigned *cases)
{
	static const struct {
		uint32_t	before, now, said;
	} c[] = {
		{ 0, 0, 0 },
		{ 7, 9, 9 },
		{ 9, 7, 9 },			/* less: what it said */
		{ 0xfffffffeU, 3, 3 },		/* round the end of 32 bits */
		{ 3, 0xfffffffeU, 3 },
	};
	volatile uint32_t	said;
	unsigned		i, wrong = 0;

	for (i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		said = c[i].before;
		wrong += cpu_load_said(&said, c[i].now) != c[i].said ||
			 said != c[i].said;
	}
	*cases = i;
	return wrong;
}

/*
 * What the processor has done since it started, in ticks.  None of the four is
 * ever less than this said before, and together they are the time since, but
 * for what no tick has found yet.
 */
void
cpu_load_read(
	int		cpu,
	natural_t	ticks[CPU_STATE_MAX])
{
	struct cpu_load	*l = &cpu_load[cpu];
	uint64_t	a_tick = tsc_span_hz() / (uint64_t) hz;
	uint64_t	busy, idle, counts;
	int		state;

	busy = cpu_load_busy(cpu, &idle);
	if (busy > l->found + CPU_LOAD_UNFOUND * a_tick)
		cpu_load_give(cpu, busy, CPU_STATE_SYSTEM);
	for (state = 0; state < CPU_STATE_MAX; state++) {
		counts = l->given[state];
		if (state == CPU_STATE_IDLE)
			counts += idle;
		ticks[state] = cpu_load_said(&l->said[state], a_tick == 0 ? 0
					     : (uint32_t) (counts / a_tick));
	}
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

/* From the idle thread or to it: to it alone is with nothing else to run. */
void
cpu_time_no_tick(
	thread_t	old,
	thread_t	fresh)
{
	if (fresh != current_processor()->idle_thread)
		panic("cpu %d switches from thread %p to thread %p with its "
		      "tick stopped: nothing would end that one's turn (#1026)",
		      cpu_number(), old, fresh);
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
