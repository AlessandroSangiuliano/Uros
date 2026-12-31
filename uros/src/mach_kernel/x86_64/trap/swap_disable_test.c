/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * thread_swap_disable() on a thread the thread swapper is moving (#642).
 *
 * thread_terminate() makes its target unswappable before anything else, so
 * that the stacks are wired when they are freed.  A target found swapped in is
 * made so on the spot.  One found anywhere else used to be swapped in from
 * there, while someone else might be moving it, and a second swap-in of the
 * same stack is what thread_doswapin()'s assertion caught, once, on entry 28.
 * Now the swap-in is asked of the swapper and waited for.  -Q asks
 * thread_swap_disable() in each state it can meet:
 *
 *   [1] coming in: woken, so queued for the swapin thread, and asked before
 *       the swapin thread is done with it.  The state the panic was found in.
 *   [2] going out: asked while thread_swapout() unwires its stack.  A second
 *       thread asks, because the swapper's scan runs on this one.
 *   [3] out, and woken by a second thread while the swap-in runs: the wakeup
 *       queues it for the swapin thread as well.
 *
 * The second thread is on a processor of its own and does not let it go, so it
 * comes inside those few microseconds; a try where it came too late is made
 * again, with another waiter (#1122).  It looked once a tick, and in eighty-
 * nine boots [2] had asked once and [3] never.
 *
 * Each arm checks what thread_swap_disable() promises: the thread comes
 * back unswappable and swapped in, swapped in once, and a waiter that was woken
 * runs.  A second swap-in ends the boot in thread_doswapin()'s assertion: that
 * is how ablations/642-direct-swapin.patch shows.
 *
 * 🔑 NOT ASKED (#563) when an arm did not meet its state: thread_swap_disable()
 * found the thread already in, or out for good, or the wakeup of [3] came after
 * the swap-in.  With one processor the second thread runs only where the
 * swapper is preempted, so [2] and [3] ask there now and then;
 * ablations/642-widen-swap.patch holds thread_doswapin() and thread_swapout()
 * open for the arm's waiter, and they ask in every boot.
 *
 * ── Built as -Q's #607 arms are ─────────────────────────────────────────
 *
 * The waiters are kernel-mode threads of an ordinary task, swapped out by the
 * swapper's own scan with maxslp at zero; handoff_test.c says why both.
 * thread_swap_disable() is called directly rather than through
 * thread_terminate(): the defect and the fix are both in it, and the rest of a
 * termination would only add to what a failure could mean.
 */

#include <mach/machine.h>		/* machine_slot */
#include <kern/lock.h>			/* mutex_pause(), tick_pause() (#1025) */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched.h>			/* sched_tick */
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_act.h>
#include <kern/thread_swap.h>
#include <kern/time_out.h>		/* hz */

#include <cpu/bound_thread.h>
#include <cpu/regs.h>			/* cpu_pause */
#include <cpu/spl.h>
#include <trap/handoff_test.h>		/* swap_state_name() */
#include <trap/swap_disable_test.h>

/* A waiter, as the swapper takes one: asleep interruptibly on its word. */
struct sd_waiter {
	thread_t	th;
	int		word;		/* what it sleeps on */
	volatile int	woken;		/* times it ran after a wake */
};

#define	SD_TRIES	5		/* of [2] and of [3], a waiter each */

static struct sd_waiter	sd_waiters[1 + 2 * SD_TRIES];
static struct sd_waiter	*volatile sd_starting;	/* the waiter being started */

/* The second thread of [2] and [3], and what it reports. */
static int		sd_cpu;		/* where it runs, -1 with no other */
static int		sd_tries;	/* and with no other one try will do */
static struct sd_waiter	*volatile sd_helped;
static volatile int	sd_there;	/* it runs there, and looks from now */
static volatile int	sd_over;	/* too late: it stops looking */
static volatile int	sd_met;		/* [3]: out still once it was woken */
static volatile int	sd_done;

static void
sd_waiter(void)
{
	struct sd_waiter	*w = sd_starting;
	spl_t			s;

	for (;;) {
		s = splsched();
		assert_wait((event_t) &w->word, TRUE);
		splx(s);
		thread_block();
		w->woken++;
	}
}

/*
 * Where ablations/642-widen-swap.patch tells the swapper which thread to
 * hold open.  Nothing, without it.
 */
static void
sd_window(thread_t thread)
{
	(void) thread;
}

static int
sd_swap_state(struct sd_waiter *w, int *thread_state)
{
	int	swap;
	spl_t	s;

	s = splsched();
	thread_lock(w->th);
	swap = w->th->swap_state;
	if (thread_state)
		*thread_state = w->th->state;
	thread_unlock(w->th);
	splx(s);
	return swap;
}

/* Start a waiter in `task', as -Q's #607 arms do, and wait for it to park. */
static int
sd_start(task_t task, struct sd_waiter *w)
{
	thread_t	th;
	spl_t		s;

	sd_starting = w;
	if (thread_create_at(task, &th, sd_waiter) != KERN_SUCCESS)
		return 0;
	w->th = th;

	kernel_thread_start(th, KERNEL_THREAD_TASK_PRI, PROCESSOR_NULL);

	for (int i = 0; i < 10 * hz; i++) {
		int	parked;

		s = splsched();
		thread_lock(th);
		parked = (th->state & (TH_SCHED_STATE | TH_SWAPPED_OUT)) == TH_WAIT
			 && th->wait_event == (event_t) &w->word;
		thread_unlock(th);
		splx(s);
		if (parked)
			return 1;
		tick_pause();
	}
	return 0;
}

/*
 * One scheduler tick of sleep -- sched_tick counts seconds -- and then the
 * swapper's own scan, with the bar lowered to it and put back after.
 */
static void
sd_scan(struct sd_waiter *w)
{
	int	old;

	for (int i = 0; sched_tick <= w->th->sleep_stamp && i < 5 * hz; i++)
		tick_pause();
	old = maxslp;
	maxslp = 0;
	swapout_scan();
	maxslp = old;
}

static int
sd_is_out(struct sd_waiter *w)
{
	int	state;
	int	swap = sd_swap_state(w, &state);

	return (state & TH_SWAPPED_OUT) != 0
	       && (swap & TH_SW_STATE) == TH_SW_OUT;
}

/*
 * What thread_swap_disable() promises, asked once it has returned: the
 * thread unswappable and swapped in, swapped in once since `ins' was read,
 * and -- unless `woken' is -1 -- the waiter run since it was woken.
 *
 * ⚠️ thread_swapins counts every thread's swap-ins.  At -Q's point in the boot
 * there is no userland, and nobody wakes a waiter of an earlier arm or try, so
 * the arm's waiter is the only thread that can be swapped in.
 */
static void
sd_verdict(int arm, struct sd_waiter *w, const char *met, unsigned int ins,
	   int woken)
{
	int		state, swap, ran;
	unsigned int	swapins;

	for (int i = 0; woken >= 0 && w->woken == woken && i < 10 * hz; i++)
		tick_pause();

	swap = sd_swap_state(w, &state);
	swapins = thread_swapins - ins;
	ran = woken < 0 || w->woken != woken;

	if (swap != TH_SW_UNSWAPPABLE || (state & TH_SWAPPED_OUT) != 0
	    || swapins != 1 || !ran) {
		printf("swap_disable: [%d] WRONG — thread_swap_disable() met the "
		       "waiter %s, and after it the swap state is %s, the thread "
		       "state 0x%x, %u swap-ins since it went out%s (#642)\n",
		       arm, met, swap_state_name(swap), state, swapins,
		       ran ? "" : ", and the woken waiter never ran");
		return;
	}
	printf("swap_disable: [%d] PASS — thread_swap_disable() met the waiter "
	       "%s, waited, and it came back unswappable and swapped in, once%s "
	       "(#642)\n", arm, met,
	       woken >= 0 ? "; woken, it ran" : "");
}

static void
sd_coming_in_arm(task_t task)
{
	struct sd_waiter	*w = &sd_waiters[0];
	unsigned int		waits, ins;
	int			woken, swap;

	printf("swap_disable: [1] starting: a waiter swapped out, woken, and "
	       "asked about before the swapin thread is done with it (#642)\n");
	if (!sd_start(task, w)) {
		printf("swap_disable: [1] WRONG — the waiter never parked on its "
		       "word in ten seconds (#642)\n");
		return;
	}
	sd_scan(w);
	if (!sd_is_out(w)) {
		printf("swap_disable: [1] NOT ASKED — the swapper's scan did not "
		       "take the waiter (swap state %s), so nothing was asked "
		       "(#642)\n", swap_state_name(sd_swap_state(w, NULL)));
		return;
	}

	sd_window(w->th);
	waits = thread_swap_disable_waits;
	ins = thread_swapins;
	woken = w->woken;
	thread_wakeup((event_t) &w->word);	/* out: queued for the swapin thread */
	swap = sd_swap_state(w, NULL);
	thread_swap_disable(w->th);
	sd_window(THREAD_NULL);

	if (thread_swap_disable_waits == waits) {
		printf("swap_disable: [1] NOT ASKED — the swapin thread was done "
		       "before thread_swap_disable() looked, and it found the "
		       "waiter in (#642)\n");
		return;
	}
	sd_verdict(1, w, swap_state_name(swap), ins, woken);
}

/*
 * A second thread begins: on its own processor, which it keeps while it looks
 * at the waiter's swap state until `bits' of it, within `mask', are there.
 * With one processor it looks once a millisecond.  FALSE where the arm is over
 * first.
 */
static boolean_t
sd_look(struct sd_waiter *w, int mask, int bits)
{
	if (sd_cpu >= 0) {
		thread_bind(current_thread(), cpu_to_processor(sd_cpu));
		thread_block();		/* runs next where it is bound */
	}
	sd_there = 1;
	while ((*(volatile int *) &w->th->swap_state & mask) != bits) {
		if (sd_over)
			return FALSE;
		if (sd_cpu >= 0)
			cpu_pause();
		else
			mutex_pause();
	}
	return TRUE;
}

/* The arm starts it, and goes on once it looks. */
static boolean_t
sd_helper(void (*body)(void), struct sd_waiter *w)
{
	sd_helped = w;
	sd_there = sd_over = sd_met = sd_done = 0;
	return kernel_thread(kernel_task, body, (void *) 0) != THREAD_NULL &&
	       bound_thread_ran("swap_disable", "the second thread", sd_cpu,
				&sd_there);
}

/* And waits for its end, ten seconds at the most. */
static boolean_t
sd_helper_done(void)
{
	sd_over = 1;
	for (int i = 0; !sd_done && i < 10 * hz; i++)
		tick_pause();
	return sd_done;
}

/* [2]'s: asks once the waiter is going out. */
static void
sd_going_out_asker(void)
{
	struct sd_waiter	*w = sd_helped;

	if (sd_look(w, TH_SW_STATE, TH_SW_GOING_OUT))
		thread_swap_disable(w->th);
	sd_done = 1;
	thread_terminate_self();
}

/* A try of [2]'s: FALSE where the waiter was out before it was asked about. */
static boolean_t
sd_going_out_try(task_t task, struct sd_waiter *w)
{
	unsigned int	recalled, ins;

	if (!sd_start(task, w)) {
		printf("swap_disable: [2] WRONG — the waiter never parked on its "
		       "word in ten seconds (#642)\n");
		return TRUE;
	}
	if (!sd_helper(sd_going_out_asker, w))
		return TRUE;

	sd_window(w->th);
	recalled = thread_swapouts_recalled;
	ins = thread_swapins;
	sd_scan(w);
	if (!sd_helper_done()) {
		printf("swap_disable: [2] WRONG — the second thread was not done "
		       "in ten seconds: thread_swap_disable() never returned "
		       "(#642)\n");
		return TRUE;
	}
	sd_window(THREAD_NULL);
	if (thread_swapouts_recalled == recalled)
		return FALSE;
	sd_verdict(2, w, swap_state_name(TH_SW_GOING_OUT), ins, -1);
	return TRUE;
}

static void
sd_going_out_arm(task_t task)
{
	int	try;

	printf("swap_disable: [2] starting: a waiter asked about by a second "
	       "thread while the swapper's scan unwires its stack (#642)\n");
	for (try = 0; try < sd_tries; try++)
		if (sd_going_out_try(task, &sd_waiters[1 + try]))
			return;
	printf("swap_disable: [2] NOT ASKED — the second thread, on %s, never "
	       "asked before the waiter was out, tries %d (#642)\n",
	       sd_cpu >= 0 ? "a processor of its own" : "the only processor",
	       sd_tries);
}

/*
 * [3]'s: wakes the waiter once it has been asked about, which the flag in its
 * swap state says, and looks at whether it is out still: then the wakeup came
 * while the swap-in was to be done, or under way.
 */
static void
sd_out_waker(void)
{
	struct sd_waiter	*w = sd_helped;
	int			state;

	(void) sd_look(w, TH_SW_MAKE_UNSWAPPABLE, TH_SW_MAKE_UNSWAPPABLE);
	thread_wakeup((event_t) &w->word);
	(void) sd_swap_state(w, &state);
	sd_met = (state & TH_SWAPPED_OUT) != 0;
	sd_done = 1;
	thread_terminate_self();
}

/* A try of [3]'s: FALSE where the swap-in was over before the wakeup. */
static boolean_t
sd_out_woken_try(task_t task, struct sd_waiter *w)
{
	unsigned int	ins;
	int		woken;

	if (!sd_start(task, w)) {
		printf("swap_disable: [3] WRONG — the waiter never parked on its "
		       "word in ten seconds (#642)\n");
		return TRUE;
	}
	sd_scan(w);
	if (!sd_is_out(w))
		return FALSE;
	if (!sd_helper(sd_out_waker, w))
		return TRUE;

	sd_window(w->th);
	ins = thread_swapins;
	woken = w->woken;
	thread_swap_disable(w->th);
	if (!sd_helper_done()) {
		printf("swap_disable: [3] WRONG — the second thread never woke the "
		       "waiter in ten seconds (#642)\n");
		return TRUE;
	}
	sd_window(THREAD_NULL);
	if (!sd_met)
		return FALSE;
	sd_verdict(3, w, "out", ins, woken);
	return TRUE;
}

static void
sd_out_woken_arm(task_t task)
{
	int	try;

	printf("swap_disable: [3] starting: a waiter swapped out, asked about, "
	       "and woken by a second thread while the swap-in runs (#642)\n");
	for (try = 0; try < sd_tries; try++)
		if (sd_out_woken_try(task, &sd_waiters[1 + SD_TRIES + try]))
			return;
	printf("swap_disable: [3] NOT ASKED — the second thread, on %s, never "
	       "woke the waiter before it was in again, tries %d (#642)\n",
	       sd_cpu >= 0 ? "a processor of its own" : "the only processor",
	       sd_tries);
}

void
swap_disable_test(void)
{
	processor_t	was = current_thread()->bound_processor;
	task_t		task;
	int		me, i;

	printf("swap_disable: thread_swap_disable() on a thread the thread "
	       "swapper is moving: coming in, going out, out and woken (#642)\n");
	if (task_create_local(kernel_task, FALSE, FALSE, &task) != KERN_SUCCESS) {
		printf("swap_disable: WRONG — could not create a task for the "
		       "waiters (#642)\n");
		return;
	}
	sd_coming_in_arm(task);

	/* This thread here, and the second one on any other processor. */
	me = thread_bind_here();
	sd_cpu = -1;
	for (i = 0; i < NCPUS; i++)
		if (i != me && machine_slot[i].is_cpu &&
		    machine_slot[i].running)
			sd_cpu = i;
	sd_tries = sd_cpu >= 0 ? SD_TRIES : 1;
	sd_going_out_arm(task);
	sd_out_woken_arm(task);
	thread_bind(current_thread(), was);
}
