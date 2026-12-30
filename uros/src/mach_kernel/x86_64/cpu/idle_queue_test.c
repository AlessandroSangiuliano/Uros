/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -s: a thread put on the set's run queue while a processor goes idle is not
 * left there (#1026).
 *
 * thread_setrun() puts an unbound thread on the set's queue when the count of
 * the set's idle processors says none, and tells nobody.  A processor that goes
 * idle between the count's read and the queue has found the queue empty and is
 * not in the count that was read: it waits, with a thread to run on its queue,
 * and so did one that looked while a thread was off the queue to change its
 * priority.  The processor's next tick used to end that; an idle processor that
 * has no tick waits for whatever comes next.
 *
 * This thread, W, is bound to the master and never gives it up during a round.
 * Every other processor runs a spinner bound to it, so no processor is idle.  X
 * is bound to none and at the worst priority there is, so it takes the
 * processor of none of them.
 *
 *   [queue]	W wakes X, which goes on the set's queue; P's spinner blocks
 *		meanwhile, and P goes idle.
 *   [requeue]	X is on the set's queue already, and W gives it its priority
 *		again, as the end of a depression does (set_pri()); P goes idle
 *		meanwhile.
 *
 * What is asked is not how long X took, which a host that runs P late can make
 * anything, but how things stand when W's call is back: X on the set's queue
 * and P in its wait is a thread that nobody has been told of.  Half the rounds
 * so, or more, is WRONG.  How long X then took is said.
 *
 * P has to go idle in a window of some tens of nanoseconds.  With the widen,
 * idle_queue_probe() is called inside it and holds X there until P waits.
 * Without it P's spinner is let go just before the call, a little earlier each
 * round, and the line says that the window was not held.
 */

#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched.h>			/* BASEPRI_SYSTEM, LPRI */
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_swap.h>		/* thread_swappable */
#include <kern/time_out.h>		/* timeout_ticks */

#include <cpu/idle_queue_test.h>
#include <cpu/regs.h>			/* cpu_pause */
#include <power_save.h>			/* machine_idle_state */
#include <time/tsc.h>			/* rdtsc */

#define	IQ_ROUNDS	20	/* rounds of each half */
#define	IQ_WAIT		200	/* ticks: two seconds at 100 Hz */
#define	IQ_PATIENCE	3	/* ticks W spins for X before it sleeps */
#define	IQ_EARLIER	50	/* pauses more, each round, without the widen */
#define	IQ_HOLD_SPINS	(CPU_SPIN_BUDGET / 256)	/* as idle_wake_test's */

#define	IQ_QUEUE	0
#define	IQ_REQUEUE	1

/* One for each processor but the master. */
struct iq_spinner {
	int		event;
	volatile int	there;		/* it was started */
	volatile int	hold;		/* it spins while this says so */
	volatile int	busy;		/* it spins */
	volatile int	gone;
};
static struct iq_spinner	iq_spin[NCPUS];

static int			iq_cpu = -1;		/* P */
static int			iq_x_event;
static thread_t volatile	iq_x;
static volatile int		iq_x_ran;
static volatile int		iq_x_gone;
static volatile int		iq_stop;

/* The probe: armed for one thread, once. */
static thread_t volatile	iq_probe_thread = THREAD_NULL;
static volatile int		iq_probe_fired;
static volatile int		iq_probe_waited;	/* P waited meanwhile */

static int
iq_p_waits(void)
{
	uint32_t	s = machine_idle_state(iq_cpu);

	return s == MACHINE_IDLE_MWAIT || s == MACHINE_IDLE_HALTED;
}

void
idle_queue_probe(thread_t th)
{
	uint64_t	n;

	if (th == THREAD_NULL || th != iq_probe_thread)
		return;
	iq_probe_thread = THREAD_NULL;
	iq_spin[iq_cpu].hold = 0;
	for (n = 0; n < IQ_HOLD_SPINS && !iq_probe_waited; n++) {
		cpu_pause();
		iq_probe_waited = iq_p_waits();
	}
	iq_probe_fired = 1;
}

/* Bound to its processor before it ran. */
static void
iq_spinner_main(void)
{
	struct iq_spinner	*me = &iq_spin[cpu_number()];

	while (!iq_stop) {
		assert_wait((event_t) &me->event, FALSE);
		if (me->hold || iq_stop)
			clear_wait(current_thread(), THREAD_AWAKENED, FALSE);
		thread_block();
		me->busy = 1;
		while (me->hold)
			cpu_pause();
		me->busy = 0;
	}
	me->gone = 1;
	thread_terminate_self();
}

static void
iq_x_main(void)
{
	iq_x = current_thread();
	while (!iq_stop) {
		assert_wait((event_t) &iq_x_event, FALSE);
		if (iq_stop)
			clear_wait(current_thread(), THREAD_AWAKENED, FALSE);
		thread_block();
		iq_x_ran = 1;
	}
	iq_x_gone = 1;
	thread_terminate_self();
}

static boolean_t
iq_start(void (*fn)(void), int priority, processor_t processor)
{
	thread_t	th;

	if (thread_create_at(kernel_task, &th, fn) != KERN_SUCCESS)
		return FALSE;
	thread_swappable(th, FALSE);
	kernel_thread_start(th, priority, processor);
	return TRUE;
}

static boolean_t
iq_wait_flag(volatile int *v)
{
	natural_t	t0 = timeout_ticks;

	while (*v == 0) {
		if (timeout_ticks - t0 >= IQ_WAIT)
			return FALSE;
		mutex_pause();
	}
	return TRUE;
}

/*
 * X is off its processor, and then every one but the master spins: NULL, or
 * which of the two did not come about.  In that order, since P is the only
 * processor there is for X with two, and a spinner on it, which is better than
 * X, keeps X from getting as far as its wait.
 */
static const char *
iq_all_busy(void)
{
	natural_t	t0 = timeout_ticks;
	thread_t	x;
	int		i;

	while ((x = iq_x) == THREAD_NULL ||
	       (x->state & (TH_WAIT | TH_RUN)) != TH_WAIT) {
		if (timeout_ticks - t0 >= IQ_WAIT)
			return "X did not block";
		cpu_pause();
	}
	for (i = 0; i < NCPUS; i++)
		if (iq_spin[i].there) {
			iq_spin[i].hold = 1;
			thread_wakeup((event_t) &iq_spin[i].event);
		}
	for (i = 0; i < NCPUS; i++)
		while (iq_spin[i].there && !iq_spin[i].busy) {
			if (timeout_ticks - t0 >= IQ_WAIT)
				return "a spinner did not start";
			cpu_pause();
		}
	return NULL;
}

/* The master's TSC over ten of its ticks: tsc_hz() can be zero. */
static uint64_t
iq_measure_tick(void)
{
	natural_t	t0 = timeout_ticks;
	uint64_t	a;

	while (timeout_ticks == t0)
		cpu_pause();
	a = rdtsc();
	t0 = timeout_ticks;
	while (timeout_ticks - t0 < 10)
		cpu_pause();
	return (rdtsc() - a) / 10;
}

struct iq_tally {
	unsigned	asked;		/* P let go in the window, or at it */
	unsigned	waited;		/* ... and seen to wait inside it */
	unsigned	left;		/* X on the queue, P waiting, W back */
	uint64_t	longest;	/* X's longest way to run, TSC */
};

/*
 * One round.  `held' is whether this kernel has the widen's call sites, which
 * the first round finds out: P's spinner is still there after the call when
 * nothing let it go.
 */
static const char *
iq_round(int half, int *held, unsigned round, struct iq_tally *t,
	 uint64_t tick_tsc)
{
	run_queue_t	rq = &default_pset.runq;
	thread_t	x;
	const char	*stopped;
	unsigned	n;
	uint64_t	t0;
	spl_t		s;

	stopped = iq_all_busy();
	if (stopped != NULL)
		return stopped;
	x = iq_x;
	iq_x_ran = 0;
	iq_probe_fired = 0;
	iq_probe_waited = 0;

	if (half == IQ_REQUEUE)
		thread_wakeup((event_t) &iq_x_event);
	iq_probe_thread = x;
	if (!*held) {
		iq_spin[iq_cpu].hold = 0;
		for (n = 0; n < round * IQ_EARLIER; n++)
			cpu_pause();
	}
	if (half == IQ_REQUEUE) {
		s = splsched();
		thread_lock(x);
		compute_priority(x, FALSE);
		thread_unlock(x);
		splx(s);
	} else
		thread_wakeup((event_t) &iq_x_event);

	if (x->runq == rq && iq_p_waits())
		t->left++;
	t0 = rdtsc();
	iq_probe_thread = THREAD_NULL;
	if (iq_probe_fired || !*held)
		t->asked++;
	if (iq_probe_waited)
		t->waited++;
	if (*held && !iq_probe_fired)
		*held = 0;
	iq_spin[iq_cpu].hold = 0;

	while (!iq_x_ran && rdtsc() - t0 < IQ_PATIENCE * tick_tsc)
		cpu_pause();
	if (!iq_x_ran && !iq_wait_flag(&iq_x_ran))
		return "X, woken, did not run";
	if (rdtsc() - t0 > t->longest)
		t->longest = rdtsc() - t0;
	return NULL;
}

static void
iq_half(int half, int *held, uint64_t tick_tsc)
{
	static const char *const	name[] = { "queue", "requeue" };
	struct iq_tally			t = { 0 };
	const char			*stopped = NULL;
	unsigned			round;
	unsigned long			us;

	for (round = 0; round < IQ_ROUNDS && stopped == NULL; round++)
		stopped = iq_round(half, held, round, &t, tick_tsc);
	us = (unsigned long) (t.longest * (1000000 / hz) / tick_tsc);

	if (stopped != NULL)
		printf("idle_queue_test: [%s] WRONG — %s within %u ticks, at "
		       "round %u of %u (#1026)\n", name[half], stopped, IQ_WAIT,
		       round, IQ_ROUNDS);
	else if (t.left * 2 >= t.asked)
		printf("idle_queue_test: [%s] WRONG — X was left on the set's "
		       "run queue in %u of %u rounds, processor %d waiting and "
		       "not told of it; it ran up to %lu us later (#1026)\n",
		       name[half], t.left, t.asked, iq_cpu, us);
	else
		printf("idle_queue_test: [%s] PASS — X was not left on the "
		       "set's run queue with processor %d waiting in %u of %u "
		       "rounds, and ran within %lu us; the window was %s "
		       "(#1026)\n",
		       name[half], iq_cpu, t.asked - t.left, t.asked, us,
		       !*held ? "not held" : t.waited != 0 ?
		       "held until it waited" : "held, and it did not wait");
}

void
idle_queue_test(void)
{
	thread_t	self = current_thread();
	int		i, ncpu = 0, started = 1, held = 1;
	uint64_t	tick_tsc;

	iq_cpu = -1;
	for (i = 0; i < NCPUS; i++) {
		processor_t p = cpu_to_processor(i);

		if (p == PROCESSOR_NULL || p->state == PROCESSOR_OFF_LINE)
			continue;
		ncpu++;
		if (i != master_cpu)
			iq_cpu = i;
	}
	if (ncpu < 2 || iq_cpu < 0) {
		printf("idle_queue_test: NOT ASKED — %d processor(s): the "
		       "thread has to be queued from another processor than "
		       "the one that goes idle (#1026)\n", ncpu);
		return;
	}
	thread_bind(self, master_processor);
	thread_block();
	tick_tsc = iq_measure_tick();
	printf("idle_queue_test: starting: %u rounds of [queue] and [requeue]: "
	       "%d processor(s) spin, X goes on the set's run queue from "
	       "processor %d, and processor %d goes idle meanwhile (#1026)\n",
	       IQ_ROUNDS, ncpu - 1, master_cpu, iq_cpu);

	for (i = 0; i < NCPUS && started; i++) {
		processor_t p = cpu_to_processor(i);

		if (i == master_cpu || p == PROCESSOR_NULL ||
		    p->state == PROCESSOR_OFF_LINE)
			continue;
		started = iq_start(iq_spinner_main, BASEPRI_SYSTEM, p);
		iq_spin[i].there = started;
	}
	if (started)
		started = iq_start(iq_x_main, LPRI, PROCESSOR_NULL);
	else
		iq_x_gone = 1;

	if (!started)
		printf("idle_queue_test: NOT ASKED — no memory for its threads "
		       "(#1026)\n");
	else {
		iq_half(IQ_QUEUE, &held, tick_tsc);
		iq_half(IQ_REQUEUE, &held, tick_tsc);
	}

	iq_stop = 1;
	for (i = 0; i < NCPUS; i++) {
		iq_spin[i].hold = 0;
		if (iq_spin[i].there)
			thread_wakeup((event_t) &iq_spin[i].event);
	}
	thread_wakeup((event_t) &iq_x_event);
	for (i = 0; i < NCPUS; i++)
		if (iq_spin[i].there)
			(void) iq_wait_flag(&iq_spin[i].gone);
	(void) iq_wait_flag(&iq_x_gone);
	thread_bind(self, PROCESSOR_NULL);
}
