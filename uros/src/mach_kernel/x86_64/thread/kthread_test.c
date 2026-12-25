/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -q: a kernel thread that has ended is not resumed by its creator (#1073).
 *
 * From the moment kernel_thread_start() puts a thread on a run queue the thread
 * can run to its end, before its creator's next instruction.  The creator used
 * to drop its reference there and resume the activation after: memory freed by
 * then, or another thread's, whose own creator had not started it yet.
 *
 * kthread_probe() holds the creator where the reference has just gone.  N, the
 * thread it started, ends at once, and this thread makes others, not started,
 * until one of them, V, has the memory that was N's activation.  The creator is
 * let go, and V must still have the stop it was made with.  The probe's call is
 * not in the kernel: a widen adds it, and without it the test says NOT ASKED.
 */

#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_act.h>
#include <kern/thread_swap.h>		/* thread_swappable */
#include <kern/time_out.h>		/* timeout_ticks */

#include <thread/kthread_test.h>

#define	KT_WAIT		1000		/* ticks: ten seconds, for what comes */
#define	KT_TRIES	32		/* threads made to find N's memory */

static volatile thread_t	kt_creator;	/* whom the probe holds */
static thread_act_t		kt_n_act;	/* the address N's was at */
static volatile int		kt_go;

/* How far the creator is. */
#define	KT_MADE		1		/* N is made, and about to start */
#define	KT_HELD		2		/* in the probe, its reference gone */
#define	KT_DONE		3
static volatile int		kt_phase;

/* Hold the creator until the test has given the memory to another thread. */
void
kthread_probe(thread_act_t act)
{
	natural_t	t0 = timeout_ticks;

	if (current_thread() != kt_creator || act != kt_n_act)
		return;
	kt_phase = KT_HELD;
	while (!kt_go && timeout_ticks - t0 < 2 * KT_WAIT)
		mutex_pause();
}

static void
kt_ends(void)
{
	thread_terminate_self();
}

static void
kt_creator_body(void)
{
	thread_t	n;

	kt_creator = current_thread();
	if (thread_create_at(kernel_task, &n, kt_ends) == KERN_SUCCESS) {
		thread_swappable(n->top_act, FALSE);
		kt_n_act = n->top_act;
		kt_phase = KT_MADE;
		kernel_thread_start(n, BASEPRI_SYSTEM, PROCESSOR_NULL);
	}
	kt_phase = KT_DONE;
	thread_terminate_self();
}

static boolean_t
kt_reach(int want)
{
	natural_t	t0 = timeout_ticks;

	while (kt_phase < want) {
		if (timeout_ticks - t0 >= KT_WAIT)
			return FALSE;
		mutex_pause();
	}
	return TRUE;
}

void
kthread_test(void)
{
	thread_t	made[KT_TRIES];
	thread_t	v = THREAD_NULL;
	int		i, n = 0, stops = -1, holds = -1;

	kt_creator = THREAD_NULL;
	kt_go = kt_phase = 0;

	printf("kthread_test: starting: a kernel thread ends as it is started, "
	       "and its memory is another's before its creator goes on "
	       "(#1073)\n");

	(void) kernel_thread(kernel_task, kt_creator_body, (char *) 0);
	(void) kt_reach(KT_HELD);
	if (kt_phase != KT_HELD) {
		printf("kthread_test: %s (#1073)\n", kt_phase == KT_DONE ?
		       "NOT ASKED — nothing holds the creator once its "
		       "reference is gone: a build without the widen that calls "
		       "the probe" :
		       "WRONG — the creator did not come back from the start of "
		       "its thread");
		return;
	}

	/* N's activation goes to whoever asks next, once the reaper frees it. */
	while (n < KT_TRIES && v == THREAD_NULL) {
		if (thread_create_at(kernel_task, &made[n], kt_ends)
		    != KERN_SUCCESS)
			break;
		thread_swappable(made[n]->top_act, FALSE);
		if (made[n]->top_act == kt_n_act)
			v = made[n];
		n++;
		if (v == THREAD_NULL)
			mutex_pause();
	}

	kt_go = 1;
	(void) kt_reach(KT_DONE);

	if (v != THREAD_NULL) {
		(void) act_lock_thread(v->top_act);
		stops = v->top_act->user_stop_count;
		holds = v->top_act->suspend_count;
		act_unlock_thread(v->top_act);
	}

	if (kt_phase != KT_DONE)
		printf("kthread_test: WRONG — the creator did not come back in "
		       "%d ticks (#1073)\n", KT_WAIT);
	else if (v == THREAD_NULL)
		printf("kthread_test: NOT ASKED — none of %d threads made had the "
		       "memory of the one that ended (#1073)\n", n);
	else if (stops != 1 || holds != 1)
		printf("kthread_test: WRONG — a thread made and not started has "
		       "%d stops and %d holds, where it was made with one of "
		       "each: the creator of the thread that had its memory "
		       "before resumed it (#1073)\n", stops, holds);
	else
		printf("kthread_test: PASS — a thread was started and ended, and "
		       "another, made in its memory, still has the stop it was "
		       "made with after the creator of the first went on "
		       "(#1073)\n");

	for (i = 0; i < n; i++)
		kernel_thread_start(made[i], BASEPRI_SYSTEM, PROCESSOR_NULL);
}
