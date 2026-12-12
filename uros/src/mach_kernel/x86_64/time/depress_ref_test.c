/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -y: the priority-depression timer and the thread it ends (#787 section 11,
 * #1025).
 *
 * #787 made the depression timer hold a reference on its thread, so that
 * thread_depress_timeout() could not run against a thread a termination had
 * freed as its depression ran out.  #1025 made both of a thread's timers
 * callouts that hold none: thread_deallocate() drains them before the thread
 * is freed, which keeps the same promise.
 *
 * A worker parks on an event of the test's.  This thread, from outside, arms
 * its depression with a long timeout: the callout is pending, and the
 * worker's reference count is as it was.  An abort: not pending, the count
 * the same.  A short depression, let fire: it ends, the worker's priority
 * given back, the count the same.  Then a long one again, and the worker ends
 * with it pending: once only the test's reference is left, the test gives it
 * back and the thread is freed here, and threads_freed_with_a_callout must not
 * have moved -- the drain stopped the callout before the free.  A count that
 * moved is a thread freed with its timer still on a queue, which would run
 * against freed memory or chain another thread's into the queue.
 */

#include <kern/ipc_sched.h>		/* thread_go */
#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched.h>			/* DEPRESSPRI */
#include <kern/sched_prim.h>
#include <kern/spl.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_act.h>
#include <kern/time_out.h>		/* timeout_ticks */

#include <cpu/regs.h>			/* cpu_pause */
#include <time/depress_ref_test.h>

/* Not in a header: the depression arming routine (#787). */
extern void		thread_depress_priority(thread_t, mach_msg_timeout_t);
extern kern_return_t	thread_depress_abort(thread_act_t);

#define	DEPRESS_REF_WAIT	200	/* ticks: two seconds at 100 Hz */
#define	DEPRESS_REF_LONG	100000	/* ms: longer than the test runs */
#define	DEPRESS_REF_SHORT	20	/* ms: two ticks, so it fires */

static thread_t			depress_ref_worker;
static int			depress_ref_event;
static volatile int		depress_ref_parked;
static volatile int		depress_ref_stop;
static volatile int		depress_ref_gone;

static void
depress_ref_worker_fn(void)
{
	thread_t	self = current_thread();

	depress_ref_worker = self;
	while (!depress_ref_stop) {
		assert_wait((event_t) &depress_ref_event, FALSE);
		if (depress_ref_stop) {
			clear_wait(self, THREAD_AWAKENED, FALSE);
			break;
		}
		depress_ref_parked = 1;
		thread_block((void (*)(void)) 0);
	}
	depress_ref_gone = 1;
	thread_terminate_self();
}

/* The worker blocked: waiting, and off its processor. */
static boolean_t
depress_ref_blocked(thread_t w)
{
	natural_t	t0 = timeout_ticks;

	while ((w->state & (TH_WAIT | TH_RUN)) != TH_WAIT) {
		if (timeout_ticks - t0 >= DEPRESS_REF_WAIT)
			return FALSE;
		cpu_pause();
	}
	return TRUE;
}

static long
depress_ref_count(thread_t w)
{
	long	n;
	spl_t	s;

	s = splsched();
	thread_lock(w);
	n = w->ref_count;
	thread_unlock(w);
	splx(s);
	return n;
}

void
depress_ref_test(void)
{
	thread_t	w;
	long		c0, c1, c2, c3;
	int		p1, p2, p4, ended;
	unsigned long	f0, f1;
	natural_t	t0;
	const char	*wrong = NULL;

	depress_ref_parked = 0;
	depress_ref_stop = 0;
	depress_ref_gone = 0;
	depress_ref_worker = THREAD_NULL;

	if (kernel_thread(kernel_task, depress_ref_worker_fn, (char *) 0)
							== THREAD_NULL) {
		printf("depress_ref_test: NOT ASKED — no worker (#787)\n");
		return;
	}
	t0 = timeout_ticks;
	while (depress_ref_worker == THREAD_NULL &&
	       timeout_ticks - t0 < DEPRESS_REF_WAIT)
		mutex_pause();
	w = depress_ref_worker;
	if (w == THREAD_NULL || !depress_ref_blocked(w)) {
		depress_ref_stop = 1;
		thread_wakeup((event_t) &depress_ref_event);
		printf("depress_ref_test: NOT ASKED — the worker did not park "
		       "(#787)\n");
		return;
	}
	thread_reference(w);		/* the test's own, dropped at the end */

	printf("depress_ref_test: starting: a parked worker's depression is "
	       "armed, aborted, armed to fire, and armed to be pending as the "
	       "worker ends and is freed (#787, #1025)\n");

	c0 = depress_ref_count(w);

	/* Arm: pending, and no reference taken (#1025). */
	thread_depress_priority(w, DEPRESS_REF_LONG);
	p1 = callout_pending(&w->depress_timer) != 0;
	c1 = depress_ref_count(w);

	/* Abort: no longer pending. */
	(void) thread_depress_abort(w->top_act);
	p2 = callout_pending(&w->depress_timer) != 0;
	c2 = depress_ref_count(w);

	/* Arm short and let it fire: the priority comes back. */
	(void) depress_ref_blocked(w);
	thread_depress_priority(w, DEPRESS_REF_SHORT);
	t0 = timeout_ticks;
	while ((callout_pending(&w->depress_timer) ||
		callout_running(&w->depress_timer) ||
		w->depress_priority != -1) &&
	       timeout_ticks - t0 < DEPRESS_REF_WAIT)
		mutex_pause();
	ended = !callout_pending(&w->depress_timer) &&
		w->depress_priority == -1;
	c3 = depress_ref_count(w);

	/* Arm long a last time, and let the worker end with it pending. */
	(void) depress_ref_blocked(w);
	thread_depress_priority(w, DEPRESS_REF_LONG);
	p4 = callout_pending(&w->depress_timer) != 0;
	depress_ref_stop = 1;
	thread_wakeup((event_t) &depress_ref_event);
	t0 = timeout_ticks;
	while ((!depress_ref_gone || depress_ref_count(w) != 1) &&
	       timeout_ticks - t0 < DEPRESS_REF_WAIT)
		mutex_pause();
	if (depress_ref_count(w) != 1) {
		thread_deallocate(w);
		printf("depress_ref_test: NOT ASKED — the ended worker held "
		       "more than the test's reference after two seconds, so "
		       "its free was not this thread's to watch (#1025)\n");
		return;
	}
	f0 = threads_freed_with_a_callout;
	thread_deallocate(w);		/* the last: freed here */
	f1 = threads_freed_with_a_callout;

	if (!p1)
		wrong = "the armed depression was not on a callout queue";
	else if (c1 != c0)
		wrong = "arming the depression changed the reference count";
	else if (p2 || c2 != c0)
		wrong = "the aborted depression was left pending, or the count "
			"changed";
	else if (!ended)
		wrong = "a 20 ms depression did not end in two seconds";
	else if (c3 != c0)
		wrong = "the depression's end changed the reference count";
	else if (!p4)
		wrong = "the last depression was not pending as the worker ended";
	else if (f1 != f0)
		wrong = "the worker was freed with its depression's callout "
			"still pending or running";

	if (wrong != NULL)
		printf("depress_ref_test: WRONG — %s: the count was %ld before, "
		       "%ld armed, %ld aborted, %ld after the end, freed with "
		       "a callout %lu time(s) (#1025)\n",
		       wrong, c0, c1, c2, c3, f1 - f0);
	else
		printf("depress_ref_test: PASS — the depression was pending "
		       "armed and not aborted, ended in time, the count %ld "
		       "throughout, and the worker ended with one pending was "
		       "freed with none: the drain stopped it first (#1025)\n",
		       c0);
}
