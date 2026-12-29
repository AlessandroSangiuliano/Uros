/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -d: a second wakeup on a dispatching processor does not take the place of
 * a better thread (#787, section 7), and takes no place it cannot lock
 * (#1158).
 *
 * An idle processor that a wakeup has given a thread is DISPATCHING until it
 * switches to it, and a wakeup made on it meanwhile -- from the interrupt that
 * ended its halt -- reached thread_setrun()'s preemption check, which swapped
 * next_thread for the new thread whatever the two priorities.  The better
 * thread then waited behind the worse one, and on one processor a wakeup of
 * two sleepers, the better first, inverted them every time.
 *
 * And the thread a better one displaced went to a run queue without its lock
 * (#1158).  A null runq is the thread lock's (kern/thread.h): one that holds
 * it and has read it on none -- thread_depress_timeout()'s set_pri(), ending a
 * depression in a softclock thread -- found it on a queue the next moment, and
 * asserted, 3 times in 5664 boots of the epic under TCG at four processors.
 *
 * H, and L below it, bound to the master unless said, wait to be woken by the
 * master's tick, after it has run its callout queue, through
 * dispatch_test_tick_probe(), whose call site a widen adds; a build without
 * the widen never calls it, and the test says NOT ASKED.  The probe also notes
 * whether the master was idle when it ran: only then does the first wakeup
 * make it DISPATCHING, and the question is asked.
 *
 * [2] L, then H, each on its own event: the master dispatching L when H is
 *     woken, H takes its place and L goes to a run queue -- under its own
 *     lock, which run_queue_enqueue() asserts -- and H runs first.  Both bound
 *     to the master: thread_setrun()'s bound branch.
 * [3] The same unbound, at one processor: its unbound branch.  NOT ASKED with
 *     more, where L may be dispatched to another processor.
 * [4] L, then H, with L's lock held by this thread on another processor from
 *     just after L's wakeup to DISPATCH_HOLD_MS past H's, as
 *     thread_depress_timeout() holds it: L's runq, null when the lock was
 *     taken, must stay null while it is held.  NOT ASKED with one processor.
 * [1] H, then L, on one event: H must run first.  Last, and its line ends the
 *     test.
 */

#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched.h>			/* BASEPRI_SYSTEM */
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/time_out.h>		/* timeout_ticks */

#include <cpu/regs.h>			/* cpu_pause */
#include <time/clock_event.h>		/* the master's tick held on (#1026) */
#include <time/tsc.h>			/* [4]'s hold, by the TSC */
#include <time/dispatch_test.h>

#define	DISPATCH_TEST_WAIT	200	/* ticks: two seconds at 100 Hz */
#define	DISPATCH_TEST_L_PRI	(BASEPRI_SYSTEM + 8)
#define	DISPATCH_HOLD_MS	5	/* [4]: L's lock held past H's wakeup */
#define	DISPATCH_PROBE_MS	10	/* [4]: the probe's wait for the hold */

#define	DISPATCH_H	0
#define	DISPATCH_L	1

static int		dispatch_test_event;	/* [1]: H and L wait on it */
static int		dispatch_test_own[2];	/* [2]-[4]: each on its own */
static volatile int	dispatch_test_order;	/* 0: [1]'s; 1: L, then H */
static volatile int	dispatch_test_bind;	/* H and L bound to the master */
static volatile int	dispatch_test_armed;	/* the probe wakes them once */
static volatile int	dispatch_test_fired;
static volatile int	dispatch_test_was_idle;	/* the master, when it did */
static volatile int	dispatch_test_parked[2];	/* H, L */
static volatile int	dispatch_test_seq;
static volatile int	dispatch_test_ran[2];	/* their place in the order */
static thread_t volatile dispatch_test_thread[2];

/*
 * [4]'s hold: 1 asked, 2 L woken -- take its lock now -- 3 held, 4 let go.
 * The probe waits for 3 before it wakes H, DISPATCH_PROBE_MS at most.
 */
static volatile int	dispatch_test_hold;
static volatile int	dispatch_test_hold_late;

/*
 * [2]-[4]: the master's state as the probe began and after L's wakeup, and the
 * priority of the thread it was dispatching then if not L (-1 otherwise): a
 * thread its callouts woke at that tick, sent to it as an idle processor,
 * leaves it dispatching that one, and L, woken behind it, goes to a run queue.
 */
static volatile int	dispatch_test_state_at_probe;
static volatile int	dispatch_test_state_after_l;
static volatile int	dispatch_test_ahead_pri;

/*
 * [4]: the master's ticks let go by because the master was not idle in its
 * state as the probe began -- that tick's callouts had already woken a thread
 * for it, which it was dispatching, and L would go to a run queue behind it.
 * In 4 boots of 6 at two processors on omen, and 2 of 4 on victus, the master
 * was so dispatching a thread at priority 1 at the one tick [4] then asked.
 */
static volatile int	dispatch_test_busy_ticks;

/*
 * Called from the master's tick, after it has run its callout queue, by the
 * widen's call site; never otherwise.  Interrupt context: the wakeups, once.
 */
void
dispatch_test_tick_probe(void)
{
	uint64_t	t0, budget;

	if (!dispatch_test_armed)
		return;
	if (dispatch_test_hold == 1 &&
	    current_processor()->state != PROCESSOR_IDLE) {
		dispatch_test_busy_ticks++;
		return;
	}
	dispatch_test_armed = 0;
	dispatch_test_was_idle =
	    (current_thread() == current_processor()->idle_thread);
	dispatch_test_state_at_probe = current_processor()->state;
	dispatch_test_fired = 1;
	if (dispatch_test_order == 0) {
		thread_wakeup((event_t) &dispatch_test_event);
		return;
	}
	thread_wakeup((event_t) &dispatch_test_own[DISPATCH_L]);
	{
		processor_t	m = current_processor();
		thread_t	n = m->next_thread;

		dispatch_test_state_after_l = m->state;
		dispatch_test_ahead_pri = (m->state == PROCESSOR_DISPATCHING &&
		    n != THREAD_NULL && n != dispatch_test_thread[DISPATCH_L]) ?
		    n->sched_pri : -1;
	}
	if (dispatch_test_hold == 1) {
		dispatch_test_hold = 2;
		budget = tsc_hz() * DISPATCH_PROBE_MS / 1000;
		t0 = rdtsc();
		while (dispatch_test_hold == 2 && rdtsc() - t0 < budget)
			cpu_pause();
		if (dispatch_test_hold == 2)
			dispatch_test_hold_late = 1;
	}
	thread_wakeup((event_t) &dispatch_test_own[DISPATCH_H]);
}

static void
dispatch_test_sleeper(int me)
{
	dispatch_test_thread[me] = current_thread();
	if (dispatch_test_bind) {
		thread_bind(current_thread(), master_processor);
		thread_block();	/* runs next on the master */
	}
	if (me == DISPATCH_L)
		thread_set_own_priority(DISPATCH_TEST_L_PRI);

	assert_wait((event_t) (dispatch_test_order == 0 ?
			       &dispatch_test_event : &dispatch_test_own[me]),
		    FALSE);
	dispatch_test_parked[me] = 1;
	thread_block();

	dispatch_test_ran[me] = ++dispatch_test_seq;
	thread_terminate_self();
}

static void
dispatch_test_h(void)
{
	dispatch_test_sleeper(DISPATCH_H);
}

static void
dispatch_test_l(void)
{
	dispatch_test_sleeper(DISPATCH_L);
}

static boolean_t
dispatch_test_wait(volatile int *v)
{
	natural_t	t0 = timeout_ticks;

	while (*v == 0) {
		if (timeout_ticks - t0 >= DISPATCH_TEST_WAIT)
			return FALSE;
		mutex_pause();
	}
	return TRUE;
}

/*
 * [4], on the processor this thread is bound to, not the master: L's lock
 * taken once the probe has woken L, its runq read, H let be woken, and the
 * lock held DISPATCH_HOLD_MS more with runq read all along.  *queued is set
 * where L was found on a run queue meanwhile.
 */
static void
dispatch_test_holder(int *queued, int *before)
{
	natural_t	t0 = timeout_ticks;
	uint64_t	h0, budget = tsc_hz() * DISPATCH_HOLD_MS / 1000;
	thread_t	l;
	spl_t		s;

	*queued = *before = 0;
	while (dispatch_test_hold == 1 &&
	       timeout_ticks - t0 < DISPATCH_TEST_WAIT)
		cpu_pause();
	if (dispatch_test_hold != 2)
		return;
	l = dispatch_test_thread[DISPATCH_L];
	s = splsched();
	thread_lock(l);
	*before = l->runq != RUN_QUEUE_NULL;
	dispatch_test_hold = 3;
	h0 = rdtsc();
	while (rdtsc() - h0 < budget) {
		if (l->runq != RUN_QUEUE_NULL)
			*queued = 1;
		cpu_pause();
	}
	thread_unlock(l);
	splx(s);
	dispatch_test_hold = 4;
}

/*
 * One arm: H and L made and parked, the probe armed, and both waited for to
 * run.  -1 where they did not both park, 0 where they did not both run, 1
 * where they did.
 */
static int
dispatch_test_arm(int order, int bind, int hold, int *queued, int *before)
{
	natural_t	t0;
	int		i;

	dispatch_test_armed = 0;
	dispatch_test_fired = 0;
	dispatch_test_was_idle = 0;
	dispatch_test_seq = 0;
	dispatch_test_hold = 0;
	dispatch_test_hold_late = 0;
	dispatch_test_busy_ticks = 0;
	dispatch_test_order = order;
	dispatch_test_bind = bind;
	for (i = 0; i < 2; i++) {
		dispatch_test_parked[i] = dispatch_test_ran[i] = 0;
		dispatch_test_thread[i] = THREAD_NULL;
	}

	if (kernel_thread(kernel_task, dispatch_test_h, (char *) 0)
							== THREAD_NULL ||
	    !dispatch_test_wait(&dispatch_test_parked[DISPATCH_H]) ||
	    kernel_thread(kernel_task, dispatch_test_l, (char *) 0)
							== THREAD_NULL ||
	    !dispatch_test_wait(&dispatch_test_parked[DISPATCH_L]))
		return -1;

	if (hold)
		dispatch_test_hold = 1;
	dispatch_test_armed = 1;
	if (hold)
		dispatch_test_holder(queued, before);

	t0 = timeout_ticks;
	while ((!dispatch_test_ran[DISPATCH_H] ||
		!dispatch_test_ran[DISPATCH_L]) &&
	       timeout_ticks - t0 < DISPATCH_TEST_WAIT)
		mutex_pause();
	if (!dispatch_test_fired) {
		dispatch_test_armed = 0;
		/* Let H and L go, so they do not wait for good. */
		thread_wakeup((event_t) (order == 0 ? &dispatch_test_event :
					 &dispatch_test_own[DISPATCH_L]));
		if (order != 0)
			thread_wakeup((event_t) &dispatch_test_own[DISPATCH_H]);
		return 0;
	}
	return dispatch_test_ran[DISPATCH_H] && dispatch_test_ran[DISPATCH_L];
}

/* [2] and [3]: L, then H; H must take L's place, and run first. */
static void
dispatch_test_displace(int arm, int bind)
{
	int	queued, before, r = dispatch_test_arm(1, bind, 0, &queued, &before);
	const char *how = bind ? "bound to the master" : "unbound";

	if (r < 0)
		printf("dispatch_test: [%d] L, then H, %s: NOT ASKED -- they did "
		       "not both park in %u ticks (#1158)\n", arm, how,
		       DISPATCH_TEST_WAIT);
	else if (r == 0 && dispatch_test_fired)
		printf("dispatch_test: [%d] L, then H, %s: woken by the tick, "
		       "they did not both run in %u ticks -- WRONG (#1158)\n",
		       arm, how, DISPATCH_TEST_WAIT);
	else if (!dispatch_test_fired)
		printf("dispatch_test: [%d] L, then H, %s: NOT ASKED -- the tick "
		       "probe was never called: a build without the widen that "
		       "adds its call site (#1158)\n", arm, how);
	else if (!dispatch_test_was_idle)
		printf("dispatch_test: [%d] L, then H, %s: NOT ASKED -- the "
		       "master was not idle when its tick woke them (#1158)\n",
		       arm, how);
	else if (dispatch_test_ran[DISPATCH_H] < dispatch_test_ran[DISPATCH_L])
		printf("dispatch_test: [%d] L, then H, %s: H took the place of "
		       "L, which the master was dispatching, and ran first; L "
		       "went to a run queue under its own lock (#1158)\n", arm,
		       how);
	else
		printf("dispatch_test: [%d] L, then H, %s: L ran first -- H took "
		       "no place from a thread whose lock no one held -- WRONG "
		       "(#1158)\n", arm, how);
}

static void
dispatch_test_run(void)
{
	thread_t	self = current_thread();
	int		i, ncpu = 0, other = -1, queued, before, r;

	for (i = 0; i < NCPUS; i++) {
		processor_t p = cpu_to_processor(i);

		if (p == PROCESSOR_NULL || p->state == PROCESSOR_OFF_LINE)
			continue;
		ncpu++;
		if (i != master_cpu)
			other = i;
	}
	/* Off the master, so that it idles while H and L wait. */
	if (other >= 0) {
		thread_bind(self, cpu_to_processor(other));
		thread_block();
	}

	printf("dispatch_test: starting: H at %d and L at %d, woken by the "
	       "master's tick while it dispatches (#787, #1158)\n",
	       BASEPRI_SYSTEM, DISPATCH_TEST_L_PRI);

	dispatch_test_displace(2, 1);
	if (!dispatch_test_fired) {
		if (other >= 0)
			thread_bind(self, PROCESSOR_NULL);
		printf("dispatch_test: NOT ASKED — the tick probe was never "
		       "called: a build without the widen that adds its call "
		       "site (#787)\n");
		return;
	}
	if (ncpu == 1)
		dispatch_test_displace(3, 0);
	else
		printf("dispatch_test: [3] L, then H, unbound: NOT ASKED -- %d "
		       "processors, and L may be dispatched to another (#1158)\n",
		       ncpu);

	if (other < 0)
		printf("dispatch_test: [4] L's lock held while H is woken: NOT "
		       "ASKED -- one processor, none to hold it from (#1158)\n");
	else {
		r = dispatch_test_arm(1, 1, 1, &queued, &before);
		if (r < 0 || (!dispatch_test_fired &&
			      dispatch_test_busy_ticks == 0))
			printf("dispatch_test: [4] L's lock held while H is "
			       "woken: %s -- WRONG (#1158)\n", r < 0 ?
			       "H and L did not both park" :
			       "the tick probe was not called");
		else if (!dispatch_test_fired)
			printf("dispatch_test: [4] L's lock held while H is "
			       "woken: NOT ASKED -- at each of the master's %d "
			       "ticks it was dispatching a thread the tick had "
			       "woken (#1158)\n", dispatch_test_busy_ticks);
		else if (!dispatch_test_was_idle || dispatch_test_hold_late ||
			 dispatch_test_hold != 4 || before)
			printf("dispatch_test: [4] L's lock held while H is "
			       "woken: NOT ASKED -- %s; the master's state %d at "
			       "the probe, %d after L's wakeup, dispatching a "
			       "thread at %d (#1158)\n",
			       !dispatch_test_was_idle ? "the master was not "
			       "idle when its tick woke them" : before ? "L was "
			       "on a run queue when its lock was taken" :
			       "its lock was not taken in time",
			       dispatch_test_state_at_probe,
			       dispatch_test_state_after_l,
			       dispatch_test_ahead_pri);
		else if (queued)
			printf("dispatch_test: [4] L's lock held on cpu %d from "
			       "its wakeup to %d ms past H's, null runq: L was "
			       "put on a run queue meanwhile -- WRONG (#1158)\n",
			       other, DISPATCH_HOLD_MS);
		else
			printf("dispatch_test: [4] L's lock held on cpu %d from "
			       "its wakeup to %d ms past H's: its runq null "
			       "throughout, and %s ran first; %d of the master's "
			       "ticks let go by, busy (#1158)%s\n", other,
			       DISPATCH_HOLD_MS, dispatch_test_ran[DISPATCH_H] <
			       dispatch_test_ran[DISPATCH_L] ? "H" : "L",
			       dispatch_test_busy_ticks,
			       r ? "" : ", though they did not both run -- WRONG");
	}

	r = dispatch_test_arm(0, 1, 0, &queued, &before);
	if (other >= 0)
		thread_bind(self, PROCESSOR_NULL);

	if (r < 0)
		printf("dispatch_test: NOT ASKED — H and L did not both park "
		       "in %u ticks (#787)\n", DISPATCH_TEST_WAIT);
	else if (!dispatch_test_fired)
		printf("dispatch_test: NOT ASKED — the tick probe was never "
		       "called: a build without the widen that adds its call "
		       "site (#787)\n");
	else if (!r)
		printf("dispatch_test: WRONG — woken by the tick, H %s and L "
		       "%s in %u ticks (#787)\n",
		       dispatch_test_ran[DISPATCH_H] ? "ran" : "did not run",
		       dispatch_test_ran[DISPATCH_L] ? "ran" : "did not run",
		       DISPATCH_TEST_WAIT);
	else if (!dispatch_test_was_idle)
		printf("dispatch_test: NOT ASKED — the master was not idle "
		       "when its tick woke H and L, so no dispatch was in "
		       "progress for the second wakeup to meet; H ran %s "
		       "(#787)\n", dispatch_test_ran[DISPATCH_H] <
		       dispatch_test_ran[DISPATCH_L] ? "first" : "second");
	else if (dispatch_test_ran[DISPATCH_L] < dispatch_test_ran[DISPATCH_H])
		printf("dispatch_test: WRONG — the master was idle, its tick "
		       "woke H and then L, and L ran first: the second wakeup "
		       "took the place of the better thread the dispatch had "
		       "been given (#787)\n");
	else
		printf("dispatch_test: PASS — the master was idle, its tick "
		       "woke H and then L, and H ran first (#787)\n");
}

/*
 * #1026: what wakes H and L is the tick of a master with nothing to run, which
 * has none unless it is asked for.
 */
void
dispatch_test(void)
{
	clock_event_tick_hold();
	dispatch_test_run();
	clock_event_tick_release();
}
