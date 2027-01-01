/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -w: the hand-off on block reaches the thread it names, and that thread does
 * not wait behind another one when its waker leaves (#777).
 *
 * A send names the thread it wakes, and thread_setrun() hands off to that
 * thread alone: any other wakeup on the way goes the ordinary way.  And the
 * waker's leaving settles the bet: if the thread it queued is not the one that
 * gets the processor, it goes back the ordinary way, because no other processor
 * reads this queue.
 *
 * Both are asked here because a thread can be bound here, which a task cannot
 * do.  This thread, bound where it is, stands for the sender, and names the
 * wakee as ipc_mqueue_deliver() does.  A thread bound to the same processor at
 * a higher priority is what thread_select() takes instead of the wakee; it
 * runs until the wakee has run or two seconds are up, so a good kernel is out
 * of it as soon as the wakee runs and a bad one comes out saying so.  The wakee
 * has to run somewhere else meanwhile, which takes a second processor.
 *
 * #954: the hand-off is asked while this thread cannot leave its processor.
 * It runs on the startup thread, at the kernel task's BASEPRI_USER, below the
 * wakee and the other thread: once in thousands of boots under TCG, a tick
 * between the wakeup and the look let the wakee preempt it, the bet won and
 * settled, handoff_wakee cleared, and the look found no hand-off.  So it asks
 * at a priority between the wakee's and the high thread's, with preemption
 * off from the first wakeup to the last look.
 *
 * #1015: whether the second question was asked is read as the waker leaves,
 * from its bet, and a wakee held behind the high thread is WRONG before
 * anything else is asked.  Read off the undo counter, a defect that drops the
 * bet without undoing it read as a wakee that had run first, NOT ASKED, in
 * every boot of 777-wakee-left-behind.
 *
 * #1189: and the high thread says where the wakee waited, first thing.  Until
 * then the wakee was held if it had not run in two seconds; now a thread that
 * waits on a processor's queue is found there by the scan of the stuck ones
 * (do_thread_scan()) within two ticks of sched_tick, and a wakee left behind
 * went elsewhere after 1.86 s, which is as good as being left, and passed.
 */

#include <stdint.h>

#include <kern/cpu_number.h>
#include <kern/machine.h>		/* machine_info */
#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/queue.h>
#include <kern/sched.h>
#include <kern/sched_prim.h>
#include <kern/spl.h>
#include <kern/task.h>
#include <kern/thread.h>

#include <cpu/bound_thread.h>
#include <cpu/wakee_test.h>
#include <cpu/regs.h>			/* cpu_pause */
#include <cpu/smp.h>			/* real_ncpus */
#include <time/tsc.h>

#define	WAKEE_TEST_HELD_S	2	/* how long the wakee may be held */
#define	WAKEE_TEST_WAIT_S	10	/* a thread's start, or its end */
#define	WAKEE_TEST_HIGH	(BASEPRI_KERNEL + 1)
#define	WAKEE_TEST_WAKER (BASEPRI_KERNEL + 2)	/* #954: above all but HIGH */
#define	WAKEE_TEST_LOW	(BASEPRI_SYSTEM + 2)

/* The events: one thread waits on each, and each is woken once. */
static int		wakee_test_wakee_event;
static int		wakee_test_other_event;
static int		wakee_test_high_event;
static int		wakee_test_done_event;

static volatile int	wakee_test_cpu;	/* where this test runs */
static volatile int	wakee_test_wakee_on = -1; /* where the wakee ran */
static volatile int	wakee_test_wakee_ran;
static volatile int	wakee_test_other_ran;
static volatile int	wakee_test_high_done;
static volatile int	wakee_test_high_held;	/* the two seconds ran out */
static thread_t		wakee_test_named;	/* the wakee, never followed */
static volatile int	wakee_test_left_here;	/* #1189: it was still queued */
static volatile uint64_t wakee_test_high_ticks;

static void
wakee_test_wakee(void)
{
	thread_set_own_priority(WAKEE_TEST_LOW);
	assert_wait((event_t) &wakee_test_wakee_event, FALSE);
	thread_block();
	mp_disable_preemption();
	wakee_test_wakee_on = cpu_number();
	mp_enable_preemption();
	wakee_test_wakee_ran = 1;
	thread_terminate_self();
}

static void
wakee_test_other(void)
{
	assert_wait((event_t) &wakee_test_other_event, FALSE);
	thread_block();
	wakee_test_other_ran = 1;
	thread_terminate_self();
}

/*
 * Is the wakee on this processor's own run queue?  Looked for by name, as
 * thread_handoff_undo() does and for its reason: a wakee that ran may have ended,
 * and one found there is alive.
 */
static boolean_t
wakee_test_queued_here(void)
{
	run_queue_t	rq;
	queue_t		q;
	queue_entry_t	e;
	boolean_t	found = FALSE;
	int		pri;
	spl_t		s;

	s = splsched();
	mp_disable_preemption();
	rq = &current_processor()->runq;
	simple_lock(&rq->lock);
	for (pri = rq->low; pri <= MINPRI && !found; pri++) {
		q = rq->runq + pri;
		for (e = queue_first(q); !queue_end(q, e); e = queue_next(e))
			if ((thread_t) e == wakee_test_named)
				found = TRUE;
	}
	simple_unlock(&rq->lock);
	mp_enable_preemption();
	splx(s);
	return found;
}

static void
wakee_test_high(void)
{
	uint64_t	hz = tsc_hz(), t0;

	thread_bind(current_thread(), cpu_to_processor(wakee_test_cpu));
	thread_block();	/* runs next where it is bound */
	thread_set_own_priority(WAKEE_TEST_HIGH);
	assert_wait((event_t) &wakee_test_high_event, FALSE);
	thread_block();

	wakee_test_left_here = wakee_test_queued_here();
	t0 = rdtsc();
	while (!wakee_test_wakee_ran &&
	       rdtsc() - t0 < hz * WAKEE_TEST_HELD_S)
		cpu_pause();
	wakee_test_high_ticks = rdtsc() - t0;
	wakee_test_high_held = !wakee_test_wakee_ran;
	wakee_test_high_done = 1;
	thread_wakeup((event_t) &wakee_test_done_event);
	thread_terminate_self();
}

/* Off every processor, and waiting: what a wakeup hands to thread_setrun(). */
static boolean_t
wakee_test_parked(thread_t th, uint64_t hz)
{
	uint64_t	t0 = rdtsc();

	while ((th->state & (TH_WAIT | TH_RUN)) != TH_WAIT) {
		if (rdtsc() - t0 >= hz * WAKEE_TEST_WAIT_S)
			return FALSE;
		mutex_pause();
	}
	return TRUE;
}

static boolean_t
wakee_test_wait(volatile int *v, uint64_t hz)
{
	uint64_t	t0 = rdtsc();

	while (*v == 0) {
		if (rdtsc() - t0 >= hz * WAKEE_TEST_WAIT_S)
			return FALSE;
		mutex_pause();
	}
	return TRUE;
}

void
wakee_test(void)
{
	uint64_t	hz = tsc_hz();
	thread_t	self = current_thread();
	thread_t	wakee, other, high, took_first, took_named;
	unsigned long	undone[SCHED_HANDOFF_UNDO_WHERE], left;
	int		me, i, ncpu = 0, was_pri;
	boolean_t	bet_open;	/* #1015: as this thread left */
	int		ran_first;	/* #1015: the wakee had run by then */

	for (i = 0; i < NCPUS; i++) {
		processor_t p = cpu_to_processor(i);

		if (p != PROCESSOR_NULL && p->state != PROCESSOR_OFF_LINE)
			ncpu++;
	}
	if (ncpu < 2 || hz == 0 || sched_rpc_handoff == 0 ||
	    machine_info.avail_cpus < real_ncpus) {
		printf("wakee_test: NOT ASKED — %d processor(s), TSC at %llu "
		       "Hz, hand-off reach %d, %d of %d processors in: a wakee "
		       "needs a second one to go to, and the hand-off to be on "
		       "(#777)\n", ncpu, (unsigned long long) hz,
		       sched_rpc_handoff, machine_info.avail_cpus, real_ncpus);
		return;
	}

	me = thread_bind_here();
	wakee_test_cpu = me;
	printf("wakee_test: starting: a thread named the wakee, another, and "
	       "one of a higher priority bound to processor %d (#777)\n", me);
	wakee = kernel_thread(kernel_task, wakee_test_wakee, (char *) 0);
	other = kernel_thread(kernel_task, wakee_test_other, (char *) 0);
	high = kernel_thread(kernel_task, wakee_test_high, (char *) 0);
	if (wakee == THREAD_NULL || other == THREAD_NULL || high == THREAD_NULL ||
	    !wakee_test_parked(wakee, hz) ||
	    !wakee_test_parked(other, hz) ||
	    !wakee_test_parked(high, hz)) {
		bound_thread_never_ran("wakee_test", "one of its three threads",
				       -1);
		thread_bind(self, PROCESSOR_NULL);
		return;
	}

	wakee_test_named = wakee;

	/* #954: above the wakee and the other thread, below the high one. */
	was_pri = self->priority;
	thread_set_own_priority(WAKEE_TEST_WAKER);

	printf("wakee_test: processor %d names the wakee, wakes another "
	       "thread, wakes the wakee, and leaves for a thread of higher "
	       "priority bound there; its priority %d, raised from %d, the "
	       "wakee's %d, the other's %d, the high one's %d to come (#777, "
	       "#954)\n", me, self->sched_pri, was_pri, wakee->sched_pri,
	       other->sched_pri, WAKEE_TEST_HIGH);

	sched_rpc_handoff_undone(undone);
	left = undone[URMACH_HANDOFF_UNDO_LEFT];

	/* What ipc_mqueue_deliver() does, around another thread's wakeup:
	 * asked where this thread cannot leave its processor (#954). */
	mp_disable_preemption();
	self->handoff_hint = TRUE;
	self->handoff_target = wakee;
	thread_wakeup((event_t) &wakee_test_other_event);
	took_first = self->handoff_wakee;
	thread_wakeup((event_t) &wakee_test_wakee_event);
	took_named = self->handoff_wakee;
	self->handoff_target = THREAD_NULL;
	self->handoff_hint = FALSE;
	mp_enable_preemption();

	/* And this thread leaves, with something better than the wakee here. */
	/*
	 * #1015: what it leaves is read as it leaves, with nothing between the
	 * look and the high thread's wakeup: whether its bet is still open, and
	 * whether the wakee has run.  Only an open bet asks the second question.
	 * The undo counter cannot say it: a defect that leaves the bet without
	 * undoing it counts nothing either, and read as "no bet" it said NOT
	 * ASKED of the very wakee it held (777-wakee-left-behind).  And the high
	 * thread cannot read it: by the time it runs, a wakee the undo sent
	 * elsewhere may have run already.
	 */
	mp_disable_preemption();
	bet_open = self->handoff_wakee == wakee;
	ran_first = wakee_test_wakee_ran;
	thread_wakeup((event_t) &wakee_test_high_event);
	mp_enable_preemption();
	assert_wait((event_t) &wakee_test_done_event, FALSE);
	if (wakee_test_high_done)
		clear_wait(self, THREAD_AWAKENED, FALSE);
	thread_block();

	(void) wakee_test_wait(&wakee_test_high_done, hz);
	(void) wakee_test_wait(&wakee_test_wakee_ran, hz);
	(void) wakee_test_wait(&wakee_test_other_ran, hz);
	thread_set_own_priority(was_pri);
	thread_bind(self, PROCESSOR_NULL);

	sched_rpc_handoff_undone(undone);
	left = undone[URMACH_HANDOFF_UNDO_LEFT] - left;

	if (took_first != THREAD_NULL)
		printf("wakee_test: WRONG — a wakeup of another thread took "
		       "the hand-off meant for the wakee (#777)\n");
	else if (took_named != wakee)
		printf("wakee_test: WRONG — the thread named was not handed "
		       "off, queued thread %p (#777)\n", took_named);
	else if (!wakee_test_high_done || !wakee_test_wakee_ran ||
		 !wakee_test_other_ran)
		printf("wakee_test: WRONG — a thread never ran: the wakee %d, "
		       "the other %d, the high one %d (#777)\n",
		       wakee_test_wakee_ran, wakee_test_other_ran,
		       wakee_test_high_done);
	else if (wakee_test_left_here)
		/* #1189: whoever took it out of there, and however late. */
		printf("wakee_test: WRONG — the wakee waited behind a thread "
		       "of higher priority on processor %d, on a queue no other "
		       "processor reads, where that thread found it as it took "
		       "the processor; it ran on processor %d after %llu TSC "
		       "ticks (#777, #1189)\n", me, wakee_test_wakee_on,
		       (unsigned long long) wakee_test_high_ticks);
	else if (wakee_test_high_held)
		/* #1015: held is held, whatever the bet or the counter say. */
		printf("wakee_test: WRONG — the wakee did not run in the %u s "
		       "a thread of higher priority held processor %d, and was "
		       "not on that processor's queue as it began (#777)\n",
		       WAKEE_TEST_HELD_S, me);
	else if (!bet_open && ran_first)
		/*
		 * #954: the bet was won before this thread left, the wakee
		 * having run, here, and the high thread never stood in its
		 * way: the second question was not asked, and a PASS would say
		 * it had been.
		 */
		printf("wakee_test: NOT ASKED — the wakee ran on processor %d "
		       "before its waker left it, so there was no bet to settle "
		       "when it did; the hand-off itself was taken (#954)\n",
		       wakee_test_wakee_on);
	else if (!bet_open)
		/* #1015: settled before it left, by an undo elsewhere. */
		printf("wakee_test: NOT ASKED — the bet was undone before its "
		       "waker left processor %d, so there was none to settle when "
		       "it did; the wakee ran on processor %d; the hand-off "
		       "itself was taken (#954, #1015)\n", me,
		       wakee_test_wakee_on);
	else
		printf("wakee_test: PASS — the other wakeup went the ordinary "
		       "way, the wakee named was queued on processor %d, and when "
		       "another thread took that processor it ran on processor %d "
		       "after %llu TSC ticks; %lu undone as the waker left (#777)\n",
		       me, wakee_test_wakee_on,
		       (unsigned long long) wakee_test_high_ticks, left);
}
