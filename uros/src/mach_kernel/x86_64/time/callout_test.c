/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * callout_test: two of the callout queue's promises (#1025).
 *
 * [1] A callout put on another processor's queue runs there at its deadline.
 *     This thread, bound to one processor, puts a callout 2 ms ahead on the
 *     queue of another, CT_ROUNDS times, each processor in turn.  The other
 *     processor's timer is armed for its next tick, and it learns of the
 *     callout from the message machine_callout_new() sends it
 *     (IPI_VECTOR_CALLOUT); without the message the callout waits for that
 *     tick, which comes up to a tick after the callout was put there: the
 *     callout runs as late as a tick less the 2 ms it was put ahead, 6 to 8 ms
 *     at the median under QEMU at four processors.  So the median lateness
 *     must stay under CT_LATE_NS, each callout must run on the processor
 *     asked, and none may run before its deadline.  NOT ASKED with one
 *     processor.
 *
 * [2] A thread's wait timer makes the thread runnable in the clock's
 *     interrupt.  This thread waits CT_SLEEPS times with a 1 ms timeout, and
 *     thread_timeout() counts its runs by where they were: none may have been
 *     handed to a softclock thread (callout_running_direct()).
 *
 * Every development boot, after tick_hold, from machine_processors_ready().
 */
#include <stdint.h>
#include <kern/callout.h>
#include <kern/cpu_number.h>
#include <kern/misc_protos.h>		/* printf */
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/time_out.h>		/* timeout_ticks */
#include <mach/machine.h>		/* machine_slot[] */
#include <cpu/regs.h>			/* cpu_pause */
#include <time/timebase.h>
#include <time/callout_test.h>

#define	CT_ROUNDS	16
#define	CT_AHEAD_NS	2000000ULL	/* the callout's deadline, from now */
#define	CT_LATE_NS	2000000ULL	/* the median's bound: a fifth of a tick */
#define	CT_WAIT_TICKS	50		/* a round's wait, half a second */
#define	CT_SLEEPS	8

static struct callout		ct_co;
static volatile int		ct_fired;
static volatile int		ct_ran_on;
static volatile uint64_t	ct_at;
static int			ct_sleep_event;

static void
ct_fire(void *arg)
{
	(void) arg;
	ct_at = timebase_mono_ns();
	ct_ran_on = cpu_number();
	ct_fired = 1;
}

/* The next online processor after `from' that is not `self', or -1. */
static int
ct_other(int from, int self)
{
	int	i, c;

	for (i = 1; i <= NCPUS; i++) {
		c = (from + i) % NCPUS;
		if (c != self && machine_slot[c].is_cpu &&
		    machine_slot[c].running)
			return (c);
	}
	return (-1);
}

/* [1]: true when it was asked; *ok whether it passed. */
static int
ct_remote(int *ok)
{
	uint64_t	late[CT_ROUNDS], x, deadline;
	unsigned	r, i, j, done = 0, early = 0, elsewhere = 0, missing = 0;
	int		self, b;
	natural_t	t0;

	/* Bound where it is, its number read once it cannot move (#646). */
	self = thread_bind_here();
	b = ct_other(self, self);
	if (b < 0) {
		thread_bind(current_thread(), PROCESSOR_NULL);
		printf("callout_test: [1] a callout on another processor's "
		       "queue: NOT ASKED -- one processor (#1025)\n");
		return (0);
	}

	callout_init(&ct_co);
	for (r = 0; r < CT_ROUNDS; r++, b = ct_other(b, self)) {
		ct_fired = 0;
		deadline = timebase_mono_ns() + CT_AHEAD_NS;
		(void) callout_reset_on(&ct_co, deadline, 0, ct_fire,
					(void *) 0, b,
					C_ABSOLUTE | C_DIRECT_EXEC);
		t0 = timeout_ticks;
		while (!ct_fired && timeout_ticks - t0 < CT_WAIT_TICKS)
			cpu_pause();
		while (callout_running(&ct_co))
			cpu_pause();
		if (!ct_fired) {
			(void) callout_stop(&ct_co);
			missing++;
			continue;
		}
		if (ct_at < deadline)
			early++;
		if (ct_ran_on != b)
			elsewhere++;
		late[done++] = ct_at >= deadline ? ct_at - deadline : 0;
	}
	thread_bind(current_thread(), PROCESSOR_NULL);

	for (i = 1; i < done; i++) {
		x = late[i];
		for (j = i; j > 0 && late[j - 1] > x; j--)
			late[j] = late[j - 1];
		late[j] = x;
	}
	*ok = missing == 0 && early == 0 && elsewhere == 0 &&
	      late[done / 2] < CT_LATE_NS;
	printf("callout_test: [1] a callout put 2 ms ahead on another "
	       "processor's queue, %u times: median %llu ns past its deadline, "
	       "the most %llu; %u early, %u elsewhere, %u never ran%s (#1025)\n",
	       CT_ROUNDS, done ? (unsigned long long) late[done / 2] : 0ULL,
	       done ? (unsigned long long) late[done - 1] : 0ULL, early,
	       elsewhere, missing, *ok ? "" : " -- WRONG");
	return (1);
}

/* [2]: always asked; *ok whether it passed. */
static void
ct_direct(int *ok)
{
	unsigned long	d0 = thread_timeouts_direct;
	unsigned long	t0 = thread_timeouts_threaded;
	unsigned long	d, t;
	unsigned	i;

	for (i = 0; i < CT_SLEEPS; i++) {
		assert_wait((event_t) &ct_sleep_event, FALSE);
		thread_set_timeout_ns(1000000);
		thread_block((void (*)(void)) 0);
	}
	d = thread_timeouts_direct - d0;
	t = thread_timeouts_threaded - t0;
	*ok = t == 0 && d >= CT_SLEEPS;
	printf("callout_test: [2] a wait timer's wakeup, %u sleeps of 1 ms: "
	       "%lu in the clock's interrupt, %lu in a softclock thread%s "
	       "(#1025)\n", CT_SLEEPS, d, t, *ok ? "" : " -- WRONG");
}

void
callout_test(void)
{
	int	asked = 0, passed = 0, ok;

	printf("callout_test: starting: a callout on another processor's "
	       "queue, and a wait timer's wakeup in the clock's interrupt "
	       "(#1025)\n");
	ok = 0;
	if (ct_remote(&ok)) {
		asked++;
		passed += ok;
	}
	ok = 0;
	ct_direct(&ok);
	asked++;
	passed += ok;
	printf("callout_test: %d of %d arms passed%s\n", passed, asked,
	       passed == asked ? "" : " -- WRONG");
}
