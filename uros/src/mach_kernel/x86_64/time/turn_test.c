/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * turn_test.c — a timesharing thread that is ready gets the processor (#1189)
 *
 * On 24/12/2026 a machine with one processor stopped for good, its clock
 * ticking: a thread that never leaves ring 3 kept the processor, and one as
 * good as it, which held a lock everybody waited for, stayed on the run queue.
 * Two things give such a thread its turn, and neither did.
 *
 * [1] THE SLICE.  H and V, equals, at the worst priority a timesharing thread
 *     has, where usage no longer tells them apart; H runs.  W, better than
 *     both, sleeps and wakes TURN_W_WAKES times a slice.  H was put back at the
 *     head of its queue each time with a whole new slice, so V never ran.  It
 *     must run when H has had one, whatever the wakeups in it: H adds up the
 *     time that it sees go by while it runs, so a host that keeps the processor
 *     away adds none, and V has two slices of it.  It is asked again, up to
 *     TURN_TRIES times, where W did not come twice while V waited.
 * [2] THE AGEING.  sched_thread brings the priority of a thread that waits too
 *     long up to date, every two seconds.  It took two mutexes on the way, and
 *     whoever holds a mutex may be the thread that waits.  K holds one and then
 *     the other, and a beat, B's, must come to its end each time and never be
 *     seen asleep before it.
 * [3] WHOM IT REACHES.  A thread that has waited five seconds on the queue of a
 *     processor of its own, not the master's where there is another: a scan
 *     must bring it up to date.  It is queued behind H, and its stamp is set
 *     back, not waited for.  It is asked again where H's slice was over by the
 *     time that V was ready, which then runs at once (#1027).
 * [4] THE USAGE.  G spins with a processor to itself and a load of twenty
 *     threads there: its usage goes past 32 bits, at a tick or when a second
 *     ages it, and must stop at the most they hold.  It wrapped, and G had the
 *     priority of a thread that hardly runs.  The load is written for the
 *     time of the arm, the set's lock held so that nobody works it out again.
 * [5] THE LEVEL.  P and Q give the processor to each other over and over, and
 *     V, a level of priority worse, is ready: it must run when each of them has
 *     used a level, and is no better than it any more.  What a thread uses came
 *     into its priority when its slice ended, and one that gives way has a
 *     whole one each time; at a second's end; or when it made four levels: V
 *     waited for eight, in all.  A round in which a second ends is asked again,
 *     and the load is written as in [4] (#1195).
 *
 * The threads are bound to one processor: with several the turn between two
 * threads on it is asked, and on one it is this thread's too, which sleeps.
 */

#include <kern/ast.h>			/* AST_QUANTUM */
#include <kern/cpu_time.h>		/* thread_read_times */
#include <kern/ipc_sched.h>		/* thread_will_wait_with_timeout */
#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched.h>			/* compute_mach_factor, SCHED_SCALE */
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/time_out.h>		/* timeout_ticks */

#include <cpu/bound_thread.h>
#include <cpu/regs.h>			/* cpu_pause */
#include <slice.h>			/* machine_slice_counts */
#include <time/tsc.h>
#include <time/turn_test.h>

#define	TURN_WAIT	1000		/* ticks: ten seconds, for what comes */
#define	TURN_W_WAKES	4		/* of W's, in a slice of H's */
#define	TURN_TRIES	10
#define	TURN_STEP_US	20		/* a longer one was another's */
#define	TURN_AGE	5		/* seconds [3]'s thread has waited */
#define	TURN_LOAD	20		/* threads runnable per processor, [4] */
#define	TURN_G_TICKS	250		/* [4]: two seconds' ends at least */
#define	TURN_P_LOAD	4		/* threads runnable per processor, [5] */
#define	TURN_P_US	100		/* P and Q give way this often */
#define	TURN_LATE	4		/* levels in all, where two are due */
#define	TURN_ROUNDS	4		/* and one round in time is enough */

/* [5]: a level of priority, in microseconds of use at that load. */
#define	TURN_LEVEL_US	((1U << (PRI_SHIFT + SCHED_SHIFT)) / \
			 (TURN_P_LOAD * SCHED_SCALE))

#define	TURN_H	0
#define	TURN_V	1
#define	TURN_W	2
#define	TURN_K	3
#define	TURN_B	4
#define	TURN_G	5
#define	TURN_P	6
#define	TURN_Q	7
#define	TURN_N	8

extern void		do_thread_scan(void);
extern int		run_queue_enqueue(run_queue_t, thread_t, boolean_t);

static processor_t	turn_on;		/* where H, V and W run */
static int		turn_event[TURN_N];	/* each parks on its own */
static volatile int	turn_parked[TURN_N];
static volatile int	turn_gone[TURN_N];
static volatile int	turn_stop;		/* H and W leave */
static volatile int	turn_h_runs;
static volatile uint64_t turn_h_ran;		/* TSC counts, H running */
static volatile int	turn_w_woke;
static volatile uint64_t turn_v_ran;		/* the TSC when V first ran */
static volatile int	turn_k_set;		/* K's mutex: the set's, or theirs all */
static volatile int	turn_k_holds, turn_k_release;
static volatile int	turn_b_begun, turn_b_done;
static volatile int	turn_g_done, turn_g_best;	/* the best priority G had */
static volatile unsigned turn_g_most;		/* and the most its usage was */
static thread_t		turn_v_thread, turn_b_thread;
static thread_t		turn_pair_thread[2];	/* P and Q */
static volatile uint64_t turn_used[2];		/* us of each, as V waited */
static volatile unsigned turn_v_tick;		/* sched_tick when V ran */
static int		turn_wrong, turn_unasked;

static void
turn_park(int me)
{
	assert_wait((event_t) &turn_event[me], FALSE);
	turn_parked[me] = 1;
	thread_block();
}

/* Bound where the test runs its threads, at the priority given, and parked. */
static void
turn_sit(int me, int pri)
{
	thread_bind(current_thread(), turn_on);
	thread_block();	/* runs next where it is bound */
	thread_set_own_priority(pri);
	turn_park(me);
}

static void
turn_leave(int me)
{
	turn_gone[me] = 1;
	thread_terminate_self();
}

static void
turn_h(void)
{
	uint64_t	last, now;

	turn_sit(TURN_H, LPRI);
	last = rdtsc();
	while (!turn_stop) {
		turn_h_runs = 1;
		now = rdtsc();
		if (now - last < machine_slice_counts(TURN_STEP_US))
			turn_h_ran += now - last;
		last = now;
		cpu_pause();
	}
	turn_leave(TURN_H);
}

static void
turn_v(void)
{
	turn_v_thread = current_thread();
	turn_sit(TURN_V, LPRI);
	turn_v_ran = rdtsc();
	turn_leave(TURN_V);
}

static void
turn_w(void)
{
	turn_sit(TURN_W, BASEPRI_SYSTEM);
	while (!turn_stop) {
		assert_wait((event_t) &turn_event[TURN_W], FALSE);
		thread_set_timeout_ns(sched_slice_us * 1000ULL / TURN_W_WAKES);
		thread_block();
		turn_w_woke++;
	}
	turn_leave(TURN_W);
}

/* [2]: a mutex sched_thread's beat meets, held until told. */
static void
turn_k(void)
{
	turn_park(TURN_K);
	mutex_lock(turn_k_set ? &default_pset.lock : &all_psets_lock);
	turn_k_holds = 1;
	while (!turn_k_release)
		mutex_pause();
	mutex_unlock(turn_k_set ? &default_pset.lock : &all_psets_lock);
	turn_leave(TURN_K);
}

/* [2]: a beat of sched_thread's. */
static void
turn_b(void)
{
	turn_b_thread = current_thread();
	turn_park(TURN_B);
	turn_b_begun = 1;
	compute_mach_factor();
	do_thread_scan();
	turn_b_done = 1;
	turn_leave(TURN_B);
}

static boolean_t
turn_wait(volatile int *v, natural_t ticks)
{
	natural_t	t0 = timeout_ticks;

	while (*v == 0) {
		if (timeout_ticks - t0 >= ticks)
			return FALSE;
		mutex_pause();
	}
	return TRUE;
}

static void
turn_go(int me)
{
	thread_wakeup((event_t) &turn_event[me]);
}

/* An arm that is over early: whoever parked for it is sent home. */
static void
turn_send_home(void)
{
	int	i;

	turn_stop = turn_k_release = 1;
	for (i = 0; i < TURN_N; i++)
		turn_go(i);
}

/* One that cannot be asked, which is said. */
static void
turn_not_asked(int arm, const char *why)
{
	turn_unasked++;
	printf("turn_test: [%d] NOT ASKED — %s (#1189)\n", arm, why);
	turn_send_home();
}

/*
 * A thread of an arm's, parked on this test's processor.  One that never ran
 * there is WRONG (#1122), and the arm is over.
 */
static boolean_t
turn_make(int me, void (*fn)(void))
{
	static const char *const names[TURN_N] = {
		"H", "V", "W", "K", "B", "G", "P", "Q"
	};

	turn_parked[me] = turn_gone[me] = 0;
	if (kernel_thread(kernel_task, fn, (char *) 0) != THREAD_NULL &&
	    bound_thread_ran("turn_test", names[me],
			     me == TURN_K || me == TURN_B ? -1 :
			     turn_on->slot_num, &turn_parked[me]))
		return TRUE;
	turn_wrong++;
	turn_send_home();
	return FALSE;
}

/* [1] */
static void
turn_equals(void)
{
	uint64_t	two = 2 * machine_slice_counts(sched_slice_us);
	uint64_t	t0 = 0, ran = 0;
	natural_t	from;
	unsigned	us = machine_slice_counts(1), try;
	int		woke = 0;

	turn_stop = turn_h_runs = turn_w_woke = 0;
	if (!turn_make(TURN_H, turn_h) || !turn_make(TURN_W, turn_w))
		return;
	turn_go(TURN_H);
	turn_go(TURN_W);
	if (!turn_wait(&turn_h_runs, TURN_WAIT)) {
		turn_not_asked(1, "H never ran");
		return;
	}
	from = timeout_ticks;
	while (turn_w_woke < 2 && timeout_ticks - from < TURN_WAIT)
		mutex_pause();
	for (try = 0; try < TURN_TRIES && woke < 2; try++) {
		turn_v_ran = 0;
		if (!turn_make(TURN_V, turn_v))
			return;
		woke = turn_w_woke;
		ran = turn_h_ran;
		t0 = rdtsc();
		turn_go(TURN_V);
		from = timeout_ticks;
		while (turn_v_ran == 0 && turn_h_ran - ran < two &&
		       timeout_ticks - from < TURN_WAIT)
			mutex_pause();
		ran = turn_h_ran - ran;
		woke = turn_w_woke - woke;
		if (turn_v_ran == 0)
			break;
		(void) turn_wait(&turn_gone[TURN_V], TURN_WAIT);
	}
	if (woke < 2) {
		turn_not_asked(1, "W did not preempt H twice while V waited");
		return;
	}
	if (turn_v_ran == 0 && ran < two) {
		turn_not_asked(1, "H did not have two slices in ten seconds");
		return;
	}
	turn_stop = 1;
	if (turn_v_ran == 0) {
		turn_wrong++;
		printf("turn_test: [1] V, as good as H, did not run while H "
		       "had %llu us, preempted %d times: a slice is of %u -- "
		       "WRONG (#1189)\n", (unsigned long long) (ran / us),
		       woke, sched_slice_us);
	} else
		printf("turn_test: [1] V, as good as H, ran %llu us after it "
		       "was ready, H having had %llu and been preempted %d "
		       "times: a slice is of %u, asked %u time(s) (#1189)\n",
		       (unsigned long long) ((turn_v_ran - t0) / us),
		       (unsigned long long) (ran / us), woke, sched_slice_us,
		       try);
	(void) turn_wait(&turn_gone[TURN_H], TURN_WAIT);
	(void) turn_wait(&turn_gone[TURN_V], TURN_WAIT);
	(void) turn_wait(&turn_gone[TURN_W], TURN_WAIT);
}

/* [2] */
static void
turn_beat(int set)
{
	const char	*what = set ? "the default set's lock" :
				      "all_psets_lock";
	natural_t	from;
	int		slept = 0;

	turn_k_set = set;
	turn_k_holds = turn_k_release = turn_b_begun = turn_b_done = 0;
	if (!turn_make(TURN_K, turn_k) || !turn_make(TURN_B, turn_b))
		return;
	turn_go(TURN_K);
	if (!turn_wait(&turn_k_holds, TURN_WAIT)) {
		turn_not_asked(2, "K did not have the mutex in ten seconds");
		return;
	}
	turn_go(TURN_B);
	for (from = timeout_ticks; timeout_ticks - from < TURN_WAIT; ) {
		/* Asleep, and not at its end yet: in the beat. */
		slept = turn_b_begun &&
			(*(volatile int *) &turn_b_thread->state & TH_WAIT) &&
			!turn_b_done;
		if (slept || turn_b_done)
			break;
		mutex_pause();
	}
	if (!slept && !turn_b_done) {
		turn_not_asked(2, "B had no processor in ten seconds");
		return;
	}
	turn_k_release = 1;
	if (slept) {
		turn_wrong++;
		printf("turn_test: [2] a beat of sched_thread's sleeps on a "
		       "mutex, %s held by another thread -- WRONG (#1189)\n",
		       what);
	} else
		printf("turn_test: [2] a beat of sched_thread's came to its end "
		       "with %s held by another thread (#1189)\n", what);
	(void) turn_wait(&turn_gone[TURN_K], TURN_WAIT);
	(void) turn_wait(&turn_gone[TURN_B], TURN_WAIT);
}

/* [3]: a round of it, 0 where V was on no queue of its processor's own. */
static int
turn_scan_once(void)
{
	thread_t	v;
	run_queue_t	was;
	int		before, after, stamp;
	spl_t		s;

	turn_stop = turn_h_runs = 0;
	turn_v_ran = 0;
	if (!turn_make(TURN_H, turn_h) || !turn_make(TURN_V, turn_v))
		return 1;
	v = turn_v_thread;
	turn_go(TURN_H);
	(void) turn_wait(&turn_h_runs, TURN_WAIT);

	/*
	 * V, ready, on the queue of its processor, behind H or behind this
	 * thread; and there for five seconds, by its stamp, with the usage that
	 * put it at the worst priority.  Its base is this thread's.
	 */
	turn_go(TURN_V);
	s = splsched();
	thread_lock(v);
	was = v->runq;
	(void) rem_runq(v);
	v->priority = BASEPRI_SYSTEM;
	v->sched_usage = (unsigned) (LPRI - BASEPRI_SYSTEM)
				<< (PRI_SHIFT + SCHED_SHIFT);
	v->sched_stamp = sched_tick;
	v->sched_pri = before = LPRI;
	if (was != RUN_QUEUE_NULL)
		(void) run_queue_enqueue(was, v, TAIL_Q);
	v->sched_stamp = sched_tick - TURN_AGE;
	thread_unlock(v);

	do_thread_scan();

	thread_lock(v);
	after = v->sched_pri;
	stamp = sched_tick - v->sched_stamp;
	thread_unlock(v);
	splx(s);

	turn_stop = 1;
	(void) turn_wait(&turn_gone[TURN_H], TURN_WAIT);
	(void) turn_wait(&turn_gone[TURN_V], TURN_WAIT);
	if (was != &turn_on->runq)
		return 0;
	if (stamp > 1 || after >= before) {
		turn_wrong++;
		printf("turn_test: [3] a thread %d seconds on processor %d's own "
		       "queue, a scan done: its priority is %d, and it was %d, "
		       "%d seconds behind -- WRONG (#1189)\n", TURN_AGE,
		       turn_on->slot_num, after, before, stamp);
	} else
		printf("turn_test: [3] a thread %d seconds on processor %d's own "
		       "queue, a scan done: its priority went from %d to %d "
		       "(#1189)\n", TURN_AGE, turn_on->slot_num, before, after);
	return 1;
}

static void
turn_scan(void)
{
	int	try;

	for (try = 0; try < TURN_TRIES; try++)
		if (turn_scan_once())
			return;
	turn_not_asked(3, "V was not on its processor's own queue");
}

/* [4]: spins, and says the best priority its usage gave it meanwhile. */
static void
turn_g(void)
{
	thread_t	self = current_thread();
	natural_t	t0;
	unsigned	usage;
	int		pri;
	spl_t		s;

	turn_sit(TURN_G, BASEPRI_USER);		/* its usage makes the rest */
	s = splsched();
	thread_lock(self);
	self->sched_usage = 0xf0000000U;	/* ten ticks from the most */
	compute_my_priority(self);
	thread_unlock(self);
	splx(s);
	for (t0 = timeout_ticks; timeout_ticks - t0 < TURN_G_TICKS; ) {
		usage = *(volatile unsigned *) &self->sched_usage;
		pri = *(volatile int *) &self->sched_pri;
		if (usage > turn_g_most)
			turn_g_most = usage;
		if (pri < turn_g_best)
			turn_g_best = pri;
		cpu_pause();
	}
	turn_g_done = 1;
	turn_leave(TURN_G);
}

static void
turn_usage(void)
{
	long		load;
	boolean_t	done;

	turn_g_done = 0;
	turn_g_best = LPRI;
	turn_g_most = 0;
	if (!turn_make(TURN_G, turn_g))
		return;
	pset_lock(&default_pset);
	load = default_pset.sched_load;
	default_pset.sched_load = TURN_LOAD * SCHED_SCALE;
	turn_go(TURN_G);
	done = turn_wait(&turn_g_done, TURN_G_TICKS * 8);
	default_pset.sched_load = load;
	pset_unlock(&default_pset);
	(void) turn_wait(&turn_gone[TURN_G], TURN_WAIT);

	if (!done || turn_g_most < 0xf8000000U)
		turn_not_asked(4, done ? "the ticks hardly found G" :
			       "G did not end");
	else if (turn_g_best < LPRI) {
		turn_wrong++;
		printf("turn_test: [4] a thread alone on a processor, %d runnable "
		       "there, came to priority %d, where its usage makes it the "
		       "worst, %d -- WRONG (#1189)\n", TURN_LOAD, turn_g_best,
		       LPRI);
	} else
		printf("turn_test: [4] a thread alone on a processor, %d runnable "
		       "there, kept the worst priority, %d, its usage up to %u "
		       "(#1189)\n", TURN_LOAD, LPRI, turn_g_most);
}

/* [5]: the processor time a thread has had, in microseconds. */
static uint64_t
turn_time(thread_t thread)
{
	time_value_t	user, system;
	spl_t		s = splsched();

	thread_lock(thread);
	thread_read_times(thread, &user, &system);
	thread_unlock(thread);
	splx(s);
	return (uint64_t) (user.seconds + system.seconds) * 1000000 +
	       user.microseconds + system.microseconds;
}

/* [5]: P and Q, which start with no use and give way to each other. */
static void
turn_pair(int i)
{
	thread_t	self = current_thread();
	uint64_t	t0, turn = tsc_hz() / 1000000 * TURN_P_US;
	spl_t		s;

	turn_pair_thread[i] = self;
	turn_sit(TURN_P + i, BASEPRI_USER);
	turn_used[i] = turn_time(self);
	s = splsched();
	thread_lock(self);
	thread_timer_delta(self);
	self->sched_usage = self->sched_delta = 0;
	compute_my_priority(self);
	thread_unlock(self);
	splx(s);
	while (!turn_stop) {
		for (t0 = rdtsc(); rdtsc() - t0 < turn; )
			cpu_pause();
		thread_block_reason(NOT_AT_SAFE_POINT, AST_QUANTUM);
	}
	turn_leave(TURN_P + i);
}

static void
turn_p(void)
{
	turn_pair(0);
}

static void
turn_q(void)
{
	turn_pair(1);
}

/* [5]: V, a level worse than they are. */
static void
turn_worse(void)
{
	int	i;

	turn_sit(TURN_V, BASEPRI_USER + 1);
	for (i = 0; i < 2; i++)
		turn_used[i] = turn_time(turn_pair_thread[i]) - turn_used[i];
	turn_v_tick = sched_tick;
	turn_v_ran = rdtsc();
	turn_leave(TURN_V);
}

static void
turn_level(void)
{
	uint64_t	t0, used[2] = { 0, 0 }, hz = tsc_hz();
	unsigned	tick, ms = 0;
	natural_t	from;
	long		load;
	boolean_t	ran, late = FALSE, in_time = FALSE;
	int		round;
	spl_t		s;

	for (round = 0; round < TURN_ROUNDS && !in_time; round++) {
		turn_stop = 0;
		turn_v_ran = turn_used[0] = turn_used[1] = 0;
		if (hz == 0) {
			turn_not_asked(5, "no TSC rate to time a turn by");
			return;
		}
		if (!turn_make(TURN_P, turn_p) || !turn_make(TURN_Q, turn_q) ||
		    !turn_make(TURN_V, turn_worse))
			return;
		pset_lock(&default_pset);
		load = default_pset.sched_load;
		default_pset.sched_load = TURN_P_LOAD * SCHED_SCALE;
		tick = sched_tick;		/* begin where a second does */
		for (from = timeout_ticks; sched_tick == tick &&
		     timeout_ticks - from < TURN_WAIT; )
			mutex_pause();
		s = splsched();			/* ready all three, then run */
		tick = sched_tick;
		turn_go(TURN_P);
		turn_go(TURN_Q);
		turn_go(TURN_V);
		t0 = rdtsc();
		splx(s);
		ran = turn_wait(&turn_gone[TURN_V], TURN_WAIT);
		turn_stop = 1;
		default_pset.sched_load = load;
		pset_unlock(&default_pset);
		(void) turn_wait(&turn_gone[TURN_P], TURN_WAIT);
		(void) turn_wait(&turn_gone[TURN_Q], TURN_WAIT);
		(void) turn_wait(&turn_gone[TURN_V], TURN_WAIT);
		if (!ran) {
			turn_wrong++;
			printf("turn_test: [5] V, a level worse than two "
			       "threads that give each other the processor, did "
			       "not run in ten seconds -- WRONG (#1195)\n");
			return;
		}
		in_time = turn_used[0] + turn_used[1] <
			  TURN_LATE * TURN_LEVEL_US;
		if (in_time && (turn_v_tick != tick ||
				turn_used[0] < TURN_LEVEL_US ||
				turn_used[1] < TURN_LEVEL_US)) {
			in_time = FALSE;	/* and not by their use */
			continue;
		}
		if (in_time || !late ||
		    turn_used[0] + turn_used[1] < used[0] + used[1]) {
			used[0] = turn_used[0];
			used[1] = turn_used[1];
			ms = (unsigned) ((turn_v_ran - t0) * 1000 / hz);
		}
		late = !in_time;
	}
	if (!in_time && !late) {
		turn_not_asked(5, "a second ended in every round");
		return;
	}
	used[0] = used[0] * 100 / TURN_LEVEL_US;
	used[1] = used[1] * 100 / TURN_LEVEL_US;
	if (late)
		turn_wrong++;
	printf("turn_test: [5] V, a level worse than two threads that give each "
	       "other the processor, ran when they had used %u.%02u and %u.%02u "
	       "levels, %u ms after it was ready%s (#1195)\n",
	       (unsigned) used[0] / 100, (unsigned) used[0] % 100,
	       (unsigned) used[1] / 100, (unsigned) used[1] % 100, ms,
	       late ? ", where one each is due -- WRONG" : "");
}

void
turn_test(void)
{
	int	i;

	/* The last processor there is: the master where it is the only one. */
	turn_on = master_processor;
	for (i = 0; i < NCPUS; i++) {
		processor_t	p = cpu_to_processor(i);

		if (p != PROCESSOR_NULL && p->state != PROCESSOR_OFF_LINE)
			turn_on = p;
	}
	turn_wrong = turn_unasked = 0;
	printf("turn_test: starting on processor %d (#1189)\n",
	       turn_on->slot_num);
	turn_equals();
	turn_beat(0);
	turn_beat(1);
	turn_scan();
	turn_usage();
	turn_level();
	printf("turn_test: %s (#1189)\n", turn_wrong ? "WRONG" :
	       turn_unasked ? "NOT ASKED, an arm or more" : "PASS");
}
