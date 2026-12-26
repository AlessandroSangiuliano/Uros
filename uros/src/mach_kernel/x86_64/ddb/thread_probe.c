/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Two threads made to be looked at: one asleep, for the debugger to walk
 * (#428, #1078), and one whose first function returns (#771).
 */

#include <kern/lock.h>		/* #771, #1025: tick_pause() */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_swap.h>
#include <kern/time_out.h>		/* #771: hz */

#include <cpu/spl.h>
#include <ddb/ddb.h>
#include <ddb/thread_probe.h>

/*
 * Whether `th' is asleep on `event' and off its processor -- TH_WAIT and
 * nothing else, the state thread_dispatch() leaves -- asked once a tick for up
 * to ten seconds, the processor given up between.
 */
static int
thread_probe_parked(thread_t th, event_t event)
{
	for (int i = 0; i < 10 * hz; i++) {
		spl_t	s = splsched();
		int	parked;

		thread_lock(th);
		parked = (th->state & (TH_SCHED_STATE | TH_SWAPPED_OUT)) == TH_WAIT
			 && th->wait_event == event;
		thread_unlock(th);
		splx(s);
		if (parked)
			return 1;
		tick_pause();
	}
	return 0;
}

/*
 * ── -L: a thread asleep, for the debugger to walk ─────────────────────
 *
 * A thread that sleeps keeps its frames, and they are what says why it
 * sleeps.  The debugger starts from the frame pointer that the switch saved
 * and walks them (describe_thread(), ddb.c), and that is a word it finds by
 * the order in which context.S pushes: put out of step, the walk does not come
 * back empty, it comes back well formed and about somewhere the thread has
 * never been.  So one is made to sleep under two functions with names of their
 * own, and the prompt is opened: `T' on it has to name both, the inner first,
 * and `l' the function it began in.  And another is made and never let go,
 * which has a frame that nobody ran and nothing under it to walk: `T' on it has
 * to say so, and what it is to begin in.  scripts/ddb-sleeper.sh asks.
 *
 * ⚠️ Until #1078 this built the other kind, a thread asleep with a
 * continuation: it kept no frame, and what was asked was that the debugger
 * refused to walk it and said where it would resume.  No thread sleeps so now.
 */
static int		sleeper_event;		/* nobody signals this */
static volatile int	sleeper_woken;

static __attribute__((noinline)) void
sleeper_waits(void)
{
	spl_t	s = splsched();

	assert_wait((event_t) &sleeper_event, TRUE);
	splx(s);
	thread_block();
	sleeper_woken++;	/* so that the call above is no jump */
}

static __attribute__((noinline)) void
sleeper_calls(void)
{
	sleeper_waits();
	sleeper_woken++;	/* nor this one */
}

static void
sleeper_body(void)
{
	for (;;)
		sleeper_calls();
}

static void
sleeper_never(void)
{
	panic("sleeper: a thread that was never let go runs (#1078)");
}

void
sleeper_start(void)
{
	thread_t	th, unstarted;

	if (thread_create_at(kernel_task, &th, sleeper_body) != KERN_SUCCESS ||
	    thread_create_at(kernel_task, &unstarted, sleeper_never)
	    != KERN_SUCCESS) {
		printf("sleeper: WRONG — could not create the threads (#428)\n");
		return;
	}

	thread_swappable(th, FALSE);

	kernel_thread_start(th, BASEPRI_SYSTEM, PROCESSOR_NULL);

	if (!thread_probe_parked(th, (event_t) &sleeper_event)) {
		printf("sleeper: WRONG — the thread never came to its sleep in "
		       "ten seconds, so there is nothing for the debugger to "
		       "walk (#428)\n");
		return;
	}

	printf("sleeper: thread %p sleeps in sleeper_waits(), called by "
	       "sleeper_calls(): `T' on it has to name both (#428, #1078)\n",
	       th);
	printf("sleeper: thread %p was made and not let go: `T' on it has to say "
	       "that it never ran, and name sleeper_never() (#1078)\n",
	       unstarted);

	Debugger("one thread is asleep, and one has never run");
}

/*
 * ── -l: a thread whose first function returns (#771) ──────────────────
 *
 * There is nothing under a thread's first function but the trampoline that
 * called it, so one that returns has nowhere to go, and the kernel has to stop
 * and say WHICH: falling off would end in a panic that knows only that "a
 * thread function" returned.  The machine stops in thread_begin_trampoline,
 * naming start_return_body, and the merge test reads that line (kind
 * startret).
 */
static int	start_return_after;

static void
start_return_body(void)
{
	printf("start_return: the thread's first function began, and returns "
	       "(#771)\n");
}

void
start_return_start(void)
{
	thread_t	th;
	spl_t		s;

	if (thread_create_at(kernel_task, &th, start_return_body)
	    != KERN_SUCCESS) {
		printf("start_return: WRONG — could not create the thread whose "
		       "first function returns (#771)\n");
		return;
	}

	thread_swappable(th, FALSE);

	printf("start_return: thread %p has a first function that returns, at "
	       "%p; it is started now, and the machine must stop naming it "
	       "(#771)\n", th, start_return_body);

	/*
	 * And give it the processor: a wait nobody ends, bounded at ten
	 * seconds.  The machine stops before it is over; a wait that ends was a
	 * function that returned and nothing that noticed.
	 */
	kernel_thread_start(th, KERNEL_THREAD_TASK_PRI, PROCESSOR_NULL);
	s = splsched();
	assert_wait((event_t) &start_return_after, FALSE);
	thread_set_timeout(10 * hz);
	splx(s);
	thread_block();

	printf("start_return: WRONG — ten seconds after its thread was started "
	       "the machine still runs: a thread's first function returned and "
	       "nothing stopped it (#771)\n");
}
