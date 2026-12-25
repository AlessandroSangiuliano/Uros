/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -q: threads and tasks change processor set while threads end and begin
 * (#1073).
 *
 * A thread that has ended is in its set until its last reference goes, and a
 * thread may end, or begin, while its task is moved.  thread_assign(),
 * task_assign() and processor_set_destroy(), which any program may call on
 * sets and tasks of its own, meet both here:
 *
 *   [1] a thread that has ended is refused by thread_assign();
 *   [2] a set with such a thread in it is destroyed, and the thread is in the
 *	 default set after;
 *   [3] a task is moved, and the first of its threads to be moved ends as it is
 *	 stopped for it: the others are moved all the same;
 *   [4] a task and a thread are sent where they are already, and no lock of the
 *	 thread's is left held;
 *   [5] a thread is made in a task while the task is moved, the one that makes
 *	 it first, and [6] the one that moves the task first: both come back,
 *	 and the thread is in its task's set;
 *   [7] a set is destroyed while a thread of its, and [8] while a task of its,
 *	 is sent to another: both calls come back, and the thread or the task
 *	 is where it was sent;
 *   [9] a set in which a thread has ended goes once nobody has it: the thread
 *	 has given back its reference to it;
 *  [10] a set is asked for its threads, and [11] destroyed, when the last
 *	 reference to one of them has gone and the thread is still on the set's
 *	 list: it is passed by, and the set goes after it;
 *  [12] a thread that is refused, since its task has ended, leaves nothing: the
 *	 task has the references it had.
 *
 * A call that may sleep for good is made by a thread of its own, and waited for
 * AS_WAIT ticks at most; after one that does not come back nothing more is
 * asked, since what it holds is held for good.  [5] to [8], [10] and [11] line
 * two calls up on the lock of a set: this thread holds it until it has seen both
 * asleep.
 *
 * It may spin for good as well, with interrupts masked, and its processor is
 * lost with the timers of the waits that began there.  So this thread stays on
 * the master processor, which counts the ticks, and the calls are made on
 * another, where there is one.
 *
 * A set made here has no processor.  What sleeps there stays asleep, so the
 * threads put in one wait for an event, or are bound to a processor.
 */

#include <kern/host.h>			/* realhost */
#include <kern/lock.h>			/* mutex_pause */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched.h>			/* BASEPRI_USER */
#include <kern/sched_prim.h>
#include <kern/spl.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_act.h>
#include <kern/thread_swap.h>		/* thread_swappable */
#include <kern/time_out.h>		/* timeout_ticks */

#include <mach/mach_host_server.h>	/* processor_set_*, *_assign */
#include <mach/mach_server.h>		/* thread_create, *_terminate */

#include <cpu/assign_test.h>
#include <cpu/regs.h>			/* cpu_pause */
#include <sync/mutex.h>			/* MUTEX_EVENT */

#define	AS_ARMS		12
#define	AS_WAIT		500		/* ticks: five seconds */

/* A call made by a thread of its own: it may never come back. */
struct as_call {
	void			(*make)(struct as_call *);
	thread_t		by;	/* who makes it: a reference of ours */
	volatile int		go, back;
	kern_return_t		kr;
	task_t			task;
	thread_act_t		act;
	processor_set_t		set;
	mach_msg_type_number_t	listed;
};

static struct as_call	as_one, as_two;
static processor_t	as_elsewhere;	/* where the calls are made */
static volatile int	as_end;		/* what as_waits() sleeps on */
static volatile int	as_seen;	/* as_ends_when_stopped() saw its stop */
static int		as_passed, as_wrong;

static void
as_makes(struct as_call *c)		{ c->kr = thread_create(c->task, &c->act); }

static void
as_moves_thread(struct as_call *c)	{ c->kr = thread_assign(c->act, c->set); }

static void
as_moves_task(struct as_call *c)	{ c->kr = task_assign(c->task, c->set, TRUE); }

static void
as_destroys(struct as_call *c)		{ c->kr = processor_set_destroy(c->set); }

static void
as_lets_go(struct as_call *c)		{ act_deallocate(c->act); }

/* What is listed here nobody frees: there is to be nothing. */
static void
as_lists(struct as_call *c)
{
	thread_array_t	list;

	c->kr = processor_set_threads(c->set, &list, &c->listed);
}

static void
as_caller(void)
{
	struct as_call	*c = (struct as_call *) current_thread()->ith_other;

	while (!c->go)
		mutex_pause();
	c->make(c);
	c->back = 1;
	thread_terminate_self();
}

static void
as_waits(void)
{
	assert_wait((event_t) &as_end, FALSE);
	while (!as_end) {
		thread_block((void (*)(void)) 0);
		assert_wait((event_t) &as_end, FALSE);
	}
	clear_wait(current_thread(), THREAD_AWAKENED, FALSE);
	thread_terminate_self();
}

/* Run until the stop of whoever is moving this thread, and end on it. */
static void
as_ends_when_stopped(void)
{
	volatile int	*state = &current_thread()->state;
	natural_t	t0 = timeout_ticks;

	while (!as_seen && timeout_ticks - t0 < AS_WAIT) {
		if (*state & TH_SUSP)
			as_seen = 1;
		cpu_pause();
	}
	thread_terminate_self();
}

/* A thread in `task', running, with a reference of ours to it. */
static thread_t
as_thread(task_t task, void (*body)(void), void *arg, int pri, processor_t on)
{
	thread_t	t;

	if (thread_create_at(task, &t, body) != KERN_SUCCESS)
		panic("assign_test: no thread");	/* as kernel_thread() */
	thread_swappable(t->top_act, FALSE);
	t->ith_other = arg;
	thread_reference(t);
	kernel_thread_start(t, pri, on);
	return t;
}

/* `c' is about to be made: it waits for c->go. */
static void
as_ready(struct as_call *c, void (*make)(struct as_call *), task_t task,
	 thread_act_t act, processor_set_t set)
{
	c->make = make;
	c->go = c->back = 0;
	c->listed = 0;
	c->kr = KERN_FAILURE;
	c->task = task;
	c->act = act;
	c->set = set;
	c->by = as_thread(kernel_task, as_caller, c, BASEPRI_SYSTEM,
			  as_elsewhere);
}

static boolean_t
as_back(struct as_call *c)
{
	natural_t	t0 = timeout_ticks;

	while (!c->back) {
		if (timeout_ticks - t0 >= AS_WAIT)
			return FALSE;
		mutex_pause();
	}
	thread_deallocate(c->by);
	return TRUE;
}

/* Make the call, and wait for it to come back. */
static boolean_t
as_call(struct as_call *c, void (*make)(struct as_call *), task_t task,
	thread_act_t act, processor_set_t set)
{
	as_ready(c, make, task, act, set);
	c->go = 1;
	return as_back(c);
}

/* Wait until who makes `c' sleeps on `e1' or on `e2'. */
static boolean_t
as_asleep(struct as_call *c, event_t e1, event_t e2)
{
	natural_t	t0 = timeout_ticks;
	event_t		on;
	spl_t		s;

	do {
		mutex_pause();
		s = splsched();
		thread_lock(c->by);
		on = (c->by->state & TH_WAIT) ? c->by->wait_event : NO_EVENT;
		thread_unlock(c->by);
		splx(s);
		if (on != NO_EVENT && (on == e1 || on == e2))
			return TRUE;
	} while (timeout_ticks - t0 < AS_WAIT);
	return FALSE;
}

/* Wait until `t' has ended, and the references left are the `ours' we have. */
static boolean_t
as_ended(thread_t t, long ours)
{
	natural_t	t0 = timeout_ticks;

	while (*(volatile long *) &t->ref_count != ours) {
		if (timeout_ticks - t0 >= AS_WAIT)
			return FALSE;
		mutex_pause();
	}
	return TRUE;
}

/* Has every call that came back let go of the locks of `t', which waits? */
static boolean_t
as_unlocked(thread_t t)
{
	if (!act_lock_try(t->top_act))
		return FALSE;
	act_unlock(t->top_act);
	if (!rpc_lock_try(t))
		return FALSE;
	rpc_unlock(t);
	return TRUE;
}

/* The threads in as_waits() end, wherever a processor runs them. */
static void
as_let_end(void)
{
	as_end = 1;
	thread_wakeup((event_t) &as_end);
}

/* A set of the test's own, with our reference to it. */
static processor_set_t
as_set(void)
{
	processor_set_t	set, name;

	if (processor_set_create(&realhost, &set, &name) != KERN_SUCCESS)
		panic("assign_test: no processor set");
	pset_deallocate(name);
	return set;
}

static task_t
as_task(void)
{
	task_t	task;

	if (task_create_local(kernel_task, FALSE, FALSE, &task) != KERN_SUCCESS)
		panic("assign_test: no task");
	return task;
}

/* One arm's verdict: `wrong' is what it found, NULL if nothing. */
static boolean_t
as_say(int arm, const char *wrong)
{
	if (wrong == (const char *) 0) {
		as_passed++;
		return TRUE;
	}
	as_wrong++;
	printf("assign_test: WRONG — [%d] %s (#1073)\n", arm, wrong);
	return FALSE;
}

static void
as_not_asked(int arm, const char *why)
{
	printf("assign_test: NOT ASKED — [%d] %s (#1073)\n", arm, why);
}

/* [1] and [2]: a thread that has ended, in a set of the test's. */
static boolean_t
as_ended_thread(void)
{
	processor_set_t	set = as_set();
	thread_act_t	act;
	thread_t	t;

	/* Bound, it runs to its end whatever its set has. */
	as_end = 0;
	t = as_thread(kernel_task, as_waits, (void *) 0, BASEPRI_SYSTEM,
		      master_processor);
	act = t->top_act;
	act_reference(act);
	if (!as_call(&as_one, as_moves_thread, TASK_NULL, act, set))
		return as_say(1, "thread_assign() of a thread that waits did "
				 "not come back");
	as_let_end();
	if (!as_ended(t, 2)) {
		as_not_asked(1, "a thread told to end did not");
		as_not_asked(2, "as [1]");
		return TRUE;
	}

	if (!as_call(&as_one, as_moves_thread, TASK_NULL, act, &default_pset))
		return as_say(1, "thread_assign() of a thread that has ended "
				 "did not come back");
	(void) as_say(1, as_one.kr != KERN_TERMINATED ?
			 "thread_assign() did not refuse a thread that has "
			 "ended" : t->processor_set != set ?
			 "thread_assign() refused a thread that has ended, and "
			 "moved it" : (const char *) 0);
	act_deallocate(act);

	if (!as_call(&as_one, as_destroys, TASK_NULL, THR_ACT_NULL, set))
		return as_say(2, "processor_set_destroy() of a set with a "
				 "thread that has ended did not come back");
	(void) as_say(2, as_one.kr != KERN_SUCCESS ?
			 "processor_set_destroy() refused a set with a thread "
			 "that has ended" : t->processor_set != &default_pset ?
			 "a set was destroyed, and a thread that has ended is "
			 "still in it" : (const char *) 0);
	thread_deallocate(t);
	pset_deallocate(set);
	return TRUE;
}

/* [3] and [4]: a task moved while a thread of its ends, and moved again. */
static boolean_t
as_moved_task(void)
{
	processor_set_t	set = as_set();
	task_t		task = as_task();
	thread_t	a, b, ends;
	const char	*left = "a thread sent to the set it is in has a lock "
				"left held by a call that came back";

	/* The last one made is the first of the task's to be moved. */
	as_end = as_seen = 0;
	a = as_thread(task, as_waits, (void *) 0, BASEPRI_SYSTEM,
		      PROCESSOR_NULL);
	b = as_thread(task, as_waits, (void *) 0, BASEPRI_SYSTEM,
		      PROCESSOR_NULL);
	ends = as_thread(task, as_ends_when_stopped, (void *) 0, BASEPRI_USER,
			 PROCESSOR_NULL);
	if (!as_call(&as_one, as_moves_task, task, THR_ACT_NULL, set))
		return as_say(3, "task_assign() did not come back: a thread of "
				 "the task's ended as it was moved");
	if (!as_seen)
		as_not_asked(3, "the thread that ends when it is stopped was "
				"not stopped as it ran");
	else
		(void) as_say(3, as_one.kr != KERN_SUCCESS ?
			 "task_assign() failed: a thread of the task's ended "
			 "as it was moved" : task->processor_set != set ||
			 a->processor_set != set || b->processor_set != set ?
			 "task_assign() left a thread behind: another ended as "
			 "it was moved" : (const char *) 0);
	thread_deallocate(ends);

	/* What is left held, nobody lets go of: nothing more is asked. */
	if (!as_call(&as_one, as_moves_task, task, THR_ACT_NULL, set))
		return as_say(4, "a task sent to the set it is in did not come "
				 "back");
	if (!as_unlocked(a) || !as_unlocked(b))
		return as_say(4, left);
	if (!as_call(&as_one, as_moves_thread, TASK_NULL, a->top_act, set))
		return as_say(4, "a thread sent to the set it is in did not "
				 "come back");
	if (!as_unlocked(a))
		return as_say(4, left);

	(void) processor_set_destroy(set);
	as_let_end();
	if (!as_say(4, !as_ended(a, 1) || !as_ended(b, 1) ?
		       "the threads of a task sent to a set do not run once the "
		       "set is destroyed" : (const char *) 0))
		return FALSE;
	thread_deallocate(a);
	thread_deallocate(b);
	pset_deallocate(set);
	(void) task_terminate(task);
	task_deallocate(task);
	return TRUE;
}

/*
 * [5] and [6]: a thread is made in a task that goes from `from' to `to'.  A
 * thread made where no processor is would never stop for a move, so the set of
 * the test's own is the one the thread must not be made in.
 */
static boolean_t
as_made_and_moved(int arm, processor_set_t set, boolean_t maker_first)
{
	processor_set_t	from = maker_first ? &default_pset : set;
	processor_set_t	to = maker_first ? set : &default_pset;
	struct as_call	*maker = &as_one, *mover = &as_two;
	struct as_call	*first = maker_first ? maker : mover;
	struct as_call	*second = maker_first ? mover : maker;
	task_t		task = as_task();
	processor_set_t	is;
	event_t		lock = MUTEX_EVENT(&from->lock);
	boolean_t	lined_up, back;

	(void) task_assign(task, from, FALSE);
	as_ready(maker, as_makes, task, THR_ACT_NULL, PROCESSOR_SET_NULL);
	as_ready(mover, as_moves_task, task, THR_ACT_NULL, to);

	pset_lock(from);
	first->go = 1;
	lined_up = as_asleep(first, lock, lock);
	second->go = 1;
	lined_up = as_asleep(second, lock, (event_t) &task->assign_active) &&
		   lined_up;
	pset_unlock(from);

	back = as_back(maker);
	if (!as_back(mover) || !back)
		return as_say(arm, maker_first ?
			"a thread is made in a task, and then the task is moved: "
			"one of the two did not come back" :
			"a task is moved, and then a thread is made in it: one "
			"of the two did not come back");
	if (maker->kr != KERN_SUCCESS || mover->kr != KERN_SUCCESS)
		return as_say(arm, "a thread could not be made in a task, or "
				   "the task not moved, with the two at once");

	is = maker->act->thread->processor_set;
	if (!lined_up)
		as_not_asked(arm, "the two calls were not seen asleep on the "
				  "set's lock");
	else
		(void) as_say(arm, task->processor_set != to ?
			"a task moved as a thread was made in it is not where "
			"it was sent" : is != to ?
			"a thread made in a task as it was moved is not in the "
			"task's set" : (const char *) 0);

	(void) task_assign(task, &default_pset, TRUE);
	(void) thread_terminate(maker->act);
	act_deallocate(maker->act);
	(void) task_terminate(task);
	task_deallocate(task);
	return TRUE;
}

/*
 * [7] and [8]: a set is destroyed, and a thread or a task of its is sent to
 * another set.
 */
static boolean_t
as_destroyed_and_moved(int arm, boolean_t a_task)
{
	processor_set_t	set = as_set(), other = as_set(), is;
	event_t		lock = MUTEX_EVENT(&set->lock);
	boolean_t	lined_up, back;
	task_t		task = a_task ? as_task() : kernel_task;
	thread_t	t = THREAD_NULL;

	as_end = 0;
	if (a_task)
		(void) task_assign(task, set, FALSE);
	else {
		t = as_thread(task, as_waits, (void *) 0, BASEPRI_SYSTEM,
			      PROCESSOR_NULL);
		(void) thread_assign(t->top_act, set);
	}
	as_ready(&as_one, as_destroys, TASK_NULL, THR_ACT_NULL, set);
	as_ready(&as_two, a_task ? as_moves_task : as_moves_thread, task,
		 a_task ? THR_ACT_NULL : t->top_act, other);

	pset_lock(set);
	as_one.go = 1;
	lined_up = as_asleep(&as_one, lock, lock);
	as_two.go = 1;
	lined_up = as_asleep(&as_two, lock, lock) && lined_up;
	pset_unlock(set);

	back = as_back(&as_one);
	if (!as_back(&as_two) || !back)
		return as_say(arm, a_task ?
			"a set is destroyed and a task of its is sent to "
			"another: one of the two did not come back" :
			"a set is destroyed and a thread of its is sent to "
			"another: one of the two did not come back");
	is = a_task ? task->processor_set : t->processor_set;
	if (!lined_up)
		as_not_asked(arm, "the two calls were not seen asleep on the "
				  "set's lock");
	else
		(void) as_say(arm, as_one.kr != KERN_SUCCESS ||
				   as_two.kr != KERN_SUCCESS ?
			"a set is destroyed and what is in it sent to another: "
			"one of the two failed" : is != other ?
			"what was sent to another set as its own was destroyed "
			"is not there" : (const char *) 0);

	(void) processor_set_destroy(other);
	as_let_end();
	if (a_task) {
		(void) task_terminate(task);
		task_deallocate(task);
	} else
		thread_deallocate(t);
	pset_deallocate(set);
	pset_deallocate(other);
	return TRUE;
}

/* A thread that has ended in `set', the last reference to it ours. */
static thread_t
as_ended_in(processor_set_t set)
{
	thread_t	t;

	as_end = 0;
	t = as_thread(kernel_task, as_waits, (void *) 0, BASEPRI_SYSTEM,
		      master_processor);
	(void) thread_assign(t->top_act, set);
	as_let_end();
	return as_ended(t, 1) && t->processor_set == set ? t : THREAD_NULL;
}

/* [9]: a set in which a thread has ended. */
static void
as_left_by_its_thread(void)
{
	int		sets = all_psets_count;
	processor_set_t	set = as_set();
	thread_t	t = as_ended_in(set);

	if (t == THREAD_NULL) {
		as_not_asked(9, "a thread told to end in a set did not");
		return;
	}
	thread_deallocate(t);
	(void) processor_set_destroy(set);
	pset_deallocate(set);
	(void) as_say(9, all_psets_count != sets ?
			 "a set that was destroyed, and that nobody has, is "
			 "still there: a thread had ended in it" :
			 (const char *) 0);
}

/*
 * [10] and [11]: the last reference to a thread that has ended goes, and
 * `walk' is on the thread's set before the thread is off its list.
 */
static boolean_t
as_walked_and_gone(int arm, void (*walk)(struct as_call *))
{
	int		sets = all_psets_count;
	processor_set_t	set = as_set();
	event_t		lock = MUTEX_EVENT(&set->lock);
	thread_t	t = as_ended_in(set);
	boolean_t	lined_up, back;

	if (t == THREAD_NULL) {
		as_not_asked(arm, "a thread told to end in a set did not");
		return TRUE;
	}
	as_ready(&as_one, walk, TASK_NULL, THR_ACT_NULL, set);
	as_ready(&as_two, as_lets_go, TASK_NULL, t->top_act,
		 PROCESSOR_SET_NULL);

	/* While the set is locked here, `t' is on its list and not freed. */
	pset_lock(set);
	as_one.go = 1;
	lined_up = as_asleep(&as_one, lock, lock);
	as_two.go = 1;
	lined_up = as_asleep(&as_two, lock, lock) && t->ref_count == 0 &&
		   lined_up;
	pset_unlock(set);

	back = as_back(&as_one);
	if (!as_back(&as_two) || !back)
		return as_say(arm, "the last reference to a thread goes as its "
				   "set is walked: one of the two did not come "
				   "back");
	if (walk != as_destroys)
		(void) processor_set_destroy(set);
	pset_deallocate(set);
	if (!lined_up)
		as_not_asked(arm, "the two calls were not seen asleep on the "
				  "set's lock");
	else
		(void) as_say(arm, as_one.kr != KERN_SUCCESS ?
			"a set could not be walked as the last reference to a "
			"thread of its went" : as_one.listed != 0 ?
			"a set gave out a thread whose last reference had "
			"gone" : all_psets_count != sets ?
			"a set that was destroyed as its last thread went is "
			"still there" : (const char *) 0);
	return TRUE;
}

/* [12]: a thread refused by a task that has ended. */
static void
as_refused(void)
{
	task_t		task = as_task();
	thread_act_t	act;
	kern_return_t	kr;
	int		refs;

	(void) task_terminate(task);
	refs = task->ref_count;
	kr = thread_create(task, &act);
	(void) as_say(12, kr == KERN_SUCCESS ?
			  "a thread was made in a task that has ended" :
			  task->ref_count != refs ?
			  "a thread that was refused, since its task has ended, "
			  "still has a reference to the task" :
			  (const char *) 0);
	task_deallocate(task);
}

/* The arms in turn, up to the first call that does not come back. */
static void
as_arms(void)
{
	processor_set_t	set;

	if (!as_ended_thread() || !as_moved_task())
		return;
	set = as_set();
	if (!as_made_and_moved(5, set, TRUE) ||
	    !as_made_and_moved(6, set, FALSE))
		return;
	(void) processor_set_destroy(set);
	pset_deallocate(set);
	if (!as_destroyed_and_moved(7, FALSE) ||
	    !as_destroyed_and_moved(8, TRUE))
		return;
	as_left_by_its_thread();
	if (!as_walked_and_gone(10, as_lists) ||
	    !as_walked_and_gone(11, as_destroys))
		return;
	as_refused();

	if (as_wrong == 0)
		printf("assign_test: PASS — %d of %d: a thread that has ended, "
		       "one that ends and one that is made as its set changes "
		       "or goes, every call came back, and nothing was left "
		       "behind (#1073)\n", as_passed, AS_ARMS);
}

void
assign_test(void)
{
	thread_t	self = current_thread();
	processor_t	p;
	int		i;

	printf("assign_test: starting: threads and tasks change processor set "
	       "while threads end and begin, and each call must come back "
	       "(#1073)\n");
	as_passed = as_wrong = 0;
	as_elsewhere = PROCESSOR_NULL;
	for (i = 0; i < NCPUS && as_elsewhere == PROCESSOR_NULL; i++) {
		p = cpu_to_processor(i);
		if (p != PROCESSOR_NULL && p != master_processor &&
		    p->state != PROCESSOR_OFF_LINE)
			as_elsewhere = p;
	}

	thread_bind(self, master_processor);
	thread_block((void (*)(void)) 0);	/* runs next where it is bound */
	as_arms();
	thread_bind(self, PROCESSOR_NULL);
}
