/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Taking a thread out of a call it is not going to finish (#475).
 *
 * A thread port is an ordinary right.  A task that holds one may terminate,
 * abort or suspend the thread it names, and it may do so while that thread is
 * stopped in the middle of a kernel call -- which is not an edge case but the
 * normal working of a debugger, a personality server, or a pthread
 * cancellation.  Every one of those crossings ends in special_handler(), and
 * on this machine special_handler() had never been reached: the panic it ended
 * in, in x86-64's act_machine_return(), was found by #467's test doing the
 * obvious thing in its exception handler.
 *
 * ⚠️ So this is a denial of service before it is a gap.  Nothing here is
 * privileged; a program does this to its own threads.
 *
 * The three arms are the three ways in, and they are deliberately in this
 * order -- the one that panicked first, then the two that share its machinery
 * without ending in a death.
 *
 *   1. thread_terminate() on a thread stopped inside exception_raise()
 *   2. thread_abort()     on a thread asleep in mach_msg
 *   3. thread_suspend()/thread_resume() on a thread asleep in mach_msg
 *
 * And two that came later, for #603 -- suspending a thread that is in no call
 * at all, which is where a return to ring 3 has to take the AST by itself:
 *
 *   7. thread_suspend() on a thread that lives in page faults
 *   8. thread_suspend() on a thread that spins, at one processor
 *
 * And three for #687 -- the abort crossing the reply it was waiting for, the
 * abort that comes before the wait, and a lock the wait slept on:
 *
 *  10. thread_abort() on a thread in an RPC whose reply is being delivered
 *  11. thread_abort(), fired again and again, on a thread making RPCs
 *  12. mach_port_get_attributes() on the reply port of a thread making RPCs
 *
 * And one for #688 -- the space dying under a thread that is inside a trap:
 *
 *  14. task_terminate() on a child whose threads loop in traps on its space
 *
 * ⚠️ And the task is expected to SURVIVE all three and print a summary.  A
 * report that a thread died is worth nothing from a program that died with
 * it: the last line is as much of the test as the arms are.
 */

#include <stddef.h>
#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/exception.h>
#include <mach/task_special_ports.h>
#include <mach/thread_special_ports.h>
#include <mach/vm_prot.h>
#include <mach/thread_status.h>	/* #474: x86_64_THREAD_STATE */
#include <machine/syscall/syscall.h>	/* #1198: SYSCALL_MACH_BASE */

/*
 * ⚠️ mach_host.h and not mach.h: task_set_exception_ports is generated from
 * mach_host.defs, and the umbrella header does not pull that half in.  Without
 * this the call compiles as an implicit declaration returning int -- which on
 * this target means five arguments passed to a prototype nobody checked.
 */
#include <mach/mach_host.h>
#include <mach/host_info.h>	/* #603: how many processors arm eight has */
#include <mach/thread_info.h>	/* #603: arm seven's yardstick call */
#include <mach/processor_info.h> /* #660: arm nine's thread count */
#include <mach/thread_switch.h>	/* #687: arm eleven's yield */
#include <mach_debug/mach_debug.h>	/* #871: arm forty-three's zone counts */
#include <mach/bootstrap.h>	/* #660: the privileged host port it needs */
#include <mach/task_info.h>	/* #688: arm fourteen's question */
#include <mach/mach_syscalls.h>	/* #688: syscall_task_info() */
#include <mach/ndr.h>		/* #688: NDR_record, for its message */
#include <mach/mach_port.h>	/* #662: mach_port_names(), to count the space */
#include <mach/notify.h>	/* #843: arm thirty-five's no-senders */
#include <mach/rpc.h>		/* #869: struct rpc_subsystem */
#include <mach/memory_object.h>	/* #1199: a pager's attributes */
#include <mach/mig_errors.h>	/* #1199: MIG_TYPE_ERROR */

#include <mach/sync.h>		/* #1211: arm seventy-three */
#include <mach/sync_policy.h>	/* #1210: arm seventy-five's semaphores */
#include <stdio.h>
#include <pthread.h>
#include <sys/timers.h>	/* #925: getclock(), the bound of arm 39's joins */
#include <mach/urmach_futex.h>	/* #925: arm fifty-six's waits */

#include "exc_server.h"
#include "ledger.h"		/* #1211: arm seventy-three */
#include <device/device.h>	/* and its I/O completion queue */

/*
 * Where arm one faults.
 *
 * The lower half is the task's to have and this task does not have this piece
 * of it, so the fault is a real KERN_INVALID_ADDRESS and EXC_BAD_ACCESS is
 * what the handler is told.  Not zero, which is where a hundred other defects
 * also land, and not an upper-half address, which the processor would refuse
 * before the kernel had an opinion.
 */
#define UNOWNED		((vm_offset_t) 0x0000300000000000ULL)

static mach_port_t	exc_port;
static mach_port_t	nap_port;

/*
 * How long this program is willing to wait for a thread to do something, in
 * tenths of a second, and it is a generous number on purpose.
 *
 * ⚠️ The x86-64 runs are TCG: an emulated processor executing a scheduler
 * decision takes a wall-clock time that has nothing to do with the kernel's.
 * A bound tight enough to be interesting on hardware would report a scheduler
 * defect here every time the host was busy, which is a measurement that says
 * more about the host than about the kernel.
 */
#define PATIENCE	100

/*
 * A receive buffer with room to spare, and the spare room is the point.
 *
 * The kernel appends a trailer to every message it delivers, so a buffer of
 * exactly sizeof(mach_msg_header_t) is too small for a bare header and the
 * receive fails with MACH_RCV_TOO_LARGE -- which arrives as "the thread never
 * got the message" and reads exactly like the kernel defect this program is
 * looking for.  It cost a run.
 */
struct roomy_msg {
	mach_msg_header_t	h;
	char			slack[256];
};

/*
 * Sleep, without a libc to ask.
 *
 * A receive that will never be satisfied, with a timeout: the thread is off
 * the run queue for the duration, which is what a sleep is, and the kernel
 * path it uses is the same one the arms below interrupt.  Spinning on a
 * volatile would work too and would be worse -- on one processor it would
 * spend the whole quantum denying the thread being waited for the very
 * processor it needs to make progress on.
 */
static kern_return_t
nap(int ms)
{
	mach_msg_header_t	junk;

	/*
	 * ⚠️ The result is returned rather than dropped, because a sleep that
	 * does not sleep is indistinguishable from a wait that expired -- both
	 * are a loop that ran out of turns.  MACH_RCV_TIMED_OUT is what a nap
	 * that worked answers; anything else means the caller's patience was
	 * spent in microseconds and its verdict is about nothing.
	 */
	return mach_msg(&junk, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			sizeof junk, nap_port, ms, MACH_PORT_NULL);
}

/*
 * #1009: the milliseconds since t0 by the clock, or -1 when the clock is
 * refused.  A window is a time, and a count of naps or timed waits is not one:
 * since 963ca2cc a timed wait lasts a tick more, so that it never ends early,
 * and a wait of 1 or 10 ms in a loop lasts 20.  The windows counted in them
 * doubled at once, and one of them took 889-switch-hint-port-first past the
 * silence its harness waits.  So a window reads this, and its waits only pace
 * the reading.
 */
static long
act_ms_since(const struct timespec *t0)
{
	struct timespec	t;

	if (getclock(TIMEOFDAY, &t) != 0)
		return -1;
	return (long) (t.tv_sec - t0->tv_sec) * 1000 +
	       (t.tv_nsec - t0->tv_nsec) / 1000000;
}

/*
 * #1009: a window, read with act_ms_since(), its waits only pacing it: by
 * nap() or by thread_switch(), as the arm waited before.  A window whose start
 * the clock cannot give counts its waits, a tick each at the least, as the
 * windows ran before 963ca2cc.
 */
struct act_window {
	struct timespec	t0;
	int		clocked;
	unsigned	waits;
	unsigned	step_ms;
};

static void
act_window_start(struct act_window *w, unsigned step_ms)
{
	w->clocked = getclock(TIMEOFDAY, &w->t0) == 0;
	w->waits = 0;
	w->step_ms = step_ms;
}

static long
act_window_ms(struct act_window *w)
{
	long	d = w->clocked ? act_ms_since(&w->t0) : -1;

	if (d >= 0)
		return d;
	/* A timed wait lasts a tick at least, 10 ms at 100 Hz. */
	w->clocked = 0;
	return (long) w->waits * (w->step_ms > 10 ? w->step_ms : 10);
}

static int
act_window_over(struct act_window *w, unsigned ms)
{
	return act_window_ms(w) >= (long) ms;
}

/*
 * #1009: a patience, which a window is not: a wait for another thread to do
 * something is a number of chances given it, not a time -- a nap gives the
 * processor away for its time (a tick or more until #1025 counted timeouts in
 * nanoseconds), and the napper looks again only when the processor comes back
 * to it.
 * So a patience gives up after its waits, ms / step of them, as the arm
 * counted them before; the clock only says, in the line, how long they took.
 * Bounded by a second of the clock, rpc_pair_start()'s thread had not run at
 * one processor under TCG in one boot of the merge test on omen, 27/11.
 */
static int
act_window_spent(struct act_window *w, unsigned ms)
{
	return w->waits >= ms / (w->step_ms ? w->step_ms : 1);
}

/* A nap of the window's step; what nap() answered, as it said. */
static kern_return_t
act_window_nap(struct act_window *w)
{
	w->waits++;
	return nap((int) w->step_ms);
}

static void
act_window_wait(struct act_window *w)
{
	w->waits++;
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, w->step_ms);
}

/*
 * ── Arm one: terminate a thread stopped inside exception_raise() ──────
 *
 * The thread faults on an address its task does not own.  The kernel composes
 * an exception message, sends it to the task's exception port, and BLOCKS the
 * faulting thread in mach_msg_rpc_from_kernel() waiting for the reply.  That
 * is the state the issue is about: a thread stopped in the middle of a kernel
 * call, with a return path through code it will now never take.
 *
 * The handler answers by killing it, which is what a debugger does with a
 * thread it has decided not to resume.  It does not have to guess the port:
 * exc.defs hands the handler the thread as its second argument, delivered by
 * the kernel, so what is terminated here is the thread the kernel named.
 */
static volatile int		arm_one_handler_ran;
static volatile kern_return_t	arm_one_kill_kr = -1;
static volatile kern_return_t	arm_one_after_kr = -1;
static volatile int		arm_one_thread_ran_on;

static void *
the_thread_that_gets_killed(void *arg)
{
	volatile unsigned long	*p = (volatile unsigned long *) UNOWNED;

	(void) arg;

	/*
	 * ⚠️ Nothing before the fault, and nothing that takes a lock.  This
	 * thread is about to be destroyed at an instruction boundary chosen by
	 * another thread; a printf here would leave the console lock held by a
	 * thread that no longer exists, and the arms after this one would
	 * report on that instead of on themselves.
	 */
	(void) *p;

	/*
	 * Not reached on a kernel that terminates the thread.  If it IS
	 * reached, that is the finding, and the flag is how the summary says
	 * so rather than the program hanging with nothing printed.
	 */
	arm_one_thread_ran_on = 1;
	return NULL;
}

/*
 * ⚠️ Arm six's state, up here because the handler below is shared and has to
 * be able to tell whose exception it is holding.  There is one exception port
 * for the task and MIG allows one routine of this name, so the arms take turns
 * on it rather than each having its own.
 */
static volatile mach_port_t	arm_six_thread;
static volatile int		arm_six_armed;
static volatile int		arm_six_exception = -1;
static volatile int		arm_six_code;
static volatile int		arm_six_named_the_victim;

/* #780: arms seventeen and eighteen, whose handler is the same as arm six's. */
#define	ARM17_ROUNDS	100

static volatile int		arm_seventeen_armed;
static volatile mach_port_t	arm_seventeen_thread;
static volatile int		arm_seventeen_seen, arm_seventeen_others;
static volatile int		arm_seventeen_exception, arm_seventeen_code;

static volatile int		arm_eighteen_armed;
static volatile mach_port_t	arm_eighteen_thread;
static volatile int		arm_eighteen_stop;
static volatile int		arm_eighteen_named_the_victim = -2;
static volatile int		arm_eighteen_exception, arm_eighteen_code;

static volatile int		arm_thirty_two_armed;
static volatile int		arm_forty_seven_armed;
static volatile int		arm_sixty_armed;
static volatile int		arm_forty_seven_task_seen;
static volatile mach_port_t	arm_thirty_two_thread;
static volatile int		arm_thirty_two_task_seen;
static volatile int		arm_thirty_two_named_the_victim = -2;
static volatile int		arm_thirty_two_exception;

/* What catch_exception_raise_state() was shown, for arm sixty to judge. */
static struct {
	int				flavor;
	mach_msg_type_number_t		count;
	struct x86_64_thread_state	state;
} arm_sixty_shown;

/*
 * What exc_server calls when the message arrives.  MIG demands this name and
 * this shape.
 */
kern_return_t
catch_exception_raise(mach_port_t exception_port, mach_port_t thread,
		      mach_port_t task, int exception,
		      exception_data_t code, mach_msg_type_number_t codeCnt)
{
	vm_address_t	fix = UNOWNED;

	(void) exception_port;

	/*
	 * ⚠️ Arm six first, and it does not fall through.  Its victim is a
	 * thread that cannot be repaired -- there is no page to allocate that
	 * makes a non-canonical address resumable -- so the only ending that
	 * lets this program keep running is to destroy it.
	 */
	if (arm_seventeen_armed) {
		if (thread == arm_seventeen_thread) {
			arm_seventeen_seen++;
			arm_seventeen_exception = exception;
			arm_seventeen_code = (codeCnt > 0) ? (int) code[0] : 0;
			/*
			 * "Resume", unchanged, until the last round: the
			 * thread comes back through the same tail each time.
			 */
			if (arm_seventeen_seen >= ARM17_ROUNDS)
				(void) thread_terminate(thread);
		} else {
			arm_seventeen_others++;
		}
		/*
		 * Each request brings a reference to both names, and an
		 * answer of KERN_SUCCESS keeps them (arm one's note above):
		 * a hundred rounds would leave a hundred behind.
		 */
		(void) mach_port_deallocate(mach_task_self(), thread);
		(void) mach_port_deallocate(mach_task_self(), task);
		return KERN_SUCCESS;
	}
	if (arm_eighteen_armed) {
		arm_eighteen_exception = exception;
		arm_eighteen_code = (codeCnt > 0) ? (int) code[0] : 0;
		arm_eighteen_named_the_victim = (thread == arm_eighteen_thread);
		(void) thread_terminate(thread);
		(void) mach_port_deallocate(mach_task_self(), thread);
		(void) mach_port_deallocate(mach_task_self(), task);
		return KERN_SUCCESS;
	}
	if (arm_forty_seven_armed) {
		/*
		 * The task's port, where the kernel goes when it could not
		 * read the state for the thread's port (#887).
		 */
		arm_forty_seven_task_seen = 1;
		(void) thread_terminate(thread);
		(void) mach_port_deallocate(mach_task_self(), thread);
		(void) mach_port_deallocate(mach_task_self(), task);
		return KERN_SUCCESS;
	}
	if (arm_thirty_two_armed) {
		/*
		 * The task's port, second: the thread's has had its answer, and
		 * this is where the kernel goes when that answer failed.
		 */
		arm_thirty_two_task_seen = 1;
		arm_thirty_two_exception = exception;
		arm_thirty_two_named_the_victim = (thread == arm_thirty_two_thread);
		(void) thread_terminate(thread);
		(void) mach_port_deallocate(mach_task_self(), thread);
		(void) mach_port_deallocate(mach_task_self(), task);
		return KERN_SUCCESS;
	}
	if (arm_six_armed) {
		arm_six_exception = exception;
		arm_six_code = (codeCnt > 0) ? (int) code[0] : 0;
		arm_six_named_the_victim = (thread == arm_six_thread);
		(void) thread_terminate(thread);
		return KERN_SUCCESS;
	}

	arm_one_handler_ran = 1;
	arm_one_kill_kr = thread_terminate(thread);

	/*
	 * ⚠️ And then ask the kernel about the thread again, at once and with
	 * the same name.
	 *
	 * Because "thread_terminate answered KERN_SUCCESS" is the kernel
	 * agreeing with itself, and #475 was precisely about a path where the
	 * answer and the state came apart.  thread_suspend() on a live
	 * thread returns KERN_SUCCESS and on a killed one something else,
	 * so the two outcomes are different VALUES rather than the presence or
	 * absence of one -- which is the only shape of observation that can
	 * tell the kill from a kill that did nothing.  Which something else,
	 * and why, is written where the answer is judged (#507).
	 *
	 * The name stays valid after this handler returns: exc_server passes
	 * it and deallocates nothing, and mach_msg_server_once destroys the
	 * request -- and the rights in it -- only when the handler answers
	 * something other than KERN_SUCCESS (libmach/mach_msg_server.c:100-115).
	 * It is asked here, at once, because "at once" is the question.
	 */
	arm_one_after_kr = thread_suspend(thread);

	/*
	 * If the kill did not take, do not answer KERN_SUCCESS on a thread
	 * that is still going to resume at the instruction that faulted: it
	 * would fault again, arrive here again, and the boot would spin
	 * printing nothing.  Repair the page instead, so the thread finishes
	 * and the summary below gets to report the failure in words.
	 */
	if (arm_one_kill_kr != KERN_SUCCESS)
		(void) vm_allocate(task, &fix, vm_page_size, FALSE);

	return KERN_SUCCESS;
}

kern_return_t
catch_exception_raise_state(mach_port_t exception_port, int exception,
			    exception_data_t code, mach_msg_type_number_t codeCnt,
			    int *flavor, thread_state_t old_state,
			    mach_msg_type_number_t old_stateCnt,
			    thread_state_t new_state,
			    mach_msg_type_number_t *new_stateCnt)
{
	(void) exception_port; (void) exception; (void) code; (void) codeCnt;
	(void) new_state; (void) new_stateCnt;
	if (arm_sixty_armed) {
		unsigned	i;

		arm_sixty_shown.flavor = *flavor;
		arm_sixty_shown.count = old_stateCnt;
		for (i = 0; i < old_stateCnt
			    && i < x86_64_THREAD_STATE_COUNT; i++)
			((natural_t *) &arm_sixty_shown.state)[i] =
			    ((natural_t *) old_state)[i];
	}
	return KERN_FAILURE;
}

kern_return_t
catch_exception_raise_state_identity(mach_port_t exception_port,
				     mach_port_t thread, mach_port_t task,
				     int exception, exception_data_t code,
				     mach_msg_type_number_t codeCnt,
				     int *flavor, thread_state_t old_state,
				     mach_msg_type_number_t old_stateCnt,
				     thread_state_t new_state,
				     mach_msg_type_number_t *new_stateCnt)
{
	(void) exception_port; (void) thread; (void) task; (void) exception;
	(void) code; (void) codeCnt; (void) flavor; (void) old_state;
	(void) old_stateCnt; (void) new_state; (void) new_stateCnt;
	return KERN_FAILURE;
}

static int
arm_one_terminate_in_exception(void)
{
	pthread_t	victim;
	kern_return_t	kr;
	const char	*after;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &exc_port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [1] mach_port_allocate failed (%d) — WRONG\n",
		       kr);
		return 0;
	}
	kr = mach_port_insert_right(mach_task_self(), exc_port, exc_port,
				    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [1] insert_right failed (%d) — WRONG\n", kr);
		return 0;
	}
	kr = task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS,
				      exc_port, EXCEPTION_DEFAULT,
				      THREAD_STATE_NONE);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [1] task_set_exception_ports failed (%d)"
		       " — WRONG\n", kr);
		return 0;
	}

	if (pthread_create(&victim, NULL, the_thread_that_gets_killed,
			   NULL) != 0) {
		printf("act_test: [1] pthread_create failed — WRONG\n");
		return 0;
	}

	/*
	 * One message.  mach_msg_server_once returns after demultiplexing
	 * exactly one, which is all this arm produces; a loop would leave the
	 * program with nothing to print.
	 */
	(void) mach_msg_server_once(exc_server, 4096, exc_port,
				    MACH_MSG_OPTION_NONE);

	if (!arm_one_handler_ran) {
		printf("act_test: [1] no exception arrived — WRONG\n");
		return 0;
	}
	if (arm_one_kill_kr != KERN_SUCCESS) {
		printf("act_test: [1] thread_terminate on a thread stopped in "
		       "exception_raise answered %d — WRONG\n",
		       (int) arm_one_kill_kr);
		return 0;
	}

	/*
	 * ── What the same name can answer after the kill, and in what order ──
	 *
	 * 🔴 THE PROPERTY, not the answers seen so far (#507): the kill took
	 * effect, so the name that answered KERN_SUCCESS to thread_terminate a
	 * moment ago no longer reaches a live thread.  Which answer says so
	 * depends only on how far the teardown the kill started has got when
	 * the question is asked, and the kernel's order is:
	 *
	 *   1. inside thread_terminate(), in THIS thread: the port stops naming
	 *      the thread (ipc_thr_act_disable_act_locked(), kobject IKOT_NONE),
	 *      and only then is the thread marked inactive
	 *      (act_disable_task_locked()).  Both under the thread's mutex, both
	 *      done before the call returns.  A question from here on converts
	 *      the name to no thread, and thread_suspend(THREAD_NULL) answers
	 *      KERN_INVALID_ARGUMENT.
	 *   2. the thread is freed and its port destroyed with it
	 *      (thread_free(), act_teardown(), ipc_thr_act_terminate()), by whichever
	 *      thread drops the last reference to it.  Normally that is the
	 *      reaper, once the killed thread has run its own end -- which may
	 *      be before or after thread_terminate returns to user mode.  But
	 *      THIS thread holds a reference through the kill
	 *      (syscall_thread_terminate(), which drops it last): if it is off
	 *      the processor before that while the other two finish, the free
	 *      is its own.  On one processor only an interrupt can put it
	 *      there, because x86-64 preempts in the kernel only on an
	 *      interrupt's return; a preemption on the way out of the trap
	 *      comes after that and leaves the free to the reaper.  On several
	 *      processors it can also block on the thread's mutex.  Either way the
	 *      name is dead, and the send is refused at copyin:
	 *      MACH_SEND_INVALID_DEST (ipc/ipc_kmsg.c:1576).  One event, not two
	 *      -- there is no moment when the thread is gone and the port
	 *      still alive.
	 *   2'. the port dying between copyin and the kernel's dispatch drops the
	 *      request on a dead port, and the stub answers MIG_SERVER_DIED.
	 *      Read from the code; no boot has shown it.
	 *
	 * The order only goes forward, so a question sees the stage it reached
	 * and never an earlier one.  Asked at once it is nearly always stage 1;
	 * a clock tick or the killed thread's priority can let the teardown
	 * finish first, and then it is stage 2 -- once in the 144 one-processor
	 * runs here and in none of the 202 on two or four, and once in five in
	 * the issue's first campaign (TCG, one processor).
	 *
	 * ⚠️ KERN_TERMINATED is what an INACTIVE thread answers
	 * (thread_suspend()), and this used to be the first of the two answers
	 * the arm accepted.  Step 1 makes it unreachable for a question asked
	 * after thread_terminate returns: by then the name reaches no
	 * thread, active or not.  So it is refused below as a CHANGE OF
	 * ORDER -- the kill still took effect, but the sequence written here is
	 * no longer the kernel's, and this is where that has to be noticed.
	 *
	 * KERN_SUCCESS is the one that would mean nothing happened, and it is
	 * the reason this is asked at all.
	 */
	switch (arm_one_after_kr) {
	case KERN_INVALID_ARGUMENT:
		after = "KERN_INVALID_ARGUMENT: the port no longer names a "
			"thread";
		break;
	case MACH_SEND_INVALID_DEST:
		after = "MACH_SEND_INVALID_DEST: the port itself is dead, the "
			"thread freed";
		break;
	case MIG_SERVER_DIED:
		after = "MIG_SERVER_DIED: the port died while the question was "
			"on its way";
		break;
	case KERN_TERMINATED:
		/* ⚠️ At most 256 bytes on the wire, CR and LF included: a longer
		 * line is written in two console holds and can be cut (#578). */
		printf("act_test: [1] the same name answered KERN_TERMINATED "
		       "after the kill: the kill took effect, but this test's "
		       "written order says no question asked after the kill can "
		       "reach an inactive thread — the order changed — "
		       "WRONG\n");
		return 0;
	default:
		printf("act_test: [1] after the kill the kernel still answered "
		       "%d for that thread — WRONG\n", (int) arm_one_after_kr);
		return 0;
	}

	/*
	 * ⚠️ No pthread_join.  The thread was destroyed by the kernel and
	 * libpthreads was never told, so its join word is never written and a
	 * join here would wait for it forever.  Reaping a Mach-terminated
	 * pthread is a libpthreads question, not this one.
	 *
	 * Nor is there a wait here for the thread to fail to run: whether it
	 * ever ran again is answered in main(), after the other two arms have
	 * given it several seconds of a live system to do it in.  A sleep
	 * spent watching for something that cannot happen is a sleep, not a
	 * measurement.
	 */
	printf("act_test: [1] a thread stopped inside exception_raise was "
	       "terminated, and the same name now answers %s — the task is "
	       "still here to say so\n", after);
	return 1;
}

/*
 * ── Arm two: abort a thread asleep in mach_msg ────────────────────────
 *
 * Same machinery, different ending.  thread_abort() installs the special
 * handler on a thread that is still ACTIVE, so special_handler() does not
 * end it -- it clears TH_ABORT and returns, and the interrupted call
 * comes back to ring 3 with MACH_RCV_INTERRUPTED.
 *
 * Worth its own arm because that return is the half ending the thread does
 * not cover: the thread has to get out of the kernel through the return path
 * and be alive on the other side.  A machine that only ever killed the thread
 * it interrupted would pass arm one and fail this.
 *
 * The way back that this arm and the next ask is the system call's own, in
 * syscall/entry.S, of a call that slept: it takes the thread's ASTs, and with
 * them the abort and the stop.  From #771 to #1078 a receive that had slept went
 * back by thread_exception_return(), and neither arm said anything of the other.
 * Of a call that did not sleep it is arm seventy-one that asks (#1017).
 */
static mach_port_t		arm_two_port;
static volatile mach_port_t	arm_two_thread;
static volatile int		arm_two_first_done;
static volatile int		arm_two_returned;
static volatile kern_return_t	arm_two_kr = -1;
static volatile kern_return_t	arm_two_again_kr = -1;

static void *
the_thread_that_gets_aborted(void *arg)
{
	struct roomy_msg	msg;

	(void) arg;

	arm_two_thread = mach_thread_self();

	/*
	 * No timeout, and nobody will ever send here: the only thing that can
	 * end this call is the abort.  A timeout would give the arm a second
	 * way to finish, and a test with two ways to pass reports on neither.
	 *
	 * ⚠️ MACH_RCV_INTERRUPT, and without it this arm reports a kernel
	 * defect that is not there.  libmach's mach_msg() RE-ISSUES the trap
	 * on MACH_RCV_INTERRUPTED -- see the loop in lib/libmach/mach_msg.c --
	 * so an aborted receive quietly becomes another receive and the thread
	 * is asleep again before the caller can see anything.  That is correct
	 * and deliberate: mach_msg() is defined to hide interruptions, and
	 * this flag is how a caller says it would rather be told.
	 *
	 * The first run of this test said "thread_abort never brought the
	 * thread out of mach_msg", which was true and was about the library.
	 */
	arm_two_kr = mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_INTERRUPT, 0,
			      sizeof msg, arm_two_port, MACH_MSG_TIMEOUT_NONE,
			      MACH_PORT_NULL);

	/*
	 * ⚠️ Told to STOP ABORTING before the second receive, and this flag is
	 * the whole reason the two are separate.
	 *
	 * The retry loop in the arm below fires thread_abort() until the thread
	 * reports back.  With one flag set after both receives, that loop was
	 * still firing during the second one -- which then returned
	 * MACH_RCV_INTERRUPTED because it had genuinely been interrupted, and
	 * the test read that as TH_ABORT surviving.  A test that keeps doing
	 * the thing it is checking for cannot check for it.
	 */
	arm_two_first_done = 1;

	/*
	 * ⚠️ And then sleep ONCE MORE, which is the observation that names the
	 * cause rather than the symptom.
	 *
	 * Clearing TH_ABORT is the first thing special_handler() does, and
	 * special_handler() runs off an AST on the way back to ring 3.  So if
	 * the return path never takes its ASTs, the bit survives the abort --
	 * and a surviving TH_ABORT makes every LATER wait this thread performs
	 * return THREAD_INTERRUPTED at once, for ever.
	 *
	 * The two hypotheses therefore predict two different VALUES from the
	 * receive below, not the presence or absence of one: MACH_RCV_TIMED_OUT
	 * if the abort was consumed, MACH_RCV_INTERRUPTED if it was not.  A
	 * test that only checked the first receive could not tell them apart,
	 * because both of them pass it.
	 */
	arm_two_again_kr = mach_msg(&msg.h,
				    MACH_RCV_MSG | MACH_RCV_INTERRUPT
				    | MACH_RCV_TIMEOUT,
				    0, sizeof msg, arm_two_port, 300,
				    MACH_PORT_NULL);
	arm_two_returned = 1;
	return NULL;
}

static int
arm_two_abort_in_mach_msg(void)
{
	pthread_t	victim;
	kern_return_t	kr;
	int		i;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &arm_two_port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [2] mach_port_allocate failed (%d) — WRONG\n",
		       kr);
		return 0;
	}

	if (pthread_create(&victim, NULL, the_thread_that_gets_aborted,
			   NULL) != 0) {
		printf("act_test: [2] pthread_create failed — WRONG\n");
		return 0;
	}

	for (i = 0; i < PATIENCE && arm_two_thread == MACH_PORT_NULL; i++)
		nap(100);
	if (arm_two_thread == MACH_PORT_NULL) {
		printf("act_test: [2] the thread never published its port "
		       "— WRONG\n");
		return 0;
	}

	/*
	 * ⚠️ Asked more than once, and that is not impatience.
	 *
	 * thread_abort() interrupts a wait that is ALREADY outstanding: it
	 * calls clear_wait(), which does nothing at all to a thread that has
	 * published its port but has not reached assert_wait() yet.  A single
	 * abort fired into that window is lost and the thread sleeps forever
	 * -- a hang, which is the one failure a boot log cannot tell apart
	 * from a kernel that is merely slow.  Retrying costs a few messages
	 * and removes the race from the test rather than from the kernel,
	 * which is where it belongs: the kernel's contract here is "interrupt
	 * a waiting thread", not "remember that somebody wanted to".
	 */
	for (i = 0; i < PATIENCE && !arm_two_first_done; i++) {
		(void) thread_abort(arm_two_thread);
		nap(100);
	}

	for (i = 0; i < PATIENCE && !arm_two_returned; i++)
		nap(100);

	if (!arm_two_returned) {
		printf("act_test: [2] thread_abort never brought the thread "
		       "out of mach_msg — WRONG\n");
		return 0;
	}

	(void) pthread_join(victim, NULL);

	if (arm_two_kr != MACH_RCV_INTERRUPTED) {
		printf("act_test: [2] the aborted mach_msg returned 0x%x, not "
		       "MACH_RCV_INTERRUPTED — WRONG\n", (int) arm_two_kr);
		return 0;
	}

	if (arm_two_again_kr != MACH_RCV_TIMED_OUT) {
		printf("act_test: [2] the thread's NEXT receive answered 0x%x "
		       "instead of timing out (0x%x)%s — WRONG\n",
		       (int) arm_two_again_kr, MACH_RCV_TIMED_OUT,
		       (arm_two_again_kr == MACH_RCV_INTERRUPTED)
		       ? ": TH_ABORT outlived the abort, so the return path "
			 "never ran its handlers" : "");
		return 0;
	}

	printf("act_test: [2] a thread asleep in mach_msg was aborted, came "
	       "back with MACH_RCV_INTERRUPTED, and its next sleep timed out "
	       "normally — the abort was consumed, not left behind\n");
	return 1;
}

/*
 * ── Arm three: suspend one, then let it go ────────────────────────────
 *
 * The third route through special_handler(): the thread is active and not
 * aborted, but its suspend_count is up, so the handler parks it on
 * &suspend_count and does not return until somebody resumes it.
 *
 * What makes this arm a measurement rather than a formality is the message
 * sent WHILE the thread is suspended.  A receive that is merely slow and a
 * receive that is genuinely stopped look identical from outside -- unless
 * something the thread would certainly have taken is put in front of it and
 * it does not take it.  So: suspend, send, wait, and require silence; then
 * resume, and require the message.
 */
static mach_port_t		arm_three_port;
static volatile mach_port_t	arm_three_thread;
static volatile int		arm_three_got;
static volatile int		arm_three_ran;
static volatile kern_return_t	arm_three_kr = -1;

static void *
the_thread_that_gets_suspended(void *arg)
{
	struct roomy_msg	msg;

	(void) arg;

	/*
	 * ⚠️ Set BEFORE the port is asked for.  "The port never appeared" has
	 * two causes -- a thread that never ran, and a thread that ran and got
	 * MACH_PORT_NULL back -- and they are the same silence.  This flag is
	 * what makes them two different observations.
	 */
	arm_three_ran = 1;
	arm_three_thread = mach_thread_self();

	/*
	 * ⚠️ NOT MACH_RCV_INTERRUPT, unlike the arm above, and the difference
	 * is the question each one asks.  Arm two wants to see the
	 * interruption; this one wants the ordinary shape -- a thread in the
	 * receive libmach re-issues, which is what every server in the system
	 * is sitting in.  Being suspended must work on THAT thread, not only
	 * on one that asked to be told.
	 */
	arm_three_kr = mach_msg(&msg.h, MACH_RCV_MSG, 0, sizeof msg,
				arm_three_port, MACH_MSG_TIMEOUT_NONE,
				MACH_PORT_NULL);
	if (arm_three_kr == MACH_MSG_SUCCESS)
		arm_three_got = 1;
	return NULL;
}

static int
arm_three_suspend_in_mach_msg(void)
{
	pthread_t		victim;
	mach_msg_header_t	msg;
	mach_port_t		send;
	kern_return_t		kr;
	kern_return_t		slept = -1;
	int			i;
	int			slept_through_it;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &arm_three_port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [3] mach_port_allocate failed (%d) — WRONG\n",
		       kr);
		return 0;
	}
	kr = mach_port_insert_right(mach_task_self(), arm_three_port,
				    arm_three_port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [3] insert_right failed (%d) — WRONG\n", kr);
		return 0;
	}
	send = arm_three_port;

	if (pthread_create(&victim, NULL, the_thread_that_gets_suspended,
			   NULL) != 0) {
		printf("act_test: [3] pthread_create failed — WRONG\n");
		return 0;
	}

	for (i = 0; i < PATIENCE && arm_three_thread == MACH_PORT_NULL; i++)
		slept = nap(100);
	if (arm_three_thread == MACH_PORT_NULL) {
		printf("act_test: [3] no port after %d naps: the thread %s, "
		       "and the last nap answered 0x%x (0x%x is a nap that "
		       "worked) — WRONG\n", i,
		       /* not judged here (#839) */
		       arm_three_ran ? "RAN" : "never ran",
		       (int) slept, MACH_RCV_TIMED_OUT);
		return 0;
	}

	/*
	 * Let it reach the receive.  Unlike the abort above, a suspend does
	 * not need the thread to be waiting already -- suspend_count is state,
	 * and the handler runs on the way to ring 3 whenever that is -- so one
	 * call is enough and no retry loop is needed.
	 */
	nap(300);

	kr = thread_suspend(arm_three_thread);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [3] thread_suspend answered %d — WRONG\n", kr);
		return 0;
	}

	msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	msg.msgh_size = sizeof msg;
	msg.msgh_remote_port = send;
	msg.msgh_local_port = MACH_PORT_NULL;
	msg.msgh_id = 475;
	kr = mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS) {
		printf("act_test: [3] the send answered 0x%x — WRONG\n",
		       (int) kr);
		return 0;
	}

	/*
	 * The message is queued and the thread is the only receiver.  If it is
	 * really stopped it cannot have taken it; if thread_suspend answered
	 * KERN_SUCCESS on a thread that kept running, it has.
	 */
	nap(500);
	slept_through_it = !arm_three_got;

	kr = thread_resume(arm_three_thread);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [3] thread_resume answered %d — WRONG\n", kr);
		return 0;
	}

	for (i = 0; i < PATIENCE && !arm_three_got; i++)
		nap(100);

	if (!arm_three_got) {
		printf("act_test: [3] the resumed thread never took the "
		       "message, its receive standing at 0x%x — WRONG\n",
		       (int) arm_three_kr);
		return 0;
	}

	(void) pthread_join(victim, NULL);

	if (!slept_through_it) {
		printf("act_test: [3] the suspended thread took a message "
		       "while it was supposed to be stopped — WRONG\n");
		return 0;
	}

	printf("act_test: [3] a thread asleep in mach_msg was suspended, did "
	       "not take a message queued under it, and took it on resume\n");
	return 1;
}

/* ----------------------------------------------------------------
 * Arm five: what a Mach trap leaves in the registers it destroys (#474)
 * ---------------------------------------------------------------- */

/*
 * ⚠️ Arm four catches this by luck; this one catches it on purpose.
 *
 * The syscall contract declares rdi, rsi, rdx, rcx, r8, r9, r10, r11 and rax
 * destroyed, and the entry honours that by not SAVING them.  The way out owes
 * the other half: "destroyed" tells the CALLER it may not read them, it does
 * not license the kernel to leave its own values there -- and SYSRET hands
 * every one of them to ring 3.
 *
 * Three of the eight legitimately carry something out: rax is the answer, and
 * rcx and r11 are what SYSRET resumes from, both read back out of the frame
 * and so ring 3's own.  These six are the ones with nothing to say.
 *
 * 🔥 Arm four found this only when the leaked value happened to be a
 * high-half address AND survived in the register until a later trap saved it
 * into the frame -- one boot in thirty.  The leak itself is on EVERY return.
 * So this arm reads the six registers directly, immediately after a trap,
 * many times: a kernel that leaks cannot get through the loop.
 *
 * ⚠️ It tests for a KERNEL ADDRESS and not for zero.  Zero is how this kernel
 * happens to clean up today; a high-half value in a register a user program
 * just read is the finding, whatever the cleanup looks like.
 */
static int
arm_five_registers_a_trap_leaves(void)
{
	unsigned long long	r[6];
	unsigned long long	bad = 0;
	const char		*name = 0;
	static const char *const nm[6] = {
		"rdi", "rsi", "rdx", "r8", "r9", "r10"
	};
	int			i, j;

	for (i = 0; i < 128 && bad == 0; i++) {
		mach_port_t	self;

		/*
		 * A trap whose registers afterwards came from the kernel and
		 * not from the call.  The asm block reads them before anything
		 * else can touch them -- there is no C between the two.
		 *
		 * ⚠️ And the right is GIVEN BACK.  mach_thread_self() hands out
		 * a send right on every call; the first version of this arm
		 * took five hundred and twelve and released none, and the task
		 * that followed it in the bundle -- fault_test -- stopped
		 * finishing.  A test that damages the machine it is measuring
		 * is not measuring the machine.
		 */
		self = mach_thread_self();

		__asm__ __volatile__(
			"movq %%rdi, %0\n\t"
			"movq %%rsi, %1\n\t"
			"movq %%rdx, %2\n\t"
			"movq %%r8,  %3\n\t"
			"movq %%r9,  %4\n\t"
			"movq %%r10, %5"
			: "=m"(r[0]), "=m"(r[1]), "=m"(r[2]),
			  "=m"(r[3]), "=m"(r[4]), "=m"(r[5])
			:
			: "memory");

		for (j = 0; j < 6; j++)
			if ((r[j] >> 63) != 0) {
				bad = r[j];
				name = nm[j];
				break;
			}

		(void) mach_port_deallocate(mach_task_self(), self);
	}

	if (bad != 0) {
		printf("act_test: [5] %s came back from a Mach trap holding "
		       "0x%llx — a kernel address in a register ring 3 can "
		       "read — WRONG\n", name, bad);
		return 0;
	}

	printf("act_test: [5] 128 returns from a Mach trap and not one of "
	       "rdi/rsi/rdx/r8/r9/r10 came back holding a kernel address — "
	       "what the contract calls destroyed is not the kernel's to "
	       "leave behind\n");
	return 1;
}


/*
 * ── Arm four: ask a thread that is inside the kernel what it was doing ─
 *
 * A debugger stops a thread and reads its registers.  The thread it stops is
 * almost never in ring 3 at that moment -- it is asleep in mach_msg, which is
 * where a server thread spends its life -- so "the registers of a thread
 * inside a Mach trap" is the ordinary case rather than the awkward one.
 *
 * thread_get_state() answers out of `pcb->user', the frame reserved at the top
 * of the thread's kernel stack.  On this machine the SYSCALL entry does not
 * honour that reservation: it takes %rsp from the stack TOP and runs its C
 * frames straight down through the 176 bytes the frame occupies (#474).  So
 * the answer is kernel stack contents, reported with KERN_SUCCESS.
 *
 * ⚠️ What is checked is cs and ss, and not the general registers, because
 * only the selectors have an answer this test can know in advance.  A thread
 * in ring 3 has cs = 0x2b and ss = 0x23 -- imposed by the kernel, never the
 * thread's to choose -- so anything else is not a ring-3 context at all.
 * Checking rip or rsp would mean predicting where libmach's mach_msg sits.
 *
 * ⚠️ And it is a DISCLOSURE as much as a wrong answer: those bytes are the
 * kernel's own stack, handed to ring 3 through a call that reports success.
 */
static volatile mach_port_t	arm_four_thread;
static mach_port_t		arm_four_port;

static void *
the_thread_that_gets_inspected(void *arg)
{
	struct roomy_msg	msg;

	(void) arg;

	arm_four_thread = mach_thread_self();

	/*
	 * Parked here for the rest of the run.  Nothing sends to this port and
	 * nothing interrupts it: the arm wants a thread that is definitely
	 * inside the trap while it is being asked about, and a receive that
	 * could end on its own would be a thread that might not be.
	 */
	(void) mach_msg(&msg.h, MACH_RCV_MSG, 0, sizeof msg, arm_four_port,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	return NULL;
}

static int
arm_four_state_of_a_thread_in_a_trap(void)
{
	pthread_t			victim;
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	kern_return_t			kr;
	int				i;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &arm_four_port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [4] mach_port_allocate failed (%d) — WRONG\n",
		       kr);
		return 0;
	}

	if (pthread_create(&victim, NULL, the_thread_that_gets_inspected,
			   NULL) != 0) {
		printf("act_test: [4] pthread_create failed — WRONG\n");
		return 0;
	}

	for (i = 0; i < PATIENCE && arm_four_thread == MACH_PORT_NULL; i++)
		nap(100);
	if (arm_four_thread == MACH_PORT_NULL) {
		printf("act_test: [4] the thread never published its port "
		       "— WRONG\n");
		return 0;
	}

	/* Let it reach the receive and settle inside the trap. */
	nap(400);

	/*
	 * Suspended first, because that is what a debugger does and because an
	 * unsuspended thread could in principle be anywhere.  thread_suspend()
	 * returns once the thread has stopped, so what is read below is a
	 * thread that is stopped inside mach_msg.
	 */
	kr = thread_suspend(arm_four_thread);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [4] thread_suspend answered %d — WRONG\n", kr);
		return 0;
	}

	kr = thread_get_state(arm_four_thread, x86_64_THREAD_STATE,
			      (thread_state_t) &state, &count);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [4] thread_get_state answered %d — WRONG\n",
		       kr);
		(void) thread_resume(arm_four_thread);
		return 0;
	}

	(void) thread_resume(arm_four_thread);

	if (state.cs != 0x2bULL || state.ss != 0x23ULL) {
		printf("act_test: [4] a thread stopped inside mach_msg reports "
		       "cs 0x%llx ss 0x%llx, not 0x2b/0x23 — its saved frame is "
		       "kernel stack, and rip reads 0x%llx rsp 0x%llx — WRONG\n",
		       (unsigned long long) state.cs,
		       (unsigned long long) state.ss,
		       (unsigned long long) state.rip,
		       (unsigned long long) state.rsp);
		return 0;
	}

	/*
	 * ⚠️ And no general register may hold a KERNEL address.
	 *
	 * The selectors above say the frame describes ring 3; this says the
	 * rest of it is not the kernel's own stack.  The syscall entry does not
	 * fill the fifteen general registers -- the contract declares them
	 * destroyed -- so they hold whatever was there before, and
	 * thread_get_state() hands that over with KERN_SUCCESS.
	 *
	 * ⚠️ Two different defects have made this arm fire, and they are worth
	 * keeping apart.  The first was the frame overlapping the syscall's own
	 * C frames, so the bytes were literally kernel stack; that is what #474
	 * was opened for.  The second was the RETURN path handing the kernel's
	 * registers back to ring 3, which then arrived here through a later
	 * trap that saved them faithfully -- a correct frame with one wrong
	 * register.  The fifth arm catches the second on purpose; this one
	 * caught it one boot in thirty.
	 *
	 * The test is the upper half of the address space rather than a
	 * particular value, because what the kernel puts there is not
	 * predictable and does not need to be: any canonical high-half address
	 * in a register a user program just read is a kernel address it now
	 * knows, and that is the whole of the finding.  Checking for zeroes
	 * instead would be checking how the kernel cleans up rather than
	 * whether anything leaked.
	 */
	{
		const unsigned long long	*r = (const unsigned long long *) &state;
		const char			*name[16] = {
			"rax","rbx","rcx","rdx","rdi","rsi","rbp","rsp",
			"r8","r9","r10","r11","r12","r13","r14","r15"
		};
		int	i;

		for (i = 0; i < 16; i++) {
			if (r[i] < 0xffff800000000000ULL)
				continue;
			printf("act_test: [4] %s holds 0x%llx — a kernel address, "
			       "read out of the thread's saved frame by a call "
			       "that succeeded — WRONG\n", name[i], r[i]);
			return 0;
		}
	}

	printf("act_test: [4] a thread stopped inside mach_msg reports its own "
	       "ring-3 context: cs 0x%llx ss 0x%llx rip 0x%llx rsp 0x%llx, and "
	       "no general register holds a kernel address\n",
	       (unsigned long long) state.cs, (unsigned long long) state.ss,
	       (unsigned long long) state.rip, (unsigned long long) state.rsp);
	return 1;
}

/* ----------------------------------------------------------------
 * Arm six: returning a thread to an address the machine cannot resume (#411)
 * ---------------------------------------------------------------- */

/*
 * 🔥 One bit past the top of the canonical lower half.
 *
 * Not a kernel address and not garbage: bit 47 set with bits 63:48 clear is
 * the first value the processor refuses to load into %rip, and it is refused
 * for what it IS rather than for what is mapped there.  A test that used a
 * plausible-looking pointer would be indistinguishable from an ordinary page
 * fault, which is a different arm's subject.
 */
#define NONCANONICAL	((unsigned long long) 0x0000800000000000ULL)

static mach_port_t		arm_six_port;

/* CPUID leaf 0 is unprivileged and needs no library. */
static void
cpu_vendor(char out[13])
{
	unsigned int	a, b, c, d;

	__asm__ __volatile__("cpuid"
			     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			     : "a"(0));
	((unsigned int *) out)[0] = b;
	((unsigned int *) out)[1] = d;
	((unsigned int *) out)[2] = c;
	out[12] = '\0';
}

/* Whether this is TCG's processor, by the name a hypervisor gives itself. */
static int
under_tcg(void)
{
	unsigned int	a, b, c, d;

	__asm__ __volatile__("cpuid"
			     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			     : "a"(1), "c"(0));
	if ((c & (1U << 31)) == 0)
		return 0;		/* nobody's guest */
	__asm__ __volatile__("cpuid"
			     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			     : "a"(0x40000000), "c"(0));
	return b == 0x54474354 && c == 0x43544743 && d == 0x47435447;
}

/*
 * 🔥 What a pass of arms six, seventeen and eighteen MEANS, and where (#1123).
 *
 * The three have a thread go back to ring 3 at an address that no processor
 * resumes at, and each goes by IRETQ: one that is started there, one that was
 * stopped in an interrupt, and, since #1198, one that was given its registers
 * in a system call.  IRETQ refuses the address at CPL 0, on Intel's processors
 * and on AMD's, so the kernel looks at it first and gives the thread the fault
 * itself (#780).  A kernel that does not look stops there: that is what passing
 * shows, on either vendor's processor, under KVM as on the metal.
 *
 * ⚠️ Not under TCG, whose IRETQ takes the address (#518): the thread's next
 * fetch faults in ring 3, and the same exception comes to the same thread
 * whether the kernel has looked or not.  There the arm says NOT ASKED.
 *
 * It was SYSRET that these lines spoke of, and of whose processor it was: with
 * such an address SYSRET faults in ring 0 on Intel's and in ring 3 on AMD's,
 * and arm six went back by it.  No arm does any more.  The check before SYSRET
 * is asked by ablations/411-canonical.patch, over a widen that brings it one.
 */
static int
looked_before_iretq(const char *tag)
{
	if (!under_tcg())
		return 1;
	printf("act_test: %s NOT ASKED — whether the kernel looked at that "
	       "address: this is TCG, whose iretq takes it, and the thread "
	       "faults in ring 3 all the same (#518, #1123)\n", tag);
	return -1;
}

static void *
the_thread_that_returns_badly(void *arg)
{
	struct roomy_msg	msg;

	(void) arg;

	arm_six_thread = mach_thread_self();

	/*
	 * ⚠️ A receive that WILL be satisfied, unlike arm four's.  The point of
	 * this arm is the ordinary way out of a Mach trap -- the syscall return
	 * path, with the frame this thread arrived with -- so the trap has to
	 * end the way traps normally end.  thread_abort() would get the thread
	 * out too and would be testing the special handler instead (arm two).
	 */
	(void) mach_msg(&msg.h, MACH_RCV_MSG, 0, sizeof msg, arm_six_port,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);

	/*
	 * Not reached on any kernel: this thread was told to resume at an
	 * address that cannot be resumed at.  If it IS reached, the state was
	 * never installed and the arm is measuring nothing -- which the summary
	 * has to be able to say, so the flag is set rather than the thread
	 * quietly returning.
	 */
	arm_six_named_the_victim = -1;
	return NULL;
}

/*
 * 🔥 What a user program can do to the machine with one register.
 *
 * SYSRET on Intel parts faults when %rcx is not canonical -- AFTER loading the
 * user's stack pointer and BEFORE leaving ring 0, so the fault handler runs at
 * CPL 0 on a stack the caller chose: that is CVE-2012-0217.  IRETQ refuses the
 * address as well, at CPL 0 and on the stack that it stands on.  So neither is
 * tried: every way back to ring 3 looks at the address, and gives the thread
 * the fault that it would have had there.
 *
 * This arm makes one of them find such an address, deliberately, through the
 * plainest route there is: suspend a thread that is inside a Mach trap, write a
 * non-canonical rip into the frame it will return through, and let the trap
 * finish.  `thread_set_state' is an ordinary right on an ordinary thread -- a
 * debugger does this all day -- so nothing here is privileged.
 *
 * 🔴 IT DID SAY "the outcome is the same under TCG and under KVM", AND THAT
 * WAS FALSE.  It was measured, and the two disagreed completely: under KVM the
 * kernel halted, and under TCG the arm reported a pass without the path ever
 * being reached, because TCG does not raise the #GP that IRETQ owes a
 * non-canonical target.  For as long as that sentence stood, nobody ran this
 * arm anywhere it could fail -- and the halt it was written to catch was
 * reachable by any task with a thread of its own (#518).
 *
 * 🔑 A test's description of where it has run is part of the test: under TCG the
 * arm says now what it does not show (looked_before_iretq(), above).
 *
 * 🔥 And the expected end is not "no fault".  What has to be true is that the
 * fault belongs to the thread that asked for it: an exception delivered to the
 * task, and a machine still running afterwards.
 */
static int
arm_six_non_canonical_return(void)
{
	pthread_t			victim;
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	kern_return_t			kr;
	struct roomy_msg		wake;
	union {
		mach_msg_header_t	h;
		char			room[4096];
	} req, rep;
	char				vendor[13];
	int				i;

	cpu_vendor(vendor);

	if (exc_port == MACH_PORT_NULL) {
		printf("act_test: [6] no exception port — arm one did not get "
		       "far enough for this arm to mean anything — WRONG\n");
		return 0;
	}

	/*
	 * ⚠️ BAD_INSTRUCTION and not BAD_ACCESS: a general protection is what
	 * the processor raises here, and the kernel maps that vector to
	 * EXC_BAD_INSTRUCTION with EXC_X86_64_GPFLT.  Arm one's BAD_ACCESS
	 * registration is left alone -- this adds a mask, it does not replace
	 * the port.
	 */
	kr = task_set_exception_ports(mach_task_self(),
				      EXC_MASK_BAD_INSTRUCTION, exc_port,
				      EXCEPTION_DEFAULT, THREAD_STATE_NONE);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [6] task_set_exception_ports failed (%d)"
		       " — WRONG\n", kr);
		return 0;
	}

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&arm_six_port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [6] mach_port_allocate failed (%d) — WRONG\n",
		       kr);
		return 0;
	}
	kr = mach_port_insert_right(mach_task_self(), arm_six_port,
				    arm_six_port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [6] insert_right failed (%d) — WRONG\n", kr);
		return 0;
	}

	if (pthread_create(&victim, NULL, the_thread_that_returns_badly,
			   NULL) != 0) {
		printf("act_test: [6] pthread_create failed — WRONG\n");
		return 0;
	}

	for (i = 0; i < PATIENCE && arm_six_thread == MACH_PORT_NULL; i++)
		nap(100);
	if (arm_six_thread == MACH_PORT_NULL) {
		printf("act_test: [6] the thread never published its port "
		       "— WRONG\n");
		return 0;
	}
	nap(400);

	kr = thread_suspend(arm_six_thread);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [6] thread_suspend answered %d — WRONG\n", kr);
		return 0;
	}

	kr = thread_get_state(arm_six_thread, x86_64_THREAD_STATE,
			      (thread_state_t) &state, &count);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [6] thread_get_state answered %d — WRONG\n",
		       kr);
		(void) thread_resume(arm_six_thread);
		return 0;
	}

	/*
	 * ⚠️ Asked before poisoning it.  If the frame did not describe ring 3
	 * to begin with, everything below is being done to something other than
	 * a user context and a passing result would mean nothing.  Arm four
	 * makes this its whole subject; here it is the precondition.
	 */
	if (state.cs != 0x2bULL || state.ss != 0x23ULL) {
		printf("act_test: [6] the thread's frame is not a ring-3 one "
		       "(cs 0x%llx ss 0x%llx) — nothing to poison — WRONG\n",
		       (unsigned long long) state.cs,
		       (unsigned long long) state.ss);
		(void) thread_resume(arm_six_thread);
		return 0;
	}

	state.rip = NONCANONICAL;
	kr = thread_set_state(arm_six_thread, x86_64_THREAD_STATE,
			      (thread_state_t) &state, count);
	if (kr != KERN_SUCCESS) {
		/*
		 * ⚠️ Not a pass.  Refusing the state IS a defensible answer to
		 * this hazard -- but it is a different one from the look on the
		 * way out, it would leave that look unasked, and it is not what
		 * this kernel claims to do.  Reported as itself.
		 */
		printf("act_test: [6] thread_set_state refused a non-canonical "
		       "rip with %d — the look on the way out is left unasked "
		       "— WRONG\n", kr);
		(void) thread_resume(arm_six_thread);
		return 0;
	}

	arm_six_armed = 1;

	/*
	 * 🔥 Announced BEFORE it is provoked, and this line is not decoration.
	 *
	 * If the kernel takes the general protection on its own iretq and stops
	 * the machine, nothing after this point prints -- not this arm's
	 * verdict, not the summary, not the tasks that come after this one in
	 * the bundle.  A boot log ending here says exactly what was being done
	 * when it ended.  A boot log ending in silence would have cost a day.
	 */
	printf("act_test: [6] resuming a thread whose frame says rip 0x%llx "
	       "(cpu %s); if the machine stops here, that is the answer\n",
	       NONCANONICAL, vendor);

	/*
	 * The receive is satisfied rather than interrupted, so the thread
	 * leaves the trap the way every thread leaves a trap.
	 */
	wake.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	wake.h.msgh_size = sizeof wake.h;
	wake.h.msgh_remote_port = arm_six_port;
	wake.h.msgh_local_port = MACH_PORT_NULL;
	wake.h.msgh_id = 0;
	kr = mach_msg(&wake.h, MACH_SEND_MSG, sizeof wake.h, 0,
		      MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [6] could not wake the thread (%d) — WRONG\n",
		       kr);
		(void) thread_resume(arm_six_thread);
		return 0;
	}

	(void) thread_resume(arm_six_thread);

	/*
	 * ⚠️ A receive with a bound, not mach_msg_server_once.
	 *
	 * The server helper has no timeout, so on a kernel that delivers
	 * nothing this arm would wait forever and take the summary of the five
	 * arms before it down with it.  A new arm must not be able to hide the
	 * ones that already passed.
	 */
	kr = mach_msg(&req.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof req,
		      exc_port, 4000, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [6] no exception arrived within four seconds "
		       "(%d) — the thread was resumed at an address that cannot "
		       "be resumed at and the kernel said nothing — WRONG\n", kr);
		return 0;
	}

	(void) exc_server(&req.h, &rep.h);
	if (rep.h.msgh_remote_port != MACH_PORT_NULL)
		(void) mach_msg(&rep.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
				rep.h.msgh_size, 0, MACH_PORT_NULL, 1000,
				MACH_PORT_NULL);

	(void) mach_port_destroy(mach_task_self(), arm_six_port);
	(void) mach_port_deallocate(mach_task_self(), arm_six_thread);

	if (arm_six_named_the_victim == -1) {
		printf("act_test: [6] the thread returned from its trap and ran "
		       "on — the frame it resumed through was not the one that "
		       "was written — WRONG\n");
		return 0;
	}
	if (!arm_six_named_the_victim) {
		printf("act_test: [6] the exception named a thread that is not "
		       "the one that was poisoned — WRONG\n");
		return 0;
	}
	if (arm_six_exception != EXC_BAD_INSTRUCTION) {
		printf("act_test: [6] the exception was %d, not "
		       "EXC_BAD_INSTRUCTION (%d) — WRONG\n",
		       arm_six_exception, EXC_BAD_INSTRUCTION);
		return 0;
	}

	printf("act_test: [6] a thread told to resume at 0x%llx raised "
	       "EXC_BAD_INSTRUCTION code %d against itself, and the machine is "
	       "still running to say so — cpu %s\n",
	       NONCANONICAL, arm_six_code, vendor);
	return looked_before_iretq("[6]");
}

/* ----------------------------------------------------------------
 * Arm seven: suspend a thread that lives in page faults (#603)
 * ----------------------------------------------------------------
 *
 * The arms above stop a thread inside a system call or an exception, and both
 * of those leave the kernel through a path that takes pending ASTs.  A page
 * fault the kernel resolves never reaches the task: vm_fault() maps the page
 * and the instruction runs again -- and on x86-64 that return did not look at
 * ASTs.  A thread suspended while inside one went back to its own code and ran
 * on, to the next tick taken in ring 3 or its next system call, with
 * thread_suspend() long since answered.
 *
 * The thread below does nothing but take such faults: it touches a fresh page,
 * counts it, touches the next, a megabyte at a time, allocated and given back
 * with a system call at each end.  A system call's own check is therefore at
 * most ARM7_PAGES touches away.
 *
 * ⚠️ The count inside the call includes the time before the request reaches
 * the thread -- the system call into the kernel, and the interrupt to the
 * other processor -- in which it is entitled to run.  At several processors
 * under TCG that was up to 49 pages with every fix in, against a threshold of
 * 16, and a 256-page batch let a thread that ran on show no more than 256.
 * So the batch is 4096 pages and the threshold 256: what a thread that runs
 * on reaches is bounded by the batch, what one that stops reaches is bounded
 * by time, and a larger batch moves only the first.  And the same count is
 * taken around a call of the same shape that stops nothing -- thread_info()
 * on the same thread -- and printed beside it, so the line says how much of
 * what it counted was that time.
 *
 * ⚠️ Counted DURING thread_suspend(), from just before the call to its
 * answer -- not after it.  thread_suspend() ends in thread_wait(), which
 * returns only once the thread is no longer running, so a count taken after
 * the answer is zero whether the thread stopped at once or ran on to the end
 * of its megabyte first: the first version of this arm counted there, and
 * passed on the kernel it was written to fail.  What the defect costs is the
 * user code run between nudge() and the parking -- nudge() promises none --
 * and that is inside the call.  One that stops touches at most the page it
 * was in the middle of; one that runs on reaches the end of its megabyte.  And
 * after the answer, nothing at all, whichever it was.
 *
 * 🔴 (07/10) BUT THE COUNT INSIDE THE CALL IS NOT THE STOP'S LATENCY.  It
 * also holds the time before the stop is asked: the call's way into the
 * kernel, and whatever keeps the asker from getting there -- a processor
 * the host stops under TCG, or a quantum given to another thread.  With a
 * 20 ms wait put in thread_suspend() before the asking, the stop path
 * untouched, this arm failed in 4 boots of 4 at up to 4096 pages, and the
 * kernel saw every stop within two faults of its asking; three boots under
 * TCG on GitHub had failed it at 258 to 301 pages, about a tick of faults.
 * So the count is printed, and the stop is judged by the kernel, which
 * counts from the asking: the thread_suspend line of the special handler in
 * kern/thread_act.c, WRONG past two faults.  What is still judged here is the
 * promise thread_suspend() makes to its caller: nothing after its answer.
 *
 * ⚠️ And this arm sees that promise broken only when the stop is late as
 * well.  With thread_wait() taken out of thread_suspend() and the stop as
 * prompt as the fix makes it, the thread stopped within 1 to 4 pages of the
 * asking, before this thread read its count, in 4 boots of 4; with the stop
 * held late too, the arm said WRONG in 18 to 20 rounds of 20, in 4 boots of
 * 4 (ablations/603-suspend-no-wait.patch).
 */
#define	ARM7_PAGES	4096
#define	ARM7_ROUNDS	20
#define	ARM7_RAN_ON	256	/* rounds past it are counted and printed */

static volatile mach_port_t	arm_seven_thread;
static volatile unsigned long	arm_seven_touches;
static volatile int		arm_seven_stop;
static volatile kern_return_t	arm_seven_kr = KERN_SUCCESS;

static void *
the_thread_that_lives_in_page_faults(void *arg)
{
	(void) arg;

	arm_seven_thread = mach_thread_self();
	while (!arm_seven_stop) {
		vm_address_t	base = 0;
		unsigned	i;

		arm_seven_kr = vm_allocate(mach_task_self(), &base,
					   ARM7_PAGES * vm_page_size, TRUE);
		if (arm_seven_kr != KERN_SUCCESS)
			break;
		for (i = 0; i < ARM7_PAGES && !arm_seven_stop; i++) {
			((volatile char *) base)[i * vm_page_size] = 1;
			arm_seven_touches++;
		}
		(void) vm_deallocate(mach_task_self(), base,
				     ARM7_PAGES * vm_page_size);
	}
	return NULL;
}

static int
arm_seven_suspend_in_page_faults(void)
{
	pthread_t	victim;
	unsigned long	asked, answered, later, most = 0, yardstick = 0;
	int		i, round, ran_on = 0, ran_after = 0;
	kern_return_t	kr;

	if (pthread_create(&victim, NULL, the_thread_that_lives_in_page_faults,
			   NULL) != 0) {
		printf("act_test: [7] pthread_create failed — WRONG\n");
		return 0;
	}
	for (i = 0; i < PATIENCE && arm_seven_touches == 0; i++)
		nap(100);
	if (arm_seven_touches == 0) {
		printf("act_test: [7] the thread never touched a page, its "
		       "vm_allocate answering %d — WRONG\n", (int) arm_seven_kr);
		arm_seven_stop = 1;
		return 0;
	}

	for (round = 0; round < ARM7_ROUNDS; round++) {
		struct thread_basic_info	info;
		mach_msg_type_number_t		count = THREAD_BASIC_INFO_COUNT;

		asked = arm_seven_touches;
		(void) thread_info(arm_seven_thread, THREAD_BASIC_INFO,
				   (thread_info_t) &info, &count);
		answered = arm_seven_touches;
		if (answered - asked > yardstick)
			yardstick = answered - asked;

		asked = arm_seven_touches;
		kr = thread_suspend(arm_seven_thread);
		answered = arm_seven_touches;
		if (kr != KERN_SUCCESS) {
			printf("act_test: [7] thread_suspend answered %d — "
			       "WRONG\n", kr);
			arm_seven_stop = 1;
			(void) thread_resume(arm_seven_thread);
			return 0;
		}
		nap(30);
		later = arm_seven_touches;
		if (answered - asked > most)
			most = answered - asked;
		if (answered - asked > ARM7_RAN_ON)
			ran_on++;
		if (later != answered)
			ran_after++;
		(void) thread_resume(arm_seven_thread);
		nap(10);		/* back into its faults */
	}
	arm_seven_stop = 1;
	(void) pthread_join(victim, NULL);

	if (ran_after != 0) {
		printf("act_test: [7] in %d of %d rounds the thread touched "
		       "pages after thread_suspend had answered — WRONG (#603)\n",
		       ran_after, ARM7_ROUNDS);
		return 0;
	}
	/*
	 * ⚠️ Under 256 bytes: a longer line leaves in two writes, and another
	 * task's line landed between them once (#578).  The kernel's
	 * thread_suspend line is the one that judges the stop.
	 */
	printf("act_test: [7] a thread that lives in page faults stopped when "
	       "asked: %d rounds, none after thread_suspend answered; inside "
	       "it at most %lu pages (%lu in thread_info), past %u in %d, the "
	       "wait for the asking included (#603)\n", ARM7_ROUNDS, most,
	       yardstick, ARM7_RAN_ON, ran_on);
	return 1;
}

/* ----------------------------------------------------------------
 * Arm eight: suspend a thread that spins, at one processor (#603)
 * ----------------------------------------------------------------
 *
 * The same promise, broken the other way.  A thread that only spins leaves the
 * processor at a tick, from ring 3, blocked inside ast_taken(), and resumes
 * right there.  A thread_suspend() issued while it was off the
 * processor is set on its processor when it comes back, and x86-64 took ASTs
 * once on that return where i386 loops back into the check: the thread spun
 * on to the next tick.
 *
 * At one processor the answer is exact.  The suspender runs only while the
 * spinner is off the processor, so the count it reads just before
 * thread_suspend() is the spinner's last; a spinner that stops at its first
 * return never adds to it, and one that goes back to ring 3 spins until its
 * next tick while thread_suspend() -- which ends in thread_wait() -- waits
 * for it to stop.  Counted inside the call, for arm seven's reason.  At more
 * than one processor the suspend reaches a running spinner by an interrupt,
 * whose return takes the AST even in one pass: the arm asks nothing there,
 * and says so.
 *
 * #1069: and the turns inside the call are said, not judged.  thread_suspend()
 * is a message the kernel serves in this thread: it translates the thread's
 * name under this task's space lock, which cap_test's sweep holds asleep
 * (#926, #1148), and act_lock_thread() naps for a lock another holds -- and
 * the spinner turns while this thread waits there, before anything has asked
 * it to stop.  On the epic at b146545f a round so said WRONG of 37700 turns
 * at one processor under TCG, the development kernel's count of returns to
 * ring 3 asked to stop at 0; a stamp of the call before the message, which
 * #1069's first round took for the moment of the stop, cannot be that -- arm
 * seven met the same of its pages on 07/10, its 🔴 note above.  The count is
 * the exact judge of a spinner that goes back to ring 3 asked to stop, and at
 * one processor says WRONG itself (trap.c, return_ast_check(),
 * thread_return_ast_report()).  What this arm judges is a turn after
 * thread_suspend() answered, by when the spinner has stopped.
 * ablations/1069-widen-suspender-asleep-in-the-call.patch holds the sleep
 * open, and 1069-turns-in-the-call-judged over it judges those turns again.
 */
#define	ARM8_ROUNDS	10
#define	ARM8_NOT_ASKED	(-1)

static volatile mach_port_t		arm_eight_thread;
static volatile unsigned long		arm_eight_spins;
static volatile int			arm_eight_stop;

static void *
the_thread_that_spins(void *arg)
{
	(void) arg;

	arm_eight_thread = mach_thread_self();
	while (!arm_eight_stop)
		arm_eight_spins++;
	return NULL;
}

static unsigned
processors(void)
{
	host_basic_info_data_t	hi;
	mach_msg_type_number_t	c = HOST_BASIC_INFO_COUNT;

	if (host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t) &hi,
		      &c) != KERN_SUCCESS)
		return 0;
	return hi.avail_cpus > 0 ? (unsigned) hi.avail_cpus : 0;
}

/*
 * The shortest timeout there is, in milliseconds, as the kernel says (#1027):
 * a tick where the clock is the HPET's broadcast (-H), which has no timer to
 * give to a deadline, and one where it is a processor's own.
 */
static int
least_timeout_ms(void)
{
	mach_port_t		host = mach_host_self();
	host_sched_info_data_t	si;
	mach_msg_type_number_t	c = HOST_SCHED_INFO_COUNT;
	kern_return_t		kr;

	kr = host_info(host, HOST_SCHED_INFO, (host_info_t) &si, &c);
	(void) mach_port_deallocate(mach_task_self(), host);
	return kr == KERN_SUCCESS && si.min_timeout > 1 ? si.min_timeout : 1;
}

static int
arm_eight_suspend_a_spinner(void)
{
	pthread_t		spinner;
	unsigned long		asked, answered, later, most = 0;
	unsigned		ncpu = processors();
	int			i, round, ran_on = 0, ran_after = 0;
	kern_return_t		kr;

	if (ncpu != 1) {
		printf("act_test: [8] NOT ASKED — %u processors: a suspend "
		       "reaches a running spinner by an interrupt, whose return "
		       "takes the AST in one pass, and the question is about a "
		       "spinner that was off its processor (#603)\n", ncpu);
		return ARM8_NOT_ASKED;
	}

	if (pthread_create(&spinner, NULL, the_thread_that_spins, NULL) != 0) {
		printf("act_test: [8] pthread_create failed — WRONG\n");
		return 0;
	}
	for (i = 0; i < PATIENCE && arm_eight_spins == 0; i++)
		nap(100);
	if (arm_eight_spins == 0) {
		printf("act_test: [8] the spinner never ran — WRONG\n");
		arm_eight_stop = 1;
		return 0;
	}

	for (round = 0; round < ARM8_ROUNDS; round++) {
		nap(20);		/* it runs; this comes back */
		asked = arm_eight_spins;
		kr = thread_suspend(arm_eight_thread);
		answered = arm_eight_spins;
		if (kr != KERN_SUCCESS) {
			printf("act_test: [8] thread_suspend answered %d — "
			       "WRONG\n", kr);
			arm_eight_stop = 1;
			(void) thread_resume(arm_eight_thread);
			return 0;
		}
		nap(30);
		later = arm_eight_spins;
		if (answered - asked > most)
			most = answered - asked;
		if (answered != asked)
			ran_on++;
		if (later != answered)
			ran_after++;
		(void) thread_resume(arm_eight_thread);
	}
	arm_eight_stop = 1;
	(void) pthread_join(spinner, NULL);

	if (ran_after != 0) {
		printf("act_test: [8] in %d of %d rounds the spinner turned "
		       "after thread_suspend had answered — WRONG (#603)\n",
		       ran_after, ARM8_ROUNDS);
		return 0;
	}
	printf("act_test: [8] a spinner asked to stop while it was off its "
	       "processor never turned again once thread_suspend answered: %d "
	       "rounds at one processor (#603); in the call, %d with at most "
	       "%lu turns, the kernel's to judge (#1069)\n",
	       ARM8_ROUNDS, ran_on, most);
	return 1;
}

/*
 * ── Arm nine: the threads a refused thread_create_running() made are freed ─
 *
 * thread_create_running() makes the thread first and sets its state second, so
 * a flavor that does not exist is refused by a thread that already exists, and
 * the kernel ends it before it answers.  Until #660 that end left the thread
 * the reference thread_create() had given its creator: the thread outlived its
 * task's end, and kept the task, 200 of them in every boot, one for each
 * refused call in pthread_test's sweep.
 *
 * A thread leaves the processor set's count only when its last reference goes,
 * which is where the leak was.  So the count is read, ARM9_CALLS refused calls
 * are made in a child task, and the count must come back.  The other programs
 * of the bundle make and end threads meanwhile, so it must come back to within
 * half of what was made, not to the thread: a leak keeps all of them.
 */
#define ARM9_CALLS	300
#define ARM9_WAIT_MS	2000

static kern_return_t
arm_nine_thread_count(mach_port_t pset, int *count)
{
	struct processor_set_load_info	li;
	mach_msg_type_number_t		n = PROCESSOR_SET_LOAD_INFO_COUNT;
	kern_return_t			kr;

	kr = processor_set_statistics(pset, PROCESSOR_SET_LOAD_INFO,
				      (processor_set_info_t) &li, &n);
	if (kr == KERN_SUCCESS)
		*count = li.thread_count;
	return kr;
}

/* The default processor set's control port, which its counts are asked of. */
static kern_return_t
default_pset(mach_port_t *psetp)
{
	mach_port_t	me = mach_task_self();
	mach_port_t	ports[5] = { 0, 0, 0, 0, 0 };	/* the first the host's */
	mach_port_t	name = MACH_PORT_NULL;
	kern_return_t	kr;
	unsigned	i;

	kr = bootstrap_ports(bootstrap_port, &ports[0], &ports[1], &ports[2],
			     &ports[3], &ports[4]);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = processor_set_default(ports[0], &name);
	if (kr == KERN_SUCCESS) {
		kr = host_processor_set_priv(ports[0], name, psetp);
		(void) mach_port_deallocate(me, name);
	}
	for (i = 0; i < 5; i++)
		if (ports[i] != MACH_PORT_NULL)
			(void) mach_port_deallocate(me, ports[i]);
	return kr;
}

static int
arm_nine_refused_create_running(void)
{
	mach_port_t	me = mach_task_self();
	mach_port_t	pset = MACH_PORT_NULL, child = MACH_PORT_NULL;
	natural_t	st[4] = { 0, 0, 0, 0 };
	int		before = 0, after = 0, refused = 0, waited = 0, i;
	int		passed = 0;
	struct act_window w;
	kern_return_t	kr;

	kr = default_pset(&pset);
	if (kr == KERN_SUCCESS)
		kr = task_create(me, NULL, 0, FALSE, &child);
	if (kr == KERN_SUCCESS)
		kr = arm_nine_thread_count(pset, &before);
	if (kr != KERN_SUCCESS)
		printf("act_test: [9] no processor set or child task to count "
		       "with (%d) — WRONG\n", kr);
	if (kr == KERN_SUCCESS) {
		for (i = 0; i < ARM9_CALLS; i++) {
			mach_port_t	th = MACH_PORT_NULL;

			kr = thread_create_running(child, 0x7fffffff, st, 4,
						   &th);
			if (kr != KERN_SUCCESS) {
				refused++;
				continue;
			}
			(void) thread_terminate(th);
			(void) mach_port_deallocate(me, th);
		}

		/*
		 * The reaper frees each thread once it has stopped running,
		 * so the count is asked again until it comes back or the
		 * patience runs out.  A nap that does not sleep would spend
		 * that patience in microseconds, so it is checked.
		 */
		kr = arm_nine_thread_count(pset, &after);
		act_window_start(&w, 10);	/* #1009: a patience, counted */
		while (kr == KERN_SUCCESS && after - before >= ARM9_CALLS / 2 &&
		       !act_window_spent(&w, ARM9_WAIT_MS)) {
			if (act_window_nap(&w) != MACH_RCV_TIMED_OUT)
				break;
			kr = arm_nine_thread_count(pset, &after);
		}
		waited = (int) act_window_ms(&w);

		if (refused != ARM9_CALLS)
			printf("act_test: [9] a flavor that does not exist was "
			       "accepted by %d of %d thread_create_running "
			       "calls — WRONG (#660)\n", ARM9_CALLS - refused,
			       ARM9_CALLS);
		else if (kr != KERN_SUCCESS)
			printf("act_test: [9] the processor set's count could "
			       "not be read again (%d) — WRONG (#660)\n", kr);
		else if (after - before >= ARM9_CALLS / 2)
			printf("act_test: [9] %d refused thread_create_running "
			       "calls: the processor set held %d threads before "
			       "and %d after %d ms, so the threads they made are "
			       "still held — WRONG (#660)\n", ARM9_CALLS, before,
			       after, waited);
		else {
			printf("act_test: [9] %d refused thread_create_running "
			       "calls: the processor set held %d threads before "
			       "and %d after %d ms, so the threads they made were "
			       "freed (#660)\n", ARM9_CALLS, before, after,
			       waited);
			passed = 1;
		}
	}

	if (child != MACH_PORT_NULL) {
		(void) task_terminate(child);
		(void) mach_port_deallocate(me, child);
	}
	if (pset != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, pset);
	return passed;
}

/*
 * ── Arm ten: abort an RPC whose reply is already on its way (#687) ─────
 *
 * A thread in an RPC that took the hot path is parked by mach_msg itself, on
 * its reply port's queue, and its reply comes one of two ways: the server's own
 * RPC hands it over directly, or a plain send goes through ipc_mqueue_deliver(),
 * which takes the thread off the queue and writes MACH_MSG_SUCCESS under the
 * queue's lock, and wakes it after.  An abort ends the same wait under
 * thread_lock alone.  When the two cross, the thread runs with the message
 * already handed to it and its wakeup still owed -- and that wakeup, when it
 * comes, ends whatever wait the thread is in by then.  #687 is that wakeup
 * ending the thread's NEXT RPC: "mmot_hotpath: bad wait result 0 (ith_state
 * 10004001)", awake with nothing delivered.
 *
 * So the arm makes the two cross and goes straight into a second RPC.  The
 * first server takes the request and holds it; the thread is aborted; the
 * server is told to answer at once, with a plain send; and the thread, back
 * from the first RPC however it came back, asks a second server, which sits
 * on its request for ARM10_HOLD_MS.  Each RPC must end with its own reply,
 * once.
 *
 * ⚠️ The window is a few instructions wide, so a boot almost never crosses the
 * two on its own and the arm passes either way: what makes it a test is
 * ablations/687-widen-aborted-rpc.patch, which holds both sides of the window
 * open.  Without it, this is the abort-meets-reply path of #387 asked once a
 * boot, which nothing else in the bundle asks.
 */
#define ARM10_REQUEST_ID	687
#define ARM10_REPLY_ID		688
#define ARM10_GO_ID		689
#define ARM10_SECOND_ID		690
#define ARM10_SECOND_REPLY_ID	691

/*
 * Long enough that the thread is still parked in its second RPC when a wakeup
 * the widen holds open arrives: the widen holds it 300 ms after the reply.
 */
#define ARM10_HOLD_MS		500

static mach_port_t		arm_ten_server_port;	/* the first RPC asks here */
static mach_port_t		arm_ten_go_port;	/* and its server waits here */
static mach_port_t		arm_ten_second_port;	/* the second RPC asks here */
static mach_port_t		arm_ten_reply_port;
static mach_port_t		arm_ten_second_reply_port;
static volatile mach_port_t	arm_ten_thread;
static volatile int		arm_ten_held;
static volatile int		arm_ten_done;
static volatile kern_return_t	arm_ten_first_kr = -1;
static volatile int		arm_ten_first_id;
static volatile kern_return_t	arm_ten_after_kr = -1;	/* after an interruption */
static volatile int		arm_ten_after_id;
static volatile kern_return_t	arm_ten_second_kr = -1;
static volatile int		arm_ten_second_id;
static volatile kern_return_t	arm_ten_answer_kr = -1;
static volatile kern_return_t	arm_ten_second_answer_kr = -1;

static kern_return_t
arm_ten_port(mach_port_t *name, int with_send)
{
	kern_return_t	kr;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				name);
	if (kr == KERN_SUCCESS && with_send)
		kr = mach_port_insert_right(mach_task_self(), *name, *name,
					    MACH_MSG_TYPE_MAKE_SEND);
	return kr;
}

/* A request shaped the way the hot path takes it: an RPC as MIG makes one. */
static void
arm_ten_request(mach_msg_header_t *h, mach_port_t to, mach_port_t reply,
		int id)
{
	h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
				      MACH_MSG_TYPE_MAKE_SEND_ONCE);
	h->msgh_size = sizeof *h;
	h->msgh_remote_port = to;
	h->msgh_local_port = reply;
	h->msgh_reserved = 0;
	h->msgh_id = id;
}

/*
 * An answer by plain send: never the hot path, which only an RPC takes, so
 * always the delivery that takes the thread off the queue and wakes it after.
 */
static kern_return_t
arm_ten_answer(mach_msg_header_t *req, int id)
{
	mach_msg_header_t	rep;

	rep.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	rep.msgh_size = sizeof rep;
	rep.msgh_remote_port = req->msgh_remote_port;
	rep.msgh_local_port = MACH_PORT_NULL;
	rep.msgh_reserved = 0;
	rep.msgh_id = id;
	return mach_msg(&rep, MACH_SEND_MSG, sizeof rep, 0, MACH_PORT_NULL,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

static void *
the_server_that_answers_when_told(void *arg)
{
	struct roomy_msg	req, go;

	(void) arg;

	if (mach_msg(&req.h, MACH_RCV_MSG, 0, sizeof req, arm_ten_server_port,
		     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
		return NULL;
	arm_ten_held = 1;

	if (mach_msg(&go.h, MACH_RCV_MSG, 0, sizeof go, arm_ten_go_port,
		     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
		return NULL;
	arm_ten_answer_kr = arm_ten_answer(&req.h, ARM10_REPLY_ID);
	return NULL;
}

static void *
the_server_that_sits_on_its_request(void *arg)
{
	struct roomy_msg	req;

	(void) arg;

	if (mach_msg(&req.h, MACH_RCV_MSG, 0, sizeof req, arm_ten_second_port,
		     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
		return NULL;
	nap(ARM10_HOLD_MS);
	arm_ten_second_answer_kr = arm_ten_answer(&req.h,
						  ARM10_SECOND_REPLY_ID);
	return NULL;
}

static void *
the_thread_whose_rpc_is_aborted(void *arg)
{
	struct roomy_msg	m;

	(void) arg;

	arm_ten_thread = mach_thread_self();

	/*
	 * ⚠️ MACH_RCV_INTERRUPT is libmach's, and it keeps the bit from the
	 * kernel (LIBMACH_OPTIONS), so the trap is still the plain RPC the hot
	 * path takes.  What the bit buys is the answer: an RPC the abort
	 * interrupted comes back MACH_RCV_INTERRUPTED instead of being
	 * re-issued, and then the reply is still to come and is waited for
	 * here.
	 */
	arm_ten_request(&m.h, arm_ten_server_port, arm_ten_reply_port,
			ARM10_REQUEST_ID);
	arm_ten_first_kr = mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG
				    | MACH_RCV_INTERRUPT, sizeof m.h, sizeof m,
				    arm_ten_reply_port, MACH_MSG_TIMEOUT_NONE,
				    MACH_PORT_NULL);
	if (arm_ten_first_kr == MACH_MSG_SUCCESS)
		arm_ten_first_id = m.h.msgh_id;
	else if (arm_ten_first_kr == MACH_RCV_INTERRUPTED) {
		arm_ten_after_kr = mach_msg(&m.h, MACH_RCV_MSG
					    | MACH_RCV_TIMEOUT, 0, sizeof m,
					    arm_ten_reply_port, PATIENCE * 100,
					    MACH_PORT_NULL);
		if (arm_ten_after_kr == MACH_MSG_SUCCESS)
			arm_ten_after_id = m.h.msgh_id;
	}

	/*
	 * 🔴 STRAIGHT INTO THE NEXT RPC, and that is the arm.  A wakeup still
	 * owed for the first reply ends whatever wait this thread is in when
	 * it comes, and this is the wait #687 saw it end.
	 */
	arm_ten_request(&m.h, arm_ten_second_port, arm_ten_second_reply_port,
			ARM10_SECOND_ID);
	arm_ten_second_kr = mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG,
				     sizeof m.h, sizeof m,
				     arm_ten_second_reply_port,
				     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (arm_ten_second_kr == MACH_MSG_SUCCESS)
		arm_ten_second_id = m.h.msgh_id;
	arm_ten_done = 1;
	return NULL;
}

static int
arm_ten_abort_an_rpc_with_its_reply_on_the_way(void)
{
	pthread_t		server, second, victim;
	mach_msg_header_t	go;
	struct roomy_msg	extra;
	kern_return_t		kr, abort_kr, extra_kr;
	const char		*how;
	int			i;

	kr = arm_ten_port(&arm_ten_server_port, 1);
	if (kr == KERN_SUCCESS)
		kr = arm_ten_port(&arm_ten_go_port, 1);
	if (kr == KERN_SUCCESS)
		kr = arm_ten_port(&arm_ten_second_port, 1);
	if (kr == KERN_SUCCESS)
		kr = arm_ten_port(&arm_ten_reply_port, 0);
	if (kr == KERN_SUCCESS)
		kr = arm_ten_port(&arm_ten_second_reply_port, 0);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [10] the ports for two RPCs could not be made "
		       "(%d) — WRONG\n", kr);
		return 0;
	}

	if (pthread_create(&server, NULL, the_server_that_answers_when_told,
			   NULL) != 0 ||
	    pthread_create(&second, NULL, the_server_that_sits_on_its_request,
			   NULL) != 0) {
		printf("act_test: [10] pthread_create failed for a server "
		       "— WRONG\n");
		return 0;
	}

	/*
	 * Let both servers reach their receives.  A request that finds no
	 * server waiting is queued, and the RPC then waits on the slow path,
	 * which reads its reply under the queue's lock: this arm would ask
	 * nothing there.
	 */
	nap(300);

	if (pthread_create(&victim, NULL, the_thread_whose_rpc_is_aborted,
			   NULL) != 0) {
		printf("act_test: [10] pthread_create failed for the thread "
		       "— WRONG\n");
		return 0;
	}

	/*
	 * The server holds the request, so the thread is parked: the hot path
	 * parks it on the reply port before it switches to the server, and
	 * the server cannot have the request before that switch.
	 */
	for (i = 0; i < PATIENCE && !arm_ten_held; i++)
		nap(100);
	if (!arm_ten_held) {
		printf("act_test: [10] the first server never got the request "
		       "— WRONG\n");
		return 0;
	}

	abort_kr = thread_abort(arm_ten_thread);

	go.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	go.msgh_size = sizeof go;
	go.msgh_remote_port = arm_ten_go_port;
	go.msgh_local_port = MACH_PORT_NULL;
	go.msgh_reserved = 0;
	go.msgh_id = ARM10_GO_ID;
	kr = mach_msg(&go, MACH_SEND_MSG, sizeof go, 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS) {
		printf("act_test: [10] the first server could not be told to "
		       "answer (0x%x) — WRONG\n", (int) kr);
		return 0;
	}

	/* Twice the patience: the thread may itself wait PATIENCE for a reply. */
	for (i = 0; i < 2 * PATIENCE && !arm_ten_done; i++)
		nap(100);
	if (!arm_ten_done) {
		printf("act_test: [10] the aborted thread never came back from "
		       "its two RPCs: the first answered 0x%x, the second 0x%x "
		       "— WRONG\n", (int) arm_ten_first_kr,
		       (int) arm_ten_second_kr);
		return 0;
	}
	(void) pthread_join(victim, NULL);
	(void) pthread_join(server, NULL);
	(void) pthread_join(second, NULL);

	if (abort_kr != KERN_SUCCESS) {
		printf("act_test: [10] thread_abort answered %d on a thread "
		       "parked in an RPC — WRONG\n", abort_kr);
		return 0;
	}
	if (arm_ten_answer_kr != MACH_MSG_SUCCESS ||
	    arm_ten_second_answer_kr != MACH_MSG_SUCCESS) {
		printf("act_test: [10] a server's answer was refused: the first "
		       "0x%x, the second 0x%x — WRONG\n",
		       (int) arm_ten_answer_kr,
		       (int) arm_ten_second_answer_kr);
		return 0;
	}

	if (arm_ten_first_kr == MACH_MSG_SUCCESS &&
	    arm_ten_first_id == ARM10_REPLY_ID)
		how = "took the reply";
	else if (arm_ten_first_kr == MACH_RCV_INTERRUPTED &&
		 arm_ten_after_kr == MACH_MSG_SUCCESS &&
		 arm_ten_after_id == ARM10_REPLY_ID)
		how = "came back interrupted, and the reply was there after";
	else {
		printf("act_test: [10] the aborted RPC answered 0x%x with id %d, "
		       "and a receive after it 0x%x with id %d, instead of its "
		       "reply (id %d) — WRONG\n", (int) arm_ten_first_kr,
		       arm_ten_first_id, (int) arm_ten_after_kr,
		       arm_ten_after_id, ARM10_REPLY_ID);
		return 0;
	}

	if (arm_ten_second_kr != MACH_MSG_SUCCESS ||
	    arm_ten_second_id != ARM10_SECOND_REPLY_ID) {
		printf("act_test: [10] the RPC after the aborted one answered "
		       "0x%x with id %d instead of its own reply (id %d) "
		       "— WRONG\n", (int) arm_ten_second_kr,
		       arm_ten_second_id, ARM10_SECOND_REPLY_ID);
		return 0;
	}

	/* Once: nothing more may be waiting on the first reply port. */
	extra_kr = mach_msg(&extra.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			    sizeof extra, arm_ten_reply_port, 0,
			    MACH_PORT_NULL);
	if (extra_kr != MACH_RCV_TIMED_OUT) {
		printf("act_test: [10] after the aborted RPC had its reply, its "
		       "reply port still answered 0x%x — WRONG\n",
		       (int) extra_kr);
		return 0;
	}

	(void) mach_port_destroy(mach_task_self(), arm_ten_server_port);
	(void) mach_port_destroy(mach_task_self(), arm_ten_go_port);
	(void) mach_port_destroy(mach_task_self(), arm_ten_second_port);
	(void) mach_port_destroy(mach_task_self(), arm_ten_reply_port);
	(void) mach_port_destroy(mach_task_self(), arm_ten_second_reply_port);

	printf("act_test: [10] an RPC aborted with its reply on the way %s, "
	       "and the RPC after it got its own reply (#687)\n", how);
	return 1;
}

/*
 * ── Arm eleven: abort a thread that never stops asking (#687) ──────────
 *
 * thread_abort() interrupts a wait that is outstanding, and for a thread that
 * is not waiting yet it leaves TH_ABORT, so that the next interruptible wait
 * ends at once -- thread_block_reason() sees to that.  The hot path parks a
 * thread itself, without thread_block(), and it asserted that no abort was
 * pending: any task could make that false by aborting one of its own threads
 * in the middle of an RPC, and the kernel's own assert stopped the machine.
 *
 * Arm two aborts a thread that is certainly asleep.  This one aborts, for as
 * long as it lasts, a thread that mostly is NOT, while it makes ARM11_RPCS RPCs
 * to a server that answers each in the same call that waits for the next, so
 * that the hot path is taken both ways; and every RPC must still end with its
 * own reply.  An abort that lands on the thread while it is parked sends the
 * server's answer the slow way, so arm ten's crossing is asked here too, by
 * chance and many times.
 */
#define ARM11_RPCS		2000

/*
 * A bound and not a target: the firing stops when the thread is done.  It
 * was a target of 1000 with a yield after each abort, and under KVM the 2000
 * RPCs were over after as few as 2 of them -- the yield gave the processor to
 * the thread and its server for a whole quantum each time, and with the fix
 * taken out the arm passed 6 KVM boots of 6, while TCG caught 6 of 6.
 */
#define ARM11_ABORTS		1000000

/* Looks at the count of RPCs begun before a thread that begins none is let be. */
#define ARM11_IDLE		100000000UL
#define ARM11_REQUEST_ID	1100
#define ARM11_REPLY_ID		1101
#define ARM11_STOP_ID		1102

struct arm11_msg {
	mach_msg_header_t	h;
	natural_t		seq;
};

/* Room for the trailer the kernel appends, as struct roomy_msg explains. */
struct arm11_buf {
	struct arm11_msg	m;
	char			slack[64];
};

/*
 * A thread that keeps asking and the server that answers it, as arms eleven
 * and twelve use them: the server answers each request in the same call that
 * waits for the next, so that the hot path is taken both ways, and the thread
 * makes `rpcs' RPCs, each numbered, once `go' is set.
 */
struct rpc_pair {
	const char		*arm;		/* "[11]", in what is said */
	natural_t		rpcs;
	int			request_id;
	int			reply_id;
	int			stop_id;
	mach_port_t		port;		/* the server receives here */
	mach_port_t		reply_port;	/* and the thread here */
	volatile mach_port_t	thread;
	volatile int		go;
	volatile natural_t	calls;		/* RPCs begun */
	volatile int		done;
	volatile natural_t	answered;	/* each with its own reply */
	volatile kern_return_t	bad_kr;
	volatile int		bad_id;
	volatile natural_t	bad_seq;
	volatile kern_return_t	server_kr;
	volatile int		server_id;
};

static void *
the_server_that_answers_every_time(void *arg)
{
	struct rpc_pair		*p = arg;
	struct arm11_buf	b;
	mach_msg_option_t	option = MACH_RCV_MSG;
	mach_msg_size_t		send_size = 0;
	kern_return_t		kr;

	for (;;) {
		kr = mach_msg(&b.m.h, option, send_size, sizeof b,
			      p->port, MACH_MSG_TIMEOUT_NONE,
			      MACH_PORT_NULL);
		if (kr != MACH_MSG_SUCCESS ||
		    b.m.h.msgh_id != p->request_id)
			break;

		/* The answer goes in the call that waits for the next request. */
		b.m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE,
						 0);
		b.m.h.msgh_size = sizeof b.m;
		b.m.h.msgh_local_port = MACH_PORT_NULL;
		b.m.h.msgh_reserved = 0;
		b.m.h.msgh_id = p->reply_id;
		option = MACH_SEND_MSG | MACH_RCV_MSG;
		send_size = sizeof b.m;
	}
	p->server_kr = kr;
	p->server_id = b.m.h.msgh_id;
	return NULL;
}

static void *
the_thread_that_keeps_asking(void *arg)
{
	struct rpc_pair		*p = arg;
	struct arm11_buf	b;
	kern_return_t		kr;
	natural_t		i;

	p->thread = mach_thread_self();

	/*
	 * ⚠️ Not a single RPC before the arm starts: on a fast machine the
	 * whole run could otherwise be over before the arm's first abort or
	 * look, and an arm that did nothing would have asked nothing.
	 */
	while (!p->go)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);

	/*
	 * No MACH_RCV_INTERRUPT: libmach re-issues an interrupted receive, so
	 * an RPC an abort interrupts still ends with its reply, and the
	 * numbers say whether it was the right one.
	 */
	for (i = 0; i < p->rpcs; i++) {
		arm_ten_request(&b.m.h, p->port, p->reply_port,
				p->request_id);
		b.m.h.msgh_size = sizeof b.m;
		b.m.seq = i;
		p->calls = i + 1;	/* where arm eleven takes its aim */
		kr = mach_msg(&b.m.h, MACH_SEND_MSG | MACH_RCV_MSG,
			      sizeof b.m, sizeof b, p->reply_port,
			      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		if (kr != MACH_MSG_SUCCESS ||
		    b.m.h.msgh_id != p->reply_id || b.m.seq != i) {
			p->bad_kr = kr;
			p->bad_id = b.m.h.msgh_id;
			p->bad_seq = b.m.seq;
			break;
		}
	}
	p->answered = i;
	p->done = 1;
	return NULL;
}

/*
 * The two ports, the server in its receive, and the thread, which has said
 * who it is and waits for `go'.  What failed is said.
 */
static int
rpc_pair_start(struct rpc_pair *p, pthread_t *server, pthread_t *asker)
{
	kern_return_t	kr;
	int		i;

	kr = arm_ten_port(&p->port, 1);
	if (kr == KERN_SUCCESS)
		kr = arm_ten_port(&p->reply_port, 0);
	if (kr != KERN_SUCCESS) {
		printf("act_test: %s the ports for the RPCs could not be made "
		       "(%d) — WRONG\n", p->arm, kr);
		return 0;
	}

	if (pthread_create(server, NULL, the_server_that_answers_every_time,
			   p) != 0) {
		printf("act_test: %s pthread_create failed for the server "
		       "— WRONG\n", p->arm);
		return 0;
	}
	nap(100);	/* the server in its receive, as in arm ten */

	if (pthread_create(asker, NULL, the_thread_that_keeps_asking,
			   p) != 0) {
		printf("act_test: %s pthread_create failed for the thread "
		       "— WRONG\n", p->arm);
		return 0;
	}
	/*
	 * #1009: PATIENCE naps, counted and not timed, as arms two to eighteen
	 * wait for their threads, and of a tenth of a second as theirs are:
	 * PATIENCE tenths.  A wait for another thread to run is a number of
	 * chances given it, not a time, and the napper looks again only when
	 * the processor comes back to it.  A second of the clock was too
	 * little: at one processor under TCG the thread had not run in it in
	 * one boot of the merge test on omen, 27/11, where PATIENCE naps of
	 * 10 ms, which lasted 20 from 963ca2cc on, had not missed in the merge
	 * tests of the twenty days before.  Since #1025 a nap of 10 ms lasts
	 * 10, and the hundred of them were the second again.
	 */
	for (i = 0; i < PATIENCE && p->thread == MACH_PORT_NULL; i++)
		nap(100);
	if (p->thread == MACH_PORT_NULL) {
		printf("act_test: %s the thread never published its port "
		       "— WRONG\n", p->arm);
		return 0;
	}
	return 1;
}

/*
 * Waits for the thread, stops the server, and says whether every RPC ended
 * with its own reply.  `n' and `what' say what the arm did to the thread
 * meanwhile: "after 12 aborts".
 */
static int
rpc_pair_finish(struct rpc_pair *p, pthread_t server, pthread_t asker,
		int n, const char *what)
{
	mach_msg_header_t	stop;
	int			i;

	for (i = 0; i < 2 * PATIENCE && !p->done; i++)
		nap(100);

	stop.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	stop.msgh_size = sizeof stop;
	stop.msgh_remote_port = p->port;
	stop.msgh_local_port = MACH_PORT_NULL;
	stop.msgh_reserved = 0;
	stop.msgh_id = p->stop_id;
	(void) mach_msg(&stop, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof stop,
			0, MACH_PORT_NULL, 1000, MACH_PORT_NULL);

	if (!p->done) {
		printf("act_test: %s the thread asking never finished: %u of "
		       "%u RPCs after %d %s — WRONG\n", p->arm,
		       (unsigned) p->answered, (unsigned) p->rpcs, n, what);
		return 0;
	}
	(void) pthread_join(asker, NULL);
	(void) pthread_join(server, NULL);

	if (p->answered != p->rpcs) {
		printf("act_test: %s RPC %u of %u answered 0x%x with id %d and "
		       "number %u, after %d %s — WRONG\n", p->arm,
		       (unsigned) p->answered, (unsigned) p->rpcs,
		       (int) p->bad_kr, p->bad_id, (unsigned) p->bad_seq, n,
		       what);
		return 0;
	}
	if (p->server_kr != MACH_MSG_SUCCESS || p->server_id != p->stop_id) {
		printf("act_test: %s the server stopped on 0x%x with id %d "
		       "instead of the stop message — WRONG\n", p->arm,
		       (int) p->server_kr, p->server_id);
		return 0;
	}
	return 1;
}

static struct rpc_pair	arm_eleven = {
	.arm = "[11]",
	.rpcs = ARM11_RPCS,
	.request_id = ARM11_REQUEST_ID,
	.reply_id = ARM11_REPLY_ID,
	.stop_id = ARM11_STOP_ID,
	.bad_kr = MACH_MSG_SUCCESS,
	.server_kr = -1,
};

static int
arm_eleven_abort_a_thread_that_keeps_asking(void)
{
	pthread_t		server, victim;
	kern_return_t		refused = KERN_SUCCESS;
	int			aborts = 0, alone;
	natural_t		seen;
	unsigned long		idle;

	if (!rpc_pair_start(&arm_eleven, &server, &victim))
		return 0;

	/*
	 * 🔴 AIMED, at more than one processor: one abort as the thread enters
	 * each RPC, which is when it is between its trap and the park.  Fired
	 * at random they were too few to land there under KVM: as few as 4 in
	 * a whole run, with this processor never yielded, and the ablated arm
	 * passed one KVM boot of three.  At one processor a yield follows
	 * each, so that the thread gets to run into them.  The first is fired
	 * before the thread can have made an RPC, so a run with no abort in it
	 * is a refusal, and the firing stops at any refusal, or when the
	 * thread has begun no RPC for ARM11_IDLE looks: until then it is alive.
	 */
	alone = processors() <= 1;
	arm_eleven.go = 1;
	seen = 0;
	idle = 0;
	while (!arm_eleven.done && aborts < ARM11_ABORTS) {
		if (aborts > 0 && !alone) {
			if (arm_eleven.calls == seen) {
				if (++idle > ARM11_IDLE)
					break;
				continue;
			}
			seen = arm_eleven.calls;
			idle = 0;
		}
		refused = thread_abort(arm_eleven.thread);
		if (refused != KERN_SUCCESS)
			break;
		aborts++;
		if (alone)
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_NONE, 0);
	}

	if (!rpc_pair_finish(&arm_eleven, server, victim, aborts, "aborts"))
		return 0;
	if (aborts == 0) {
		printf("act_test: [11] thread_abort refused the first abort "
		       "(%d) on a thread alive and about to ask — WRONG\n",
		       refused);
		return 0;
	}

	(void) mach_port_destroy(mach_task_self(), arm_eleven.port);
	(void) mach_port_destroy(mach_task_self(), arm_eleven.reply_port);

	printf("act_test: [11] %d RPCs taking the hot path both ways, with %d "
	       "aborts fired at the thread making them: each ended with its "
	       "own reply (#687)\n", ARM11_RPCS, aborts);
	return 1;
}

/*
 * ── Arm twelve: look at the reply port of a thread that keeps asking (#687) ─
 *
 * The hot path parks the thread on its reply port's queue and marks it
 * TH_WAIT, and it then gave back the reference the trap had taken on that
 * port -- under the port's own lock, which is a mutex.  When another thread
 * held that lock, the parked thread slept on it, inside its own park, and the
 * mutex's wakeup ended the wait the thread had declared for its reply: back
 * in the trap with nothing delivered, "mmot_hotpath: bad wait result 0
 * (ith_state 10004001)".
 *
 * A port's status is read under its lock and then its queue's, and the queue
 * is the parked thread's until it has parked: a status call that comes while
 * the RPC is parking waits for the queue holding the port, and holds it still
 * when the parked thread comes to give its reference back.  So this arm asks
 * for the status of the reply port of a thread making ARM12_RPCS RPCs, for as
 * long as they last, and every RPC must end with its own reply.
 *
 * ⚠️ The window is a few instructions wide, so a boot rarely meets it: what
 * makes this a test is ablations/687-widen-port-held.patch, which holds the
 * port longer whenever a thread is parked on it and not yet asleep, and says
 * so.  At one processor the status call runs while an RPC parks only where the
 * clock has cut one of the two in half, and a yield follows each, so that the
 * RPCs get to run at all: five boots there had one look in 2000 RPCs, and the
 * arm says NOT ASKED (#1123).
 */
#define ARM12_RPCS		2000
#define ARM12_REQUEST_ID	1200
#define ARM12_REPLY_ID		1201
#define ARM12_STOP_ID		1202

static struct rpc_pair	arm_twelve = {
	.arm = "[12]",
	.rpcs = ARM12_RPCS,
	.request_id = ARM12_REQUEST_ID,
	.reply_id = ARM12_REPLY_ID,
	.stop_id = ARM12_STOP_ID,
	.bad_kr = MACH_MSG_SUCCESS,
	.server_kr = -1,
};

static int
arm_twelve_look_at_the_reply_port(void)
{
	pthread_t		server, asker;
	mach_port_status_t	status;
	mach_msg_type_number_t	count;
	kern_return_t		kr = KERN_SUCCESS;
	int			looks = 0, alone;

	if (!rpc_pair_start(&arm_twelve, &server, &asker))
		return 0;

	alone = processors() <= 1;
	arm_twelve.go = 1;
	while (!arm_twelve.done) {
		count = MACH_PORT_RECEIVE_STATUS_COUNT;
		kr = mach_port_get_attributes(mach_task_self(),
					      arm_twelve.reply_port,
					      MACH_PORT_RECEIVE_STATUS,
					      (mach_port_info_t) &status,
					      &count);
		if (kr != KERN_SUCCESS)
			break;
		looks++;
		if (alone)
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_NONE, 0);
	}

	if (!rpc_pair_finish(&arm_twelve, server, asker, looks,
			     "looks at the reply port"))
		return 0;
	if (kr != KERN_SUCCESS) {
		printf("act_test: [12] the reply port's status was refused (%d) "
		       "after %d answers — WRONG\n", kr, looks);
		return 0;
	}
	if (looks == 0) {
		printf("act_test: [12] the RPCs were over before one look at "
		       "their reply port, which asks nothing — WRONG\n");
		return 0;
	}

	(void) mach_port_destroy(mach_task_self(), arm_twelve.port);
	(void) mach_port_destroy(mach_task_self(), arm_twelve.reply_port);

	if (alone) {
		printf("act_test: [12] NOT ASKED — at one processor a look at "
		       "the reply port comes between two RPCs, and not as one "
		       "parks there: %d RPCs, %d looks (#687, #1123)\n",
		       ARM12_RPCS, looks);
		return -1;
	}
	printf("act_test: [12] %d RPCs shaped for the hot path both ways, with "
	       "their reply port's status read %d times while they were made: "
	       "each ended with its own reply (#687)\n", ARM12_RPCS, looks);
	return 1;
}

/* ----------------------------------------------------------------
 * Arm thirteen: a message to a receiver thread_get_state() holds (#709)
 * ---------------------------------------------------------------- */

/*
 * thread_get_state() stops its thread with thread_stop_wait() and reads it as
 * stopped until thread_unstop().  A receiver asleep in mach_msg counts as
 * stopped, having blocked interruptibly, and a message delivered to it then
 * must leave it off the run queues: wake_dequeued() does, and thread_unstop()
 * restarts it.  thread_go(), which every delivery uses, put it back on a run
 * queue whatever TH_SUSP said, and it ran -- its copyout among other things --
 * while its state was being read.  It cannot reach its own code meanwhile:
 * thread_get_state() also holds it, and the hold stops it on the way to ring 3.
 * So what this arm looks at is the copyout, in the receiver's buffer, which
 * any thread of the task can read.
 *
 * The receiver asks for ARM13_SIZE, a size nothing else asks for, and
 * ablations/709-widen-get-state.patch holds thread_get_state() 100 ms between
 * stopping such a receiver and letting it go.  A third thread sends it a
 * message 20 ms into that and looks at its buffer 30 ms later: a message there
 * is a receiver that ran while it was stopped.  Without the widen
 * thread_get_state() is over before the look, and the arm says it did not ask.
 */
#define	ARM13_SIZE		0x7090
#define	ARM13_ID		709
#define	ARM13_NOT_ASKED		(-1)

static mach_port_t		arm13_port;
static mach_port_t		arm13_thread = MACH_PORT_NULL;
static volatile int		arm13_parked;
static volatile int		arm13_calling;
static volatile int		arm13_returned;
static volatile int		arm13_returned_at_look = -1;
static volatile int		arm13_seen;
static volatile kern_return_t	arm13_sent = -1;
static volatile kern_return_t	arm13_kr = -1;
static union {
	mach_msg_header_t	h;
	char			bytes[ARM13_SIZE];
} arm13_buf;

static void *
arm13_receiver(void *arg)
{
	(void) arg;
	arm13_thread = mach_thread_self();
	arm13_buf.h.msgh_id = 0;
	arm13_parked = 1;
	arm13_kr = mach_msg(&arm13_buf.h, MACH_RCV_MSG, 0, ARM13_SIZE,
			    arm13_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	return NULL;
}

/*
 * #1009: the sender's times by the clock, from the moment it sees the call.  It
 * found the call by naps of 1 ms and then napped 20 and 30, and since 963ca2cc
 * a nap lasts a tick more: the look came 60 to 90 ms into the widen's 100 ms
 * hold, where 40 to 60 had been meant, close enough to its end for a slow
 * host to put it after.  So it yields until it sees the call, and then until
 * 20 ms and 50 ms of the clock have gone; a clock refused naps as before.
 */
#define	ARM13_SEND_MS		20
#define	ARM13_LOOK_MS		50

static void
arm13_until(const struct timespec *t0, int clocked, long ms, int nap_ms)
{
	long	d;

	if (!clocked) {
		nap(nap_ms);
		return;
	}
	while ((d = act_ms_since(t0)) >= 0 && d < ms)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1);
}

static void *
arm13_sender(void *arg)
{
	mach_msg_header_t	msg;
	struct timespec		t0;
	int			clocked, i;
	long			d;

	(void) arg;
	clocked = getclock(TIMEOFDAY, &t0) == 0;
	if (clocked)
		while (!arm13_calling && (d = act_ms_since(&t0)) >= 0 &&
		       d < PATIENCE * 100)
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_DEPRESS, 1);
	else	/* PATIENCE tenths, counted: the clock refused */
		for (i = 0; i < PATIENCE && !arm13_calling; i++)
			nap(100);
	clocked = clocked && getclock(TIMEOFDAY, &t0) == 0;
	arm13_until(&t0, clocked, ARM13_SEND_MS, ARM13_SEND_MS);
	msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	msg.msgh_size = sizeof msg;
	msg.msgh_remote_port = arm13_port;
	msg.msgh_local_port = MACH_PORT_NULL;
	msg.msgh_id = ARM13_ID;
	arm13_sent = mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0,
			      MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
			      MACH_PORT_NULL);
	arm13_until(&t0, clocked, ARM13_LOOK_MS, ARM13_LOOK_MS - ARM13_SEND_MS);
	arm13_returned_at_look = arm13_returned;
	arm13_seen = ((volatile mach_msg_header_t *) &arm13_buf.h)->msgh_id
		     == ARM13_ID;
	return NULL;
}

static int
arm_thirteen_message_to_a_receiver_being_read(void)
{
	pthread_t			receiver, sender;
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	kern_return_t			kr;
	int				i;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&arm13_port);
	if (kr == KERN_SUCCESS)
		kr = mach_port_insert_right(mach_task_self(), arm13_port,
					    arm13_port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [13] the port was not made (%d) — WRONG\n",
		       kr);
		return 0;
	}
	if (pthread_create(&receiver, NULL, arm13_receiver, NULL) != 0) {
		printf("act_test: [13] pthread_create failed — WRONG\n");
		return 0;
	}
	for (i = 0; i < PATIENCE && !arm13_parked; i++)
		nap(100);
	nap(300);			/* into the receive, like arm three */
	if (pthread_create(&sender, NULL, arm13_sender, NULL) != 0) {
		printf("act_test: [13] pthread_create failed — WRONG\n");
		return 0;
	}

	arm13_calling = 1;
	kr = thread_get_state(arm13_thread, x86_64_THREAD_STATE,
			      (thread_state_t) &state, &count);
	arm13_returned = 1;
	(void) pthread_join(sender, NULL);
	for (i = 0; i < PATIENCE && arm13_kr == -1; i++)
		nap(100);
	if (arm13_kr != -1)
		(void) pthread_join(receiver, NULL);
	(void) mach_port_destroy(mach_task_self(), arm13_port);

	if (kr != KERN_SUCCESS) {
		printf("act_test: [13] thread_get_state answered %d — WRONG\n",
		       kr);
		return 0;
	}
	if (arm13_sent != MACH_MSG_SUCCESS) {
		printf("act_test: [13] the send answered 0x%x — WRONG\n",
		       (int) arm13_sent);
		return 0;
	}
	if (arm13_kr != MACH_MSG_SUCCESS) {
		printf("act_test: [13] the receiver's mach_msg answered 0x%x "
		       "— WRONG\n", (int) arm13_kr);
		return 0;
	}
	if (arm13_returned_at_look) {
		printf("act_test: [13] NOT ASKED — thread_get_state() had let "
		       "the receiver go before its buffer was looked at; "
		       "ablations/709-widen-get-state.patch holds it (#709)\n");
		return ARM13_NOT_ASKED;
	}
	if (arm13_seen) {
		printf("act_test: [13] the receiver took a message while "
		       "thread_get_state() held it stopped: a delivery put it "
		       "back on a run queue (#709) — WRONG\n");
		return 0;
	}
	printf("act_test: [13] a message delivered to a receiver "
	       "thread_get_state() held stopped waited in the kernel, and was "
	       "taken once thread_get_state() let it go (#709)\n");
	return 1;
}

/*
 * ── Arm fourteen: a task terminated while its threads are inside traps on its
 *    own space (#688) ──────────────────────────────────────────────────────
 *
 * task_terminate() takes a task's threads off it and then destroys its IPC
 * space.  thread_terminate() stops each thread wherever it is and lets it go
 * again to die on its own, so a thread stopped inside a trap goes on with it.
 * syscall_task_info() on its own task is where that happens: the task's lock
 * is held by task_terminate(), ref_task_port_locked() sleeps a tick in
 * mutex_pause() and port_name_to_task() looks the name up again, after the
 * space has died.  fast_send_right_lookup(), which it and four other traps
 * go through, asserted that the space was alive, and so did mach_msg()'s
 * three locked fast paths.  taskpanic_load met the first assert in 6 boots
 * of 8, when -t did not ask and its thirty seconds ran out with two threads
 * in syscall_task_info().
 *
 * Each round makes a child with this task's memory and starts three threads
 * in it: two call syscall_task_info() on their own task for ever, and one
 * asks the kernel the same through mach_msg(), as task_info()'s message.  The
 * threads use traps only.  Nothing of this task's libmach or libpthreads is
 * set up in the child, and mig_get_reply_port() would look there for a thread
 * that does not exist.  After ARM14_RUN_MS the child is terminated from here.
 * The kernel must come through every round, and the child's port must be a
 * dead name after each one.
 *
 * ⚠️ From here, nothing shows whether a thread was inside the window when its
 * space died, since the thread dies on its way out.  The ablations put the
 * asserts back, and this arm is what stops the kernel on them:
 * 688-lookup-asserts-live as it is, and 688-copyin-asserts-live over
 * 688-widen-copyin-late, which puts the third thread to sleep where the
 * first two sleep by themselves.  mach_msg() does not sleep before its
 * lookup, so without the widen a thread is stopped there only by a
 * preemption that lands in those few instructions.
 */
#define	ARM14_ROUNDS		50
#define	ARM14_STACK		(16 * 1024)
#define	ARM14_RUN_MS		5
#define	ARM14_ASK_MS		100	/* the most a round waits for its threads */
#define	ARM14_BEHIND		2	/* levels: see arm_fourteen_behind_us() */
#define	ARM14_WORST		29	/* and usage makes no thread's worse */
#define	ARM14_TASK_INFO_ID	2098	/* task_info()'s msgh_id in mach.defs,
					   as the generated mach_user.c sends it */
#define	ARM14_DEPRESS_MS	1000	/* longer than a round: see below */
#define	ARM14_RAN_MAX_MS	2000	/* the children, at one processor: see the end */
#define	ARM14_THREADS		3
#define	ARM14_NOT_ASKED		(-1)

/*
 * Which of the children's threads had had an answer by the time that they were
 * terminated: a page shared with every child, a mark for each thread of each
 * round.  A thread that never ran asked nothing.
 */
static volatile unsigned char	(*arm14_answered)[ARM14_THREADS];
static int	arm14_round;	/* the child reads its copy, as the next */

static int	arm14_alone;	/* one processor; the child reads its copy */

/*
 * 🔴 AT ONE PROCESSOR THE CHILDREN STAND BEHIND THIS THREAD (#941).
 *
 * Just started, a child's thread has a better priority than the main thread,
 * which has used the processor.  So thread_resume() handed it the processor at
 * once, and the main thread had it back only when the child's quantum ran out;
 * the end of the main thread's nap did not preempt it either.  At one processor
 * the three starts took 240 ms a round and the 5 ms nap 120 ms, and the arm 19.4
 * to 19.7 s against 1.1 s at four (victus, 12/11).
 *
 * From then to 27/12 they stepped aside, as arm sixty-four's do below, to the
 * priority that runs when nothing else would.  In a boot whose other tests hold
 * the processor that is never: of 50 rounds there was none whose three threads
 * had asked anything by the time that they were terminated, and the arm passed.
 *
 * Two levels worse than the main thread stands as the child is made, they leave
 * it the processor when they start and when its nap ends, and a test that has
 * held the processor for long stands behind them.
 */
static kern_return_t
arm_fourteen_behind_us(mach_port_t child)
{
	policy_timeshare_info_data_t	now;
	policy_timeshare_base_data_t	base;
	mach_msg_type_number_t		n = POLICY_TIMESHARE_INFO_COUNT;
	mach_port_t			self = mach_thread_self();
	kern_return_t			kr;

	kr = thread_info(self, THREAD_SCHED_TIMESHARE_INFO,
			 (thread_info_t) &now, &n);
	(void) mach_port_deallocate(mach_task_self(), self);
	if (kr != KERN_SUCCESS)
		return kr;
	base.base_priority = now.cur_priority + ARM14_BEHIND;
	if (base.base_priority > ARM14_WORST)
		base.base_priority = ARM14_WORST;
	return task_policy(child, POLICY_TIMESHARE, (integer_t *) &base,
			   POLICY_TIMESHARE_BASE_COUNT, FALSE, FALSE);
}

/*
 * A thread of a child has had an answer.  Its first at one processor is where it
 * lets the other two have theirs: they are its equals, and none would have the
 * processor from it before the round is over.
 */
static void
arm_fourteen_had_one(long which)
{
	volatile unsigned char	*mark = &arm14_answered[arm14_round][which];

	if (*mark)
		return;
	*mark = 1;
	if (arm14_alone)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
}

/*
 * To the priority that runs when nothing else would, for arm sixty-four's threads,
 * which have nothing to ask.  SWITCH_OPTION_IDLE, whose depression lasts:
 * SWITCH_OPTION_DEPRESS's is given back before thread_switch() returns (#925).
 * thread_switch() is the trap, like everything a child calls, and the child
 * inherited arm14_alone with this task's memory.
 */
static void
arm_fourteen_step_aside(void)
{
	if (arm14_alone)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_IDLE,
				     ARM14_DEPRESS_MS);
}

/* For how long a child's threads have run, in microseconds; -1, no answer. */
static long
arm_fourteen_ran(mach_port_t child)
{
	task_thread_times_info_data_t	t;
	mach_msg_type_number_t		n = TASK_THREAD_TIMES_INFO_COUNT;

	if (task_info(child, TASK_THREAD_TIMES_INFO, (task_info_t) &t, &n)
	    != KERN_SUCCESS)
		return -1;
	return ((long) t.user_time.seconds + t.system_time.seconds) * 1000000 +
	       t.user_time.microseconds + t.system_time.microseconds;
}

static void
arm_fourteen_trap_loop(long which)
{
	mach_port_t		self = (mach_task_self)();	/* the trap */
	struct task_basic_info	info;
	mach_msg_type_number_t	n;

	for (;;) {
		n = TASK_BASIC_INFO_COUNT;
		(void) syscall_task_info(self, TASK_BASIC_INFO,
					 (task_info_t) &info, &n);
		arm_fourteen_had_one(which);
	}
}

union arm14_msg {
	struct {
		mach_msg_header_t	head;
		NDR_record_t		ndr;
		task_flavor_t		flavor;
		mach_msg_type_number_t	count;
	}	in;
	struct {
		mach_msg_header_t	head;
		NDR_record_t		ndr;
		kern_return_t		ret;
	}	out;
	char	room[256];
};

/* task_info()'s message to `task', its reply received on `reply'. */
static mach_msg_return_t
arm_fourteen_ask(mach_port_t task, mach_port_t reply, union arm14_msg *m)
{
	m->in.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					      MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m->in.head.msgh_size = sizeof(m->in);
	m->in.head.msgh_remote_port = task;
	m->in.head.msgh_local_port = reply;
	m->in.head.msgh_id = ARM14_TASK_INFO_ID;
	m->in.ndr = NDR_record;
	m->in.flavor = TASK_BASIC_INFO;
	m->in.count = TASK_BASIC_INFO_COUNT;
	return mach_msg_overwrite_trap(&m->in.head,
				       MACH_SEND_MSG | MACH_RCV_MSG,
				       sizeof(m->in), sizeof(*m), reply,
				       MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL,
				       (mach_msg_header_t *) 0, 0);
}

static void
arm_fourteen_rpc_loop(long which)
{
	mach_port_t	self = (mach_task_self)();	/* the trap */
	mach_port_t	reply = mach_reply_port();
	union arm14_msg	m;

	for (;;) {
		(void) arm_fourteen_ask(self, reply, &m);
		arm_fourteen_had_one(which);
	}
}

/*
 * A thread of the child on a stack of its own, to begin at `fn' with `which' when
 * it is resumed.  Its port is the caller's to give back, in *th where there is
 * one, whatever the answer.
 */
static kern_return_t
arm_fourteen_make(mach_port_t child, void (*fn)(long), long which,
		  mach_port_t *th)
{
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	vm_address_t			stack = 0;
	kern_return_t			kr;

	*th = MACH_PORT_NULL;
	kr = vm_allocate(child, &stack, ARM14_STACK, TRUE);
	if (kr == KERN_SUCCESS)
		kr = thread_create(child, th);
	if (kr == KERN_SUCCESS)
		kr = thread_get_state(*th, x86_64_THREAD_STATE,
				      (thread_state_t) &state, &count);
	if (kr == KERN_SUCCESS) {
		/* As a call leaves it: the return address's eight bytes below
		 * a 16-byte boundary. */
		state.rip = (uint64_t) (uintptr_t) fn;
		state.rdi = (uint64_t) which;
		state.rsp = (uint64_t) (stack + ARM14_STACK - 8);
		kr = thread_set_state(*th, x86_64_THREAD_STATE,
				      (thread_state_t) &state, count);
	}
	return kr;
}

/* And started. */
static kern_return_t
arm_fourteen_start(mach_port_t child, void (*fn)(long), long which)
{
	mach_port_t	th;
	kern_return_t	kr = arm_fourteen_make(child, fn, which, &th);

	if (kr == KERN_SUCCESS)
		kr = thread_resume(th);
	if (th != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), th);
	return kr;
}

static int
arm_fourteen_rounds(void)
{
	mach_port_t		me = mach_task_self();
	mach_port_t		child;
	mach_port_type_t	type;
	kern_return_t		kr;
	mach_port_t		th[ARM14_THREADS];
	int			i, round, ms, all, asked = 0;
	unsigned		cpus = processors();
	struct timespec		start, end;
	long			took, us, ran = 0;

	/* Before the first child: each inherits it with this task's memory. */
	arm14_alone = cpus <= 1;

	/*
	 * The third thread's question, asked here first: a message the kernel
	 * did not answer would leave that thread looping on a refusal, and
	 * the arm would pass without having asked anything through mach_msg().
	 */
	{
		mach_port_t		reply = mach_reply_port();
		union arm14_msg		m;
		mach_msg_return_t	mr = arm_fourteen_ask(me, reply, &m);

		(void) mach_port_mod_refs(me, reply, MACH_PORT_RIGHT_RECEIVE,
					  -1);
		if (mr != MACH_MSG_SUCCESS || m.out.ret != KERN_SUCCESS) {
			printf("act_test: [14] task_info()'s message, sent from "
			       "here to this task, came back 0x%x with %d: the "
			       "third thread's question is not one the kernel "
			       "answers — WRONG\n", mr,
			       mr == MACH_MSG_SUCCESS ? m.out.ret : 0);
			return 0;
		}
	}

	if (getclock(TIMEOFDAY, &start) != 0) {
		printf("act_test: [14] the clock could not be read to time the "
		       "rounds — WRONG (#941)\n");
		return 0;
	}
	for (round = 0; round < ARM14_ROUNDS; round++) {
		child = MACH_PORT_NULL;
		arm14_round = round;
		kr = task_create(me, NULL, 0, TRUE, &child);
		if (kr == KERN_SUCCESS && arm14_alone)
			kr = arm_fourteen_behind_us(child);
		/*
		 * All three made before one of them runs: thread_get_state()
		 * waits for the thread that it asks about to stop, and a new one
		 * takes its turn to do it behind those that run already.
		 */
		for (i = 0; i < ARM14_THREADS; i++) {
			th[i] = MACH_PORT_NULL;
			if (kr == KERN_SUCCESS)
				kr = arm_fourteen_make(child, i < 2 ?
						       arm_fourteen_trap_loop :
						       arm_fourteen_rpc_loop,
						       i, &th[i]);
		}
		for (i = 0; i < ARM14_THREADS; i++) {
			if (kr == KERN_SUCCESS)
				kr = thread_resume(th[i]);
			if (th[i] != MACH_PORT_NULL)
				(void) mach_port_deallocate(me, th[i]);
		}
		if (kr != KERN_SUCCESS) {
			printf("act_test: [14] round %d: a child with three "
			       "threads could not be started (%d) — WRONG\n",
			       round, kr);
			if (child != MACH_PORT_NULL) {
				(void) task_terminate(child);
				(void) mach_port_deallocate(me, child);
			}
			return 0;
		}

		for (ms = 0, all = 0; !all && ms < ARM14_ASK_MS;
		     ms += ARM14_RUN_MS) {
			nap(ARM14_RUN_MS);
			all = arm14_answered[round][0] &&
			      arm14_answered[round][1] &&
			      arm14_answered[round][2];
		}
		asked += all;

		us = cpus <= 1 ? arm_fourteen_ran(child) : 0;
		ran += us;
		kr = task_terminate(child);
		if (us < 0) {
			printf("act_test: [14] round %d: how long the child had "
			       "run was not answered — WRONG (#941)\n", round);
			(void) mach_port_deallocate(me, child);
			return 0;
		}
		if (kr == KERN_SUCCESS)
			kr = mach_port_type(me, child, &type);
		(void) mach_port_deallocate(me, child);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [14] round %d: terminating the child, or "
			       "asking about its port after, answered %d — "
			       "WRONG\n", round, kr);
			return 0;
		}
		if (!(type & MACH_PORT_TYPE_DEAD_NAME)) {
			printf("act_test: [14] round %d: the terminated child's "
			       "port is not a dead name (type 0x%x) — WRONG\n",
			       round, type);
			return 0;
		}
	}

	if (getclock(TIMEOFDAY, &end) != 0) {
		printf("act_test: [14] the clock could not be read to time the "
		       "rounds — WRONG (#941)\n");
		return 0;
	}
	took = (long) (end.tv_sec - start.tv_sec) * 1000 +
	       (long) (end.tv_nsec - start.tv_nsec) / 1000000;
	/*
	 * 🔴 AT ONE PROCESSOR THE ROUNDS STAND ON THE SCHEDULER, AND ARE JUDGED
	 * FOR IT (#941, #785).
	 *
	 * The main thread has the processor back at each start and at its nap's
	 * end only because thread_setrun() gives it to a woken thread of better
	 * priority than the children's, which stand behind it.  A change to the
	 * preemption rule, or to what a base priority is worth, meets this line
	 * first.  Judged by the processors counted, not by arm14_alone, which
	 * the ablation clears.
	 *
	 * And by what the children ran, not by what the rounds took.  Rounds
	 * that waited for the children took 19.4 to 19.7 s until what a thread
	 * has used counted in its priority at every tick (#1195), and take 5.3
	 * to 6.5 s since; rounds that did not, 0.6 s, but up to 5.3 in the 4128
	 * boots of GitHub's runners that were read on 27/12, where the boot's
	 * other tests held the processor.  While others hold it the children do
	 * not run, and while the main thread waits for them they do.
	 */
	if (cpus <= 1) {
		printf("act_test: [14] at one processor the children ran for "
		       "%ld ms of the rounds' %ld (#941)\n", ran / 1000, took);
		if (ran / 1000 > ARM14_RAN_MAX_MS) {
			printf("act_test: [14] the children ran for %ld ms at one "
			       "processor, more than %d: they stand behind the "
			       "main thread, which is to have it back as its nap "
			       "ends — WRONG (#941, #1195)\n",
			       ran / 1000, ARM14_RAN_MAX_MS);
			return 0;
		}
	}
	/* A line of its own: the one below is near the console's 256 (#802). */
	printf("act_test: [14] the rounds took %ld ms at %u processor(s) "
	       "(#941)\n", took, cpus);
	if (asked < ARM14_ROUNDS / 2) {
		printf("act_test: [14] NOT ASKED — in %d of %d rounds alone each "
		       "of the child's three threads had had an answer from the "
		       "kernel when it was terminated: others held the processor "
		       "(#688)\n", asked, ARM14_ROUNDS);
		return ARM14_NOT_ASKED;
	}
	printf("act_test: [14] %d children terminated, %d of them with two "
	       "threads asking by syscall_task_info() and one by task_info()'s "
	       "message, all three answered before, and the kernel came through: "
	       "every child's port was a dead name after (#688)\n",
	       ARM14_ROUNDS, asked);
	return 1;
}

static int
arm_fourteen_terminate_inside_traps(void)
{
	mach_port_t	me = mach_task_self();
	vm_address_t	page = 0;
	kern_return_t	kr;
	int		r = 0;

	_Static_assert(ARM14_ROUNDS * ARM14_THREADS <= 4096, "a page of marks");
	kr = vm_allocate(me, &page, vm_page_size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [14] no page to share with the children: %d "
		       "— WRONG\n", kr);
		return 0;
	}
	kr = vm_inherit(me, page, vm_page_size, VM_INHERIT_SHARE);
	if (kr == KERN_SUCCESS) {
		arm14_answered =
		    (volatile unsigned char (*)[ARM14_THREADS]) page;
		r = arm_fourteen_rounds();
		arm14_answered = NULL;
	} else
		printf("act_test: [14] the page would not be shared with the "
		       "children: %d — WRONG\n", kr);
	(void) vm_deallocate(me, page, vm_page_size);
	return r;
}

/*
 * ── Arm fifty-four: create threads in a task as it is terminated (#935) ──
 *
 * thread_create() on another task runs thread_create_in() against THAT task,
 * which checked its active flag last.  A task_terminate() that wins the race
 * clears the flag, the create fails, and two things broke, a thread being two
 * objects then: one was left pointing at the other, which was freed, so the
 * caller's thread_terminate() wrote through freed memory; and while the first
 * was on the task's list and the second not yet made, task_info(
 * TASK_THREAD_TIMES_INFO) walked the list and asserted on it.  Both took a
 * kernel down in #934's A/Bs on OMEGA.
 *
 * So: a child task, one thread of this task making and unmaking threads in
 * it, another reading its thread times, and then this thread terminating it.
 * The kernel has to come through every round.  The widens hold each window
 * open; the ablations put each defect back.
 *
 * #940: and two more sending task_info()'s message to the child with no trap
 * first, on through the terminate, so that a request is in mach_msg's hot
 * path while another thread's refusal turns the child's name dead.  Every
 * helper is joined with a bound: a request queued where nothing answers is
 * said as WRONG rather than stopping the boot.  Every other round destroys
 * the child's name right after the terminate instead, so that a send right
 * whose port has died leaves the space by mach_port_destroy() too.
 */
#define	ARM54_ROUNDS	20
#define	ARM54_RUN_MS	5

static mach_port_t		arm54_child;
static volatile int		arm54_stop;
static volatile unsigned	arm54_made;
static volatile unsigned	arm54_late;
static volatile unsigned	arm54_asked;

/*
 * #940: each helper's MIG reply port, as it was before its last call.  The
 * trap answers both calls while the child is a task; once it is not, the
 * library sends the call as a message and sleeps on this port for the answer.
 */
static volatile mach_port_t	arm54_creator_reply;
static volatile mach_port_t	arm54_poller_reply;

/* #940: two messengers, and the reply port each receives on. */
#define	ARM54_MESSENGERS	2
static volatile mach_port_t	arm54_messenger_reply[ARM54_MESSENGERS];

/* How many messages a messenger sends after the stop, at most, before it
 * gives up on the name ever answering dead. */
#define	ARM54_AFTER_MAX	1000

/* Make and unmake threads in the child until told to stop or it is gone. */
static void *
arm54_creator(void *arg)
{
	mach_port_t	me = mach_task_self();

	(void) arg;
	while (!arm54_stop) {
		mach_port_t	t = MACH_PORT_NULL;
		kern_return_t	kr;

		arm54_creator_reply = mig_get_reply_port();
		kr = thread_create(arm54_child, &t);

		/*
		 * KERN_FAILURE comes from one place only: thread_create_in()
		 * finding the task inactive with the thread already made, the
		 * late failure (#935).  A task already gone is none by the time
		 * it gets there, and refused with KERN_INVALID_ARGUMENT.
		 */
		if (kr == KERN_FAILURE)
			arm54_late++;
		if (kr != KERN_SUCCESS)
			continue;	/* the child is gone, or will be */
		arm54_made++;
		(void) thread_terminate(t);
		(void) mach_port_deallocate(me, t);
	}
	return NULL;
}

/* Read the child's thread times, which walks its list of threads. */
static void *
arm54_poller(void *arg)
{
	(void) arg;
	while (!arm54_stop) {
		task_thread_times_info_data_t	times;
		mach_msg_type_number_t		n = TASK_THREAD_TIMES_INFO_COUNT;

		arm54_poller_reply = mig_get_reply_port();
		if (task_info(arm54_child, TASK_THREAD_TIMES_INFO,
			      (task_info_t) &times, &n) == KERN_SUCCESS)
			arm54_asked++;
	}
	return NULL;
}

/*
 * #940: task_info()'s message to the child, as [14]'s third thread sends it
 * and as the library sends it once the trap refuses -- but with no trap
 * first, which reads the name under the space's lock.  So a messenger is in
 * mach_msg's hot path all the time.  There are two: the first to send after
 * the death is the one whose refusal turns the child's name dead, and the
 * other is in the hot path meanwhile.  On through the terminate, until the
 * name answers dead.
 */
static void *
arm54_messenger(void *arg)
{
	mach_port_t	me = mach_task_self();
	mach_port_t	reply = mach_reply_port();
	unsigned	after = 0;

	arm54_messenger_reply[(int) (long) arg] = reply;
	for (;;) {
		union arm14_msg		m;
		mach_msg_return_t	mr = arm_fourteen_ask(arm54_child, reply,
							      &m);

		if (mr == MACH_SEND_INVALID_DEST)
			break;			/* the name is dead */
		if (mr == MACH_RCV_PORT_DIED)
			return NULL;		/* let out by arm54_join() */
		if (arm54_stop && ++after > ARM54_AFTER_MAX)
			break;
	}
	(void) mach_port_mod_refs(me, reply, MACH_PORT_RIGHT_RECEIVE, -1);
	return NULL;
}

/*
 * #940: a join with a bound.  A helper's last call after the terminate goes
 * to the child's dead name as a message, and its answer comes back at once,
 * a refusal; a request that went to a port with nothing behind it leaves
 * the helper asleep on its reply port for good, and this thread in its join.
 * So the join waits PATIENCE / 10 seconds at most, and one that does not
 * return says which helper and what it asked, then lets it out by destroying
 * its reply port, which ends the receive with MACH_RCV_PORT_DIED.  Answers
 * whether the helper came back by itself.
 */
static int
arm54_join(pthread_t t, int round, const char *who, const char *asked,
	   volatile mach_port_t *reply)
{
	struct timespec	deadline;
	mach_port_t	r;

	if (getclock(TIMEOFDAY, &deadline) != 0) {
		printf("act_test: [54] no clock to bound the join of the %s "
		       "— WRONG\n", who);
		return 0;
	}
	deadline.tv_sec += PATIENCE / 10;
	if (pthread_timedjoin_np(t, NULL, &deadline) == 0)
		return 1;
	r = *reply;
	printf("act_test: [54] round %d: the %s had not come back from "
	       "%s on the terminated child %d s later: its request went "
	       "where nothing answers — WRONG (#940)\n", round, who, asked,
	       PATIENCE / 10);
	if (r != MACH_PORT_NULL)
		(void) mach_port_destroy(mach_task_self(), r);
	if (getclock(TIMEOFDAY, &deadline) == 0) {
		deadline.tv_sec += PATIENCE / 10;
		if (pthread_timedjoin_np(t, NULL, &deadline) != 0)
			printf("act_test: [54] round %d: and the %s stayed "
			       "where it was with its reply port 0x%x "
			       "destroyed\n", round, who, (unsigned) r);
	}
	return 0;
}

static int
arm_fifty_four_create_on_a_dying_task(void)
{
	mach_port_t	me = mach_task_self();
	int		round;

	for (round = 0; round < ARM54_ROUNDS; round++) {
		pthread_t		creator, poller;
		pthread_t		messenger[ARM54_MESSENGERS];
		mach_port_type_t	type = 0;
		kern_return_t		kr, tkr;
		int			back, i;
		int			destroy = (round & 1) != 0;

		arm54_child = MACH_PORT_NULL;
		arm54_stop = 0;
		kr = task_create(me, NULL, 0, FALSE, &arm54_child);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [54] round %d: task_create answered "
			       "%d — WRONG\n", round, kr);
			return 0;
		}
		if (pthread_create(&creator, NULL, arm54_creator, NULL) != 0 ||
		    pthread_create(&poller, NULL, arm54_poller, NULL) != 0 ||
		    pthread_create(&messenger[0], NULL, arm54_messenger,
				   (void *) 0L) != 0 ||
		    pthread_create(&messenger[1], NULL, arm54_messenger,
				   (void *) 1L) != 0) {
			printf("act_test: [54] round %d: pthread_create failed "
			       "— WRONG\n", round);
			arm54_stop = 1;
			(void) task_terminate(arm54_child);
			(void) mach_port_deallocate(me, arm54_child);
			return 0;
		}

		nap(ARM54_RUN_MS);

		/*
		 * Terminate while a create may be mid-flight: the create then
		 * meets the cleared active flag.  Stop the helpers only after,
		 * so one is as likely as not to be inside thread_create_in().
		 */
		kr = task_terminate(arm54_child);

		/*
		 * #940: and every other round destroys the child's name right
		 * after, while the messengers send to it.  A send right whose
		 * port has died goes through ipc_right_destroy()'s own dead
		 * branch then, where in the other rounds the first refusal
		 * turns it into a dead name in ipc_right_check(): both drop the
		 * port's last reference, and both must clear the entry first.
		 */
		if (kr == KERN_SUCCESS && destroy)
			kr = mach_port_destroy(me, arm54_child);
		arm54_stop = 1;
		back = arm54_join(creator, round, "creator", "thread_create()",
				  &arm54_creator_reply);
		back = arm54_join(poller, round, "poller", "task_info()",
				  &arm54_poller_reply) && back;
		for (i = 0; i < ARM54_MESSENGERS; i++)
			back = arm54_join(messenger[i], round, "messenger",
					  "task_info()'s message",
					  &arm54_messenger_reply[i]) && back;
		if (!back) {
			(void) mach_port_deallocate(me, arm54_child);
			return 0;
		}

		if (destroy) {
			tkr = KERN_INVALID_NAME;
			if (kr == KERN_SUCCESS)
				tkr = mach_port_type(me, arm54_child, &type);
			if (kr != KERN_SUCCESS) {
				printf("act_test: [54] round %d: terminating the "
				       "child, or destroying its name after, "
				       "answered %d — WRONG\n", round, kr);
				return 0;
			}
			if (tkr != KERN_INVALID_NAME) {
				printf("act_test: [54] round %d: the terminated "
				       "child's name, destroyed, still answers %d "
				       "(type 0x%x) — WRONG\n", round, tkr, type);
				return 0;
			}
			continue;
		}

		if (kr == KERN_SUCCESS)
			kr = mach_port_type(me, arm54_child, &type);
		(void) mach_port_deallocate(me, arm54_child);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [54] round %d: terminating the child, "
			       "or asking about its port after, answered %d — "
			       "WRONG\n", round, kr);
			return 0;
		}
		if (!(type & MACH_PORT_TYPE_DEAD_NAME)) {
			printf("act_test: [54] round %d: the terminated child's "
			       "port is not a dead name (type 0x%x) — WRONG\n",
			       round, type);
			return 0;
		}
	}

	/* #802: two lines, neither past the console's 256 bytes. */
	printf("act_test: [54] %d tasks terminated while a thread made and "
	       "unmade threads in each (%u made, %u met the task gone after "
	       "the thread was attached)\n",
	       ARM54_ROUNDS, arm54_made, arm54_late);
	printf("act_test: [54] and another read its thread times (%u read), "
	       "every other child's name destroyed right after, and the "
	       "kernel came through (#935, #940)\n", arm54_asked);
	return 1;
}

/*
 * ── Arm fifty-five: a thread made while its task is being suspended runs
 *    only once the task does (#935) ──
 *
 * A new thread carries one hold for its user stop and one for each
 * task_suspend() in force on its task.  thread_create_in() read the task's
 * count at its top, with no lock, and listed the thread on the task much
 * later, under the task lock that task_suspend() and task_resume() count and
 * walk under.  A suspend that landed in between held every thread of the task
 * but the new one, which then ran in a suspended task once its user stop was
 * resumed.  (Before #935 the list came first and the same suspend was counted
 * twice: the thread stayed held after its task was resumed.)
 *
 * So, each round: a child that shares this program's text, a helper that
 * suspends it while this thread creates a thread in it, and the new thread set
 * to spin in that text, its user stop resumed.  While the task is suspended the
 * thread must not run; once the task is resumed it must.  The widen
 * 935-widen-create-terminate holds the window open: it delays the create
 * between attaching the thread and taking the task lock.
 */
#define	ARM55_ROUNDS	20
#define	ARM55_STACK	(4 * 4096)
#define	ARM55_SETTLE_MS	20
#define	ARM55_SAMPLES	10	/* a nap of 5 ms apart */
/*
 * The program's patience for a thread to run, PATIENCE tenths of a second in
 * naps of 5 ms.  It was 2000 ms, 400 naps of 5 ms, which lasted 20 each from
 * 963ca2cc until #1025: 8 s in every merge test it passed.  Since #1025 they
 * would last 2 s, and a second was too little once for a thread at one
 * processor under TCG to run (rpc_pair_start(), 27/11).
 */
#define	ARM55_BOUND_MS	(PATIENCE * 100)

static mach_port_t		arm55_child;
static volatile int		arm55_go;
static volatile kern_return_t	arm55_suspend_kr;

/* Where the new thread runs, in the child's copy of this text. */
static void
arm55_spin(void)
{
	for (;;)
		__asm__ __volatile__("pause");
}

/* Suspend the child the moment this thread's creator starts its create. */
static void *
arm55_suspender(void *arg)
{
	(void) arg;
	while (!arm55_go)
		continue;
	arm55_suspend_kr = task_suspend(arm55_child);
	return NULL;
}

/* The thread's run state, or -1 when it cannot be read. */
static int
arm55_run_state(mach_port_t t)
{
	thread_basic_info_data_t	info;
	mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;

	if (thread_info(t, THREAD_BASIC_INFO, (thread_info_t) &info, &n)
	    != KERN_SUCCESS)
		return -1;
	return info.run_state;
}

/*
 * One round; 1 when the thread ran exactly when its task let it.  A held
 * thread can read RUNNING for a moment, woken to look at its count again, so
 * it is taken for running only when every sample says so: a thread that
 * spins says so every time.
 */
static int
arm55_round(mach_port_t me, int round)
{
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	vm_address_t			stack = 0;
	mach_port_t			t = MACH_PORT_NULL;
	pthread_t			helper;
	kern_return_t			kr;
	int				ok = 0, rs = -1, i, running;
	struct act_window		w;

	arm55_child = MACH_PORT_NULL;
	arm55_go = 0;
	arm55_suspend_kr = KERN_FAILURE;
	kr = task_create(me, NULL, 0, TRUE, &arm55_child);
	if (kr == KERN_SUCCESS)
		kr = vm_allocate(arm55_child, &stack, ARM55_STACK, TRUE);
	if (kr != KERN_SUCCESS)
		printf("act_test: [55] round %d: no child to create in (%d) — "
		       "WRONG\n", round, kr);
	if (kr == KERN_SUCCESS &&
	    pthread_create(&helper, NULL, arm55_suspender, NULL) != 0) {
		printf("act_test: [55] round %d: pthread_create failed — "
		       "WRONG\n", round);
		kr = KERN_FAILURE;
	} else if (kr == KERN_SUCCESS) {
		/* Both at once: the suspend lands while the create runs. */
		arm55_go = 1;
		kr = thread_create(arm55_child, &t);
		(void) pthread_join(helper, NULL);
		if (kr != KERN_SUCCESS || arm55_suspend_kr != KERN_SUCCESS) {
			printf("act_test: [55] round %d: thread_create answered "
			       "%d and task_suspend %d — WRONG\n", round, kr,
			       arm55_suspend_kr);
			kr = KERN_FAILURE;
		}
	}
	if (kr == KERN_SUCCESS) {
		kr = thread_get_state(t, x86_64_THREAD_STATE,
				      (thread_state_t) &state, &count);
		if (kr == KERN_SUCCESS) {
			state.rip = (uint64_t) (uintptr_t) arm55_spin;
			state.rsp = (uint64_t) (stack + ARM55_STACK - 8);
			kr = thread_set_state(t, x86_64_THREAD_STATE,
					      (thread_state_t) &state, count);
		}
		if (kr == KERN_SUCCESS)
			kr = thread_resume(t);
		if (kr != KERN_SUCCESS)
			printf("act_test: [55] round %d: setting the thread up "
			       "answered %d — WRONG\n", round, kr);
	}
	if (kr == KERN_SUCCESS) {
		/* Its task still suspended, the thread must stay put. */
		nap(ARM55_SETTLE_MS);
		for (i = running = 0; i < ARM55_SAMPLES; i++) {
			if ((rs = arm55_run_state(t)) == TH_STATE_RUNNING)
				running++;
			nap(5);
		}
		if (running == ARM55_SAMPLES)
			printf("act_test: [55] round %d: a thread made while its "
			       "task was being suspended runs with the task "
			       "still suspended (%d of %d samples) — WRONG "
			       "(#935)\n", round, running, ARM55_SAMPLES);
		else {
			/* The task resumed, it must run. */
			(void) task_resume(arm55_child);
			/* #1009: a patience, counted; the line the clock's */
			act_window_start(&w, 5);
			for (;;) {
				if ((rs = arm55_run_state(t))
				    == TH_STATE_RUNNING ||
				    act_window_spent(&w, ARM55_BOUND_MS))
					break;
				(void) act_window_nap(&w);
			}
			if (rs == TH_STATE_RUNNING)
				ok = 1;
			else
				printf("act_test: [55] round %d: the thread is "
				       "still held %ld ms after its task was "
				       "resumed (run state %d) — WRONG (#935)\n",
				       round, act_window_ms(&w), rs);
		}
	}
	if (arm55_child != MACH_PORT_NULL) {
		(void) task_terminate(arm55_child);
		(void) mach_port_deallocate(me, arm55_child);
	}
	if (t != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, t);
	return ok;
}

static int
arm_fifty_five_created_while_suspended(void)
{
	mach_port_t	me = mach_task_self();
	int		round;

	for (round = 0; round < ARM55_ROUNDS; round++)
		if (!arm55_round(me, round))
			return 0;

	printf("act_test: [55] %d threads made while their task was being "
	       "suspended stayed put while it was suspended and ran once it "
	       "was resumed (#935)\n", ARM55_ROUNDS);
	return 1;
}

/*
 * ── Arm fifty-six: an abort of a thread running in user mode reaches it there,
 *    and does not outlive its return (#925) ──
 *
 * thread_abort() of a thread that is not waiting sets TH_ABORT, and every wait
 * the thread blocks in while the bit is set ends at once.  special_handler()
 * clears it, run through AST_APC on the way back to user mode.  For a thread
 * running in user mode on another processor that AST is only in the thread
 * until the processor copies it into need_ast[], which only its tick did, every
 * 10 ms, until act_set_apc() sent it the interrupt that does it (#925).
 *
 * So a thread spins in user mode, with no system call, while this one aborts
 * it, waits a millisecond by the clock and lets it go; then it makes two timed
 * futex waits on a word nobody touches.
 *
 *   - The first must time out.  A millisecond is far longer than an interrupt
 *     takes to arrive, and far shorter than the 10 ms between ticks, so
 *     without the interrupt the abort is mostly still pending and the wait
 *     ends at once.
 *   - The second must time out whatever the first did.  A first wait ended by
 *     the abort is still a switch away and back -- thread_select() keeps the
 *     running thread only at exactly TH_RUN, which TH_ABORT is not -- and the
 *     switch-in copies the thread's ASTs.  A bit that outlived that would
 *     end every wait after the abort.
 *
 * Before the interrupt, with the go given at once: at four processors the
 * first ended early in 300 rounds of 300 and the second in none; at one
 * processor neither, the abort reaching the thread at its switch-in.  With
 * the millisecond, 925-apc-no-interrupt at four processors: the first in 195
 * rounds of 200 under KVM and 174 of 200 under TCG (one boot 28 of 50), the
 * second in none; the fixed tree in none of 400, nor of 200 at one and two
 * processors (victus, 11/11).
 *
 * At one processor the two threads take turns on it, and a spin on either
 * side lasted until the spinner was preempted.  With the main thread spinning
 * until the victim was in its loop and the victim spinning until the go, the
 * rounds took 56.8 to 71.0 s, in a boot of 122 to 136 s that took 62 to 64 s
 * without them, and the push campaign of 78a623e2 ran out of its 330 minutes
 * on that (run 43042768930).  So the main thread naps until the victim is in
 * its loop, and at one processor the victim depresses its priority first (see
 * a56_victim()).  The nap's end preempts the victim there, in user mode; the
 * abort finds it preempted, and the question at one processor is whether the
 * switch back delivers it before the first wait.  The rounds took 4.0 s at one
 * processor and at four, where they had taken 3.0: the nap cost two ticks a
 * round, until #1025 made it the millisecond it asks.  As merged in 86d46d6a the depression was SWITCH_OPTION_DEPRESS's,
 * given back before thread_switch() returned, and the rounds took 4.2 to 4.4 s
 * at one processor on the aging rule (victus and OMEGA, 12/11).
 * 925-apc-no-interrupt was caught 4 of 4, the fixed tree passing 4 of 4 (entry
 * 14 on OMEGA, KVM and TCG, the trees alternated, 12/11).
 *
 * 🔴 NO SYSTEM CALL FROM THE VICTIM'S SPIN TO THE END OF ITS SECOND WAIT, NOT
 * EVEN THE CLOCK'S (#986).
 *
 * Since #1069 the way back to ring 3 reads the thread's own work at every
 * turn, so any system call the victim makes between its spin and its first
 * wait takes the abort on its return, interrupt or no interrupt.  It read the
 * clock there, to time its waits -- getclock() is clock_get_time(), a message
 * to the kernel -- and 925-apc-no-interrupt, caught in 47 to 50 rounds of 50
 * at every merge of the epic up to 722da1b6, was caught in none from #1069's
 * merge on, f357d547: the sweep of 06/12 read it NOT CAUGHT, and a bisection
 * of the 44 merges since 29/11 named it (OMEGA, TCG at four processors,
 * 08/12).  So the victim counts its waits by the TSC, read in user mode, and
 * this thread turns the counts into milliseconds by the rate it reads off the
 * gap, which it times by both clocks.
 */
#define	A56_ROUNDS	50
#define	A56_WAIT_MS	20
#define	A56_GAP_US	1000
#define	A56_NAP_MS	1	/* two ticks until #1025, a millisecond since */
#define	A56_DEPRESS_MS	100	/* longer than any nap: see a56_victim() */
#define	A56_DEPRESS_TRIES 10	/* depressions run out in a row: a56_victim() */
#define	A56_LATE_MS	5	/* half a slice: see the end (#1027) */
#define	A56_ALONE_MAX_MS 8000	/* the rounds at one processor: see the end */
#define	ARM56_NOT_ASKED	(-1)	/* others held the processor: see the end */

static volatile int		a56_spinning;
static volatile int		a56_go;
/*
 * Volatile like the flag it is published under: a plain global could be read
 * before the victim wrote it, the loop on a56_spinning being no barrier to the
 * compiler -- under KVM at four processors round 11 aborted MACH_PORT_NULL.
 */
static volatile mach_port_t	a56_self;
static volatile unsigned int	a56_word;	/* nobody wakes it */
static volatile kern_return_t	a56_kr[2];
static volatile unsigned long long a56_tsc[2];	/* each wait, by the TSC */
static long			a56_ms[2];	/* the same, by the gap's rate */
static int			a56_alone;	/* one processor */
static volatile unsigned long long a56_there;	/* the TSC, its loop begun */
static volatile kern_return_t	a56_depressed;
static volatile long		a56_switch_ms;	/* that call's, -1 unread */
static volatile int		a56_ran_out;	/* this round's, asked again */
static volatile int		a56_was_depressed;	/* 1, 0, -1 unread */

static long
a56_ms_between(const struct timespec *a, const struct timespec *b)
{
	return (long) (b->tv_sec - a->tv_sec) * 1000 +
	       (long) (b->tv_nsec - a->tv_nsec) / 1000000;
}

/*
 * #1022: what the processors did and what this task's threads took, read
 * before the rounds and after, so that at one processor the time others held
 * it is known.  A processor's state is counted at each tick (cpustat reads the
 * same); what this task's threads ran is the TSC's since #788, and was the
 * tick's before.  The sums are taken modulo 2^32, as the counters wrap, and
 * only their differences are used.
 */
struct a56_load {
	natural_t	busy;		/* ticks in user, nice and system */
	natural_t	ticks;		/* and in idle: every tick */
	long long	task_us;	/* this task's threads, dead and live */
};

static int
a56_load_read(struct a56_load *l)
{
	integer_t			buf[PROCESSOR_INFO_ARRAY_MAX];
	mach_msg_type_number_t		count = PROCESSOR_INFO_ARRAY_MAX, n;
	natural_t			cpus = 0, c;
	task_basic_info_data_t		dead;
	task_thread_times_info_data_t	live;
	mach_port_t			host = mach_host_self();
	kern_return_t			kr;

	kr = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &cpus, buf,
				 &count);
	(void) mach_port_deallocate(mach_task_self(), host);
	if (kr != KERN_SUCCESS || cpus == 0 ||
	    count != cpus * PROCESSOR_CPU_LOAD_INFO_COUNT)
		return -1;
	l->busy = l->ticks = 0;
	for (c = 0; c < cpus; c++) {
		const integer_t	*t = &buf[c * PROCESSOR_CPU_LOAD_INFO_COUNT];
		natural_t	b = (natural_t) t[CPU_STATE_USER] +
				    (natural_t) t[CPU_STATE_NICE] +
				    (natural_t) t[CPU_STATE_SYSTEM];

		l->busy += b;
		l->ticks += b + (natural_t) t[CPU_STATE_IDLE];
	}
	n = TASK_BASIC_INFO_COUNT;
	if (task_info(mach_task_self(), TASK_BASIC_INFO, (task_info_t) &dead,
		      &n) != KERN_SUCCESS)
		return -1;
	n = TASK_THREAD_TIMES_INFO_COUNT;
	if (task_info(mach_task_self(), TASK_THREAD_TIMES_INFO,
		      (task_info_t) &live, &n) != KERN_SUCCESS)
		return -1;
	l->task_us = ((long long) dead.user_time.seconds +
		      dead.system_time.seconds + live.user_time.seconds +
		      live.system_time.seconds) * 1000000 +
		     dead.user_time.microseconds + dead.system_time.microseconds +
		     live.user_time.microseconds + live.system_time.microseconds;
	return 0;
}

/*
 * #925: the victim's last depression ran out -- ended by its timer, which
 * thread_switch() answers KERN_ABORTED for, or found gone when read back
 * after a KERN_SUCCESS -- after its whole time, so it is asked again.  One
 * place for the victim's loop and the round's verdict, which must agree.
 */
static int
a56_depression_ran_out(void)
{
	return (a56_depressed == KERN_ABORTED ||
		(a56_depressed == KERN_SUCCESS && a56_was_depressed == 0)) &&
	       a56_switch_ms >= A56_DEPRESS_MS;
}

/* The TSC, read in user mode: no system call (#986). */
static unsigned long long
a56_rdtsc(void)
{
	return __builtin_ia32_rdtsc();
}

/*
 * Wait at least `us' microseconds by the clock -- a count of turns is no time
 * under TCG -- and answer how many it read, or -1 if it could not read it.
 * *tsc is how far the TSC went in the meantime, the rate the victim's counts
 * are turned into time by (#986).
 */
static long
a56_gap(long us, unsigned long long *tsc)
{
	struct timespec		t0, t;
	unsigned long long	c0;
	long			d;

	if (getclock(TIMEOFDAY, &t0) != 0)
		return -1;
	c0 = a56_rdtsc();
	do {
		if (getclock(TIMEOFDAY, &t) != 0)
			return -1;
		d = (long) (t.tv_sec - t0.tv_sec) * 1000000 +
		    (long) (t.tv_nsec - t0.tv_nsec) / 1000;
	} while (d < us);
	*tsc = a56_rdtsc() - c0;
	return d;
}

/*
 * The victim's count of a wait in milliseconds, at the rate of the gap: `gap'
 * microseconds by the clock in `tsc' turns of the TSC.  -1 when there is no
 * rate.
 */
static long
a56_tsc_ms(unsigned long long count, long gap, unsigned long long tsc)
{
	if (gap <= 0 || tsc == 0)
		return -1;
	return (long) (count * (unsigned long long) gap / tsc / 1000);
}

/* Spin in user mode until told, then wait twice on a word nobody wakes. */
static void *
a56_victim(void *arg)
{
	unsigned long long	c[3];
	int			i;

	(void) arg;
	a56_self = mach_thread_self();
	/*
	 * 🔴 AT ONE PROCESSOR, DEPRESSED IN ITS LOOP -- BY SWITCH_OPTION_IDLE,
	 * WHOSE DEPRESSION LASTS (#925).
	 *
	 * Below any priority the main thread can have, so that the end of its
	 * nap preempts this thread in its loop, in user mode: thread_setrun()
	 * preempts only for a better priority.  thread_switch() gives the
	 * depression back before it returns, for every option but
	 * SWITCH_OPTION_IDLE (syscall_subr.c: "Restore depressed priority unless
	 * we just did a SWITCH_OPTION_IDLE"), so SWITCH_OPTION_DEPRESS depresses
	 * a thread only while it waits to run again.  As merged in 86d46d6a this
	 * asked for DEPRESS, and the victim read itself depressed in its loop in
	 * none of 100 rounds at one processor (victus, 12/11).  The nap's end
	 * preempted it all the same, because it had used the processor while
	 * the main thread slept, and usage is what a timesharing priority is
	 * made of -- the aging rule's doing, which is what the depression was
	 * there to take the rounds off.  With IDLE, depressed in 100 of 100,
	 * and the rounds take at one processor the 4.0 s they take at four.  At
	 * more processors this one keeps its priority and its processor, and is
	 * running there when the abort comes.
	 */
	if (a56_alone) {
		policy_timeshare_info_data_t	ts;
		mach_msg_type_number_t		n = POLICY_TIMESHARE_INFO_COUNT;
		struct timespec			s[2];

		/*
		 * 🔴 A DEPRESSION THAT RAN OUT WHILE THIS THREAD WAITED TO RUN
		 * IS ASKED AGAIN; ONE THAT ENDED BEFORE ITS TIME IS WRONG (#925).
		 *
		 * thread_switch() blocks when anything else is ready, and at the
		 * lowest priority this thread runs again only once nothing else
		 * is: the depression's own timer can end it first, and for
		 * SWITCH_OPTION_IDLE thread_switch() then answers KERN_ABORTED.
		 * That timer is the only thing on the way that ends it --
		 * thread_abort() does not -- and it ran out in 2 of the 44 boots
		 * at one processor under TCG of a merge test, with the boot's
		 * other tests on the processor, and in none of 44 under KVM
		 * (OMEGA, 13/11).  So the call is timed: KERN_ABORTED after the
		 * whole depression is asked again, up to A56_DEPRESS_TRIES times
		 * in a row, and before it is a depression something else ended.
		 *
		 * Ten in a row and the round goes on with this thread at its own
		 * priority, counted as held: in the next merge test it ran out
		 * ten times in a row in entry 53, whose -t holds the processor
		 * on purpose (#688).  The round's abort is asked all the same,
		 * at worst after a quantum, and the bound on the rounds' time
		 * still holds.  A depressed thread kept off a processor nothing
		 * else wanted would be counted there too, which is why the line
		 * says how many rounds were held.
		 *
		 * A depression found gone when read back ran out the same way:
		 * thread_switch() answered KERN_SUCCESS with this thread still
		 * depressed, and the processor was held past the depression's
		 * time before the reading -- entry 55, -t again, at one processor
		 * in the merge test of a869dac2 (OMEGA, 13/11).  So the reading
		 * is inside the loop and the clock is read after it: found gone
		 * after the whole depression is asked again, and before it is
		 * WRONG, as for KERN_ABORTED.  a56_depression_ran_out() says
		 * which, here and in the round's verdict.
		 */
		for (;;) {
			int	clocked = getclock(TIMEOFDAY, &s[0]) == 0;

			a56_depressed = thread_switch(MACH_PORT_NULL,
						      SWITCH_OPTION_IDLE,
						      A56_DEPRESS_MS);
			/*
			 * And read back: that is how the depression that was
			 * not there was found.  A call that answered
			 * KERN_SUCCESS said nothing of the priority the thread
			 * then ran at.
			 */
			n = POLICY_TIMESHARE_INFO_COUNT;
			if (thread_info(a56_self, THREAD_SCHED_TIMESHARE_INFO,
					(thread_info_t) &ts, &n) != KERN_SUCCESS)
				a56_was_depressed = -1;
			else
				a56_was_depressed = ts.depressed ? 1 : 0;
			a56_switch_ms = clocked &&
					getclock(TIMEOFDAY, &s[1]) == 0 ?
					a56_ms_between(&s[0], &s[1]) : -1;
			if (!a56_depression_ran_out())
				break;
			a56_ran_out++;
			if (a56_ran_out == A56_DEPRESS_TRIES)
				break;
		}
	}
	a56_there = a56_rdtsc();
	a56_spinning = 1;
	while (!a56_go)
		__asm__ __volatile__("pause");
	/*
	 * The first system call after the spin is the first wait, and none
	 * comes between the two: the clock is the TSC's (#986, see the arm).
	 */
	c[0] = a56_rdtsc();
	for (i = 0; i < 2; i++) {
		a56_kr[i] = urmach_futex((unsigned int *) &a56_word,
					 URMACH_FUTEX_WAIT |
					 URMACH_FUTEX_PRIVATE, 0, A56_WAIT_MS,
					 0);
		c[i + 1] = a56_rdtsc();
		a56_tsc[i] = c[i + 1] - c[i];
	}
	/*
	 * Not back to the pool depressed: thread_abort() does not end a
	 * depression, and this one would follow the thread into whatever
	 * pthread_create() reuses it next, at the lowest priority, until its
	 * timer.  KERN_NOT_DEPRESSED, if the timer came first, is as good.
	 */
	if (a56_alone)
		(void) thread_depress_abort(a56_self);
	return NULL;
}

static int
arm_fifty_six_abort_reaches_user_mode(void)
{
	mach_port_t	me = mach_task_self();
	unsigned	cpus = processors();
	int		round, i, early[2] = { 0, 0 }, depressed = 0, ran_out = 0;
	int		held = 0, late = 0;
	long		gap, shortest_gap = 0, worst[2] = { 0, 0 }, took;
	unsigned long long gap_tsc = 0;	/* the TSC over the gap (#986) */
	unsigned long long seen;	/* and as the victim was seen (#1027) */
	kern_return_t	kr, worst_kr[2] = { KERN_OPERATION_TIMED_OUT,
					    KERN_OPERATION_TIMED_OUT };
	struct timespec	start, end;
	struct a56_load	before, after;
	int		loaded;
	int		least = least_timeout_ms();
	long		others = 0;	/* ms others held the processor */

	/*
	 * How long the rounds take, read by the clock and said on the line:
	 * at one processor they cost every boot about 75 s, and only the
	 * campaign's running out of time showed it (#925).
	 */
	if (getclock(TIMEOFDAY, &start) != 0) {
		printf("act_test: [56] the clock could not be read to time "
		       "the rounds — WRONG (#925)\n");
		return 0;
	}
	a56_alone = cpus <= 1;
	/*
	 * At one processor, whether or not the victim depresses: a tree whose
	 * victim does not is judged on this reading as much (#1022).
	 */
	loaded = cpus <= 1 && a56_load_read(&before) == 0;
	for (round = 0; round < A56_ROUNDS; round++) {
		pthread_t	victim;
		kern_return_t	napped = MACH_RCV_TIMED_OUT;

		a56_spinning = a56_go = 0;
		a56_self = MACH_PORT_NULL;
		a56_kr[0] = a56_kr[1] = KERN_FAILURE;
		a56_tsc[0] = a56_tsc[1] = 0;
		a56_depressed = KERN_SUCCESS;
		a56_switch_ms = -1;
		a56_ran_out = 0;
		a56_was_depressed = 1;	/* read by the victim at one processor */
		if (pthread_create(&victim, NULL, a56_victim, NULL) != 0) {
			printf("act_test: [56] round %d: pthread_create failed "
			       "— WRONG\n", round);
			return 0;
		}
		/*
		 * Asleep until it is in its loop, a nap at a time: a spin here
		 * held, at one processor, the processor the victim needed to
		 * get there until the quantum ran out (#925).
		 */
		while (!a56_spinning && napped == MACH_RCV_TIMED_OUT)
			napped = nap(A56_NAP_MS);
		seen = a56_rdtsc();
		if (napped != MACH_RCV_TIMED_OUT) {
			a56_go = 1;
			(void) pthread_join(victim, NULL);
			(void) mach_port_deallocate(me, a56_self);
			printf("act_test: [56] round %d: a nap answered 0x%x, not "
			       "a timeout — WRONG (#925)\n", round, napped);
			return 0;
		}
		/* It is in its loop, in user mode, making no system call. */
		kr = thread_abort(a56_self);
		gap = a56_gap(A56_GAP_US, &gap_tsc);
		a56_go = 1;
		(void) pthread_join(victim, NULL);
		(void) mach_port_deallocate(me, a56_self);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [56] round %d: thread_abort answered "
			       "%d — WRONG\n", round, kr);
			return 0;
		}
		/* Late: see the end.  A round held is not the scheduler's. */
		if (cpus <= 1 && a56_ran_out < A56_DEPRESS_TRIES &&
		    a56_tsc_ms(seen - a56_there, gap, gap_tsc) >= A56_LATE_MS)
			late++;
		/*
		 * Held: the depression ran out A56_DEPRESS_TRIES times in a row,
		 * the processor taken by others, and the round went on with the
		 * victim at its own priority (see a56_victim()).
		 */
		if (a56_ran_out == A56_DEPRESS_TRIES && a56_depression_ran_out())
			held++;
		else if (a56_depressed != KERN_SUCCESS) {
			if (a56_depressed != KERN_ABORTED)
				printf("act_test: [56] round %d: thread_switch() "
				       "with SWITCH_OPTION_IDLE answered %d — "
				       "WRONG (#925)\n", round, a56_depressed);
			else if (a56_switch_ms < 0)
				printf("act_test: [56] round %d: thread_switch() "
				       "with SWITCH_OPTION_IDLE answered "
				       "KERN_ABORTED, and the clock could not be "
				       "read to say whether its depression had run "
				       "out — WRONG (#925)\n", round);
			else if (a56_switch_ms < A56_DEPRESS_MS)
				printf("act_test: [56] round %d: thread_switch() "
				       "with SWITCH_OPTION_IDLE answered "
				       "KERN_ABORTED after %ld ms, before its %d ms "
				       "depression could run out: something ended "
				       "it early — WRONG (#925)\n", round,
				       a56_switch_ms, A56_DEPRESS_MS);
			else if (a56_ran_out < A56_DEPRESS_TRIES)
				printf("act_test: [56] round %d: at one processor "
				       "the victim's depression ran out %d time(s) "
				       "and it asked no more, the last after %ld "
				       "ms, short of its %d tries — WRONG (#925)\n",
				       round, a56_ran_out, a56_switch_ms,
				       A56_DEPRESS_TRIES);
			else
				printf("act_test: [56] round %d: at one processor "
				       "the victim's depression ran out %d time(s) "
				       "in a row before it ran again, the last "
				       "after %ld ms: something held the processor "
				       "that long — WRONG (#925)\n", round,
				       a56_ran_out, a56_switch_ms);
			return 0;
		} else if (a56_alone && a56_was_depressed != 1) {
			if (a56_was_depressed < 0)
				printf("act_test: [56] round %d: at one processor "
				       "the victim could not read its priority in "
				       "its loop, thread_switch() having answered "
				       "%d — WRONG (#925)\n", round, a56_depressed);
			else if (a56_switch_ms < 0)
				printf("act_test: [56] round %d: at one processor "
				       "the victim read itself not depressed in its "
				       "loop, and the clock could not be read to say "
				       "whether its depression had run out — WRONG "
				       "(#925)\n", round);
			else
				printf("act_test: [56] round %d: at one processor "
				       "the victim read itself not depressed in its "
				       "loop %ld ms after it asked, before its %d ms "
				       "depression could run out, thread_switch() "
				       "having answered %d: the end of the main "
				       "thread's nap is to preempt it by its priority "
				       "— WRONG (#925)\n", round, a56_switch_ms,
				       A56_DEPRESS_MS, a56_depressed);
			return 0;
		} else if (a56_alone)
			depressed++;
		ran_out += a56_ran_out;
		if (gap < 0) {
			printf("act_test: [56] round %d: the clock could not be "
			       "read to wait after the abort — WRONG\n", round);
			return 0;
		}
		if (round == 0 || gap < shortest_gap)
			shortest_gap = gap;
		for (i = 0; i < 2; i++) {
			a56_ms[i] = a56_tsc_ms(a56_tsc[i], gap, gap_tsc);
			if (a56_kr[i] == KERN_OPERATION_TIMED_OUT)
				continue;
			if (++early[i] == 1 || a56_ms[i] < worst[i]) {
				worst[i] = a56_ms[i];
				worst_kr[i] = a56_kr[i];
			}
		}
	}

	if (early[0] > 0) {
		printf("act_test: [56] an abort of a thread spinning in user mode "
		       "was still pending when it waited, %ld us or more later: "
		       "the first of two %d ms futex waits ended early in %d of "
		       "%d rounds (the shortest after %ld ms, answering 0x%x), "
		       "the second in %d — WRONG (#925)\n", shortest_gap,
		       A56_WAIT_MS, early[0], A56_ROUNDS, worst[0], worst_kr[0],
		       early[1]);
		return 0;
	}
	if (early[1] > 0) {
		printf("act_test: [56] an abort of a thread spinning in user mode "
		       "outlived its return there: the second of two %d ms futex "
		       "waits ended early in %d of %d rounds (the shortest after "
		       "%ld ms, answering 0x%x), the first in none — WRONG "
		       "(#925)\n", A56_WAIT_MS, early[1], A56_ROUNDS, worst[1],
		       worst_kr[1]);
		return 0;
	}
	if (getclock(TIMEOFDAY, &end) != 0) {
		printf("act_test: [56] the clock could not be read to time "
		       "the rounds — WRONG (#925)\n");
		return 0;
	}
	took = a56_ms_between(&start, &end);
	/*
	 * 🔴 AT ONE PROCESSOR THE ROUNDS STAND ON THE SCHEDULER, AND ARE JUDGED
	 * FOR IT (#925, #785).
	 *
	 * The nap's end preempts the victim only because thread_setrun() gives
	 * the processor to a woken thread of better priority.  With the two
	 * threads spinning for each other, each round waited for a quantum,
	 * and the rounds took 56.8 to 71.0 s where they take 4.0 (victus,
	 * 12/11) -- a cost no line said, until a campaign ran out of its time
	 * on it.  What they take is ticks, the nap's and the waits', more than
	 * processor time: a change to the preemption rule meets this line
	 * first.  The victim's depression is judged in every round above, so
	 * this one is about what the scheduler makes of it.
	 *
	 * That was with quanta of 100 ms.  A slice is 10 (#1027), the same two
	 * spins cost a second in the fifty rounds, and the time that these take
	 * tells nothing of it.  So each round says how long the victim had been
	 * in its loop when the main thread ran: for what was left of a nap, or
	 * of its slice where the nap's end does not preempt it.  More than half
	 * of the rounds late by half a slice is WRONG -- but where the tick
	 * alone ends a nap: it ends a slice as well, and which of the two let
	 * the main thread run cannot be told.
	 *
	 * The rounds' time keeps the bound that it had, 30 s until #1189 and 8
	 * since, between what the spins cost then and the 5.2 s that the rounds
	 * took at the most, besides the time others held, in the 4470 boots of
	 * GitHub's runners where others held no more than half (24/12).
	 *
	 * 🔴 AND ONLY OF IT: THE TIME OTHERS HELD THE PROCESSOR IS TAKEN OUT
	 * (#1022).
	 *
	 * The boot's other tests run beside these rounds.  A thread of another
	 * task that the main thread wakes behind, at its own priority, keeps
	 * the processor until its quantum ends, and the round waits for it as
	 * it would for the victim's.  In the merge tests of 28/11 the rounds
	 * took 65.3 and 32.3 s in 2 of 100 boots under TCG at one processor,
	 * where in about 700 before they never passed 10.3 s; in the 32 s one
	 * a test's sixty forked processes ran during them.  So the processor's
	 * busy ticks and this task's time are read before the rounds and after
	 * (a56_load_read()), the time others held the processor is said, and
	 * the bound judges the rest.  When others held more than half of the
	 * rounds, the rest is too little to tell what the scheduler made of the
	 * victim, and the arm is not asked: that is looked at first, since what
	 * is left there, up to 21.1 s of 69.2, is the reading's error as much as
	 * the rounds'.  A reading refused leaves the rounds judged whole, as
	 * before.
	 */
	if (cpus <= 1) {
		if (loaded && a56_load_read(&after) == 0) {
			natural_t	busy = after.busy - before.busy;
			natural_t	ticks = after.ticks - before.ticks;
			long long	ours = (after.task_us - before.task_us) /
					       1000;
			long long	busy_ms = ticks ?
					  (long long) took * busy / ticks : 0;

			others = busy_ms > ours ? (long) (busy_ms - ours) : 0;
			printf("act_test: [56] at one processor others held it "
			       "%ld ms of the rounds' %ld: %u of its %u ticks "
			       "were busy, %lld ms of them this task's; the "
			       "main thread ran late in %d rounds of %d "
			       "(#1022)\n", others, took, busy, ticks, ours,
			       late, A56_ROUNDS);
		} else
			printf("act_test: [56] at one processor the time others "
			       "held it could not be read, and the rounds are "
			       "judged whole (#1022)\n");
	}
	if (a56_alone) {
		/*
		 * A line of its own, said whatever the verdict: the one below
		 * is near the console's 256 (#802).
		 */
		printf("act_test: [56] at one processor the victim read itself "
		       "depressed in its loop in %d of %d rounds, by "
		       "SWITCH_OPTION_IDLE; %d depressions ran out and were "
		       "asked again, and %d rounds ran undepressed, the "
		       "processor held (#925)\n",
		       depressed, A56_ROUNDS, ran_out, held);
	}
	if (cpus <= 1 && others > took / 2) {
		printf("act_test: [56] NOT ASKED — at one processor others held "
		       "it %ld ms of the rounds' %ld, more than half: what is "
		       "left cannot tell whether the end of the main thread's "
		       "nap preempts the victim at once (#1022)\n", others, took);
		return ARM56_NOT_ASKED;
	}
	if (cpus <= 1 && least > A56_NAP_MS)
		printf("act_test: [56] at one processor not judged by how late "
		       "the main thread ran: no timeout is under %d ms here, "
		       "as the kernel says, where its nap is of %d (#1027)\n",
		       least, A56_NAP_MS);
	else if (cpus <= 1 && late > A56_ROUNDS / 2) {
		printf("act_test: [56] in %d of %d rounds at one processor the "
		       "main thread ran %d ms or more after the victim was in "
		       "its loop, where its nap is of %d: the nap's end is to "
		       "preempt the victim at once — WRONG (#1027, #925)\n",
		       late, A56_ROUNDS, A56_LATE_MS, A56_NAP_MS);
		return 0;
	}
	if (cpus <= 1 && took - others > A56_ALONE_MAX_MS) {
		printf("act_test: [56] the rounds took %ld ms at one processor, "
		       "more than %d ms besides the %ld ms others held it: the "
		       "end of the main thread's nap is to preempt the victim at "
		       "once — WRONG (#925, #785)\n",
		       took, A56_ALONE_MAX_MS, others);
		return 0;
	}
	printf("act_test: [56] an abort of a thread spinning in user mode was "
	       "spent before it waited: in %d rounds both of two %d ms futex "
	       "waits made %ld us or more after it timed out; the rounds took "
	       "%ld ms at %u processor(s) (#925)\n",
	       A56_ROUNDS, A56_WAIT_MS, shortest_gap, took, cpus);
	return 1;
}

/*
 * ── Arm fifty-seven: a task terminated while its thread asks a port of its
 *    own through mach_msg()'s hot path (#940) ──
 *
 * The hot path resolves a request's two names with nothing locked, in an RCU
 * read section, and a thread of a task being terminated can still be inside
 * mach_msg() after its space has died (#688).  ipc_space_destroy() clears
 * is_active, then ipc_right_clean() drops each entry's reference and leaves
 * the entry naming its port: a port whose receive right was in that space
 * dies, and its memory goes back to its zone a grace period later, while the
 * dead space's table still names it.  So the resolve asks whether the space
 * is alive before it touches a port.
 *
 * Each round makes a child with this task's memory and a port in its space,
 * the receive right and a send right under one name, and starts two threads
 * in it: one receives on the port and answers, the other asks it, an RPC
 * that takes the hot path.  After ARM57_RUN_MS the child is terminated from
 * here.  The kernel must come through every round, and the child's port must
 * be a dead name after each one.  As in [14], the threads use traps only,
 * and from here nothing shows whether the asking thread was in the window
 * when its space died: 940-widen-dead-space puts it to sleep before its
 * resolve, where task_terminate() stops it and lets it go, and holds it
 * until the port is back in its zone; 940-dead-space-read takes the check
 * out, and 940-probe-given-back sees the port's lock taken in the zone.
 */
#define	ARM57_ROUNDS	20
#define	ARM57_RUN_MS	5
#define	ARM57_STACK	(16 * 1024)
#define	ARM57_ID	5757	/* the question's msgh_id: 940-widen-dead-space
				   knows it */

union arm57_msg {
	mach_msg_header_t	head;
	char			room[128];
};

/* The child's server: receives the question on `name' and answers it. */
static void
arm_fifty_seven_server(mach_port_t name)
{
	union arm57_msg	m;

	for (;;) {
		if (mach_msg_overwrite_trap(&m.head, MACH_RCV_MSG, 0, sizeof(m),
					    name, MACH_MSG_TIMEOUT_NONE,
					    MACH_PORT_NULL,
					    (mach_msg_header_t *) 0, 0)
		    != MACH_MSG_SUCCESS)
			continue;
		m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE,
						  0);
		m.head.msgh_size = sizeof(m.head);
		m.head.msgh_local_port = MACH_PORT_NULL;
		m.head.msgh_id = ARM57_ID + 100;
		(void) mach_msg_overwrite_trap(&m.head, MACH_SEND_MSG,
					       sizeof(m.head), 0,
					       MACH_PORT_NULL,
					       MACH_MSG_TIMEOUT_NONE,
					       MACH_PORT_NULL,
					       (mach_msg_header_t *) 0, 0);
	}
}

/* The child's asker: the RPC to `name', for ever, as a MIG stub sends it. */
static void
arm_fifty_seven_asker(mach_port_t name)
{
	mach_port_t	reply = mach_reply_port();
	union arm57_msg	m;

	for (;;) {
		m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
						  MACH_MSG_TYPE_MAKE_SEND_ONCE);
		m.head.msgh_size = sizeof(m.head);
		m.head.msgh_remote_port = name;
		m.head.msgh_local_port = reply;
		m.head.msgh_id = ARM57_ID;
		(void) mach_msg_overwrite_trap(&m.head,
					       MACH_SEND_MSG | MACH_RCV_MSG,
					       sizeof(m.head), sizeof(m), reply,
					       MACH_MSG_TIMEOUT_NONE,
					       MACH_PORT_NULL,
					       (mach_msg_header_t *) 0, 0);
	}
}

/* A thread of the child, started at `fn' with `name' as its argument. */
static kern_return_t
arm_fifty_seven_start(mach_port_t child, void (*fn)(mach_port_t),
		      mach_port_t name)
{
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	vm_address_t			stack = 0;
	mach_port_t			th = MACH_PORT_NULL;
	kern_return_t			kr;

	kr = vm_allocate(child, &stack, ARM57_STACK, TRUE);
	if (kr == KERN_SUCCESS)
		kr = thread_create(child, &th);
	if (kr == KERN_SUCCESS)
		kr = thread_get_state(th, x86_64_THREAD_STATE,
				      (thread_state_t) &state, &count);
	if (kr == KERN_SUCCESS) {
		/* As a call leaves it, with its argument in rdi. */
		state.rip = (uint64_t) (uintptr_t) fn;
		state.rsp = (uint64_t) (stack + ARM57_STACK - 8);
		state.rdi = (uint64_t) name;
		kr = thread_set_state(th, x86_64_THREAD_STATE,
				      (thread_state_t) &state, count);
	}
	if (kr == KERN_SUCCESS)
		kr = thread_resume(th);
	if (th != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), th);
	return kr;
}

static int
arm_fifty_seven_dead_space(void)
{
	mach_port_t	me = mach_task_self();
	int		round;

	for (round = 0; round < ARM57_ROUNDS; round++) {
		mach_port_t		child = MACH_PORT_NULL;
		mach_port_t		name = MACH_PORT_NULL;
		mach_port_t		send = MACH_PORT_NULL;
		mach_msg_type_name_t	sendtype;
		mach_port_type_t	type;
		kern_return_t		kr;

		/*
		 * The port's receive right made in the child's space, a send
		 * right made from it, and that send right given back under the
		 * same name: one entry with both, so that the child's death
		 * takes the port's last reference with it.
		 */
		kr = task_create(me, NULL, 0, TRUE, &child);
		if (kr == KERN_SUCCESS)
			kr = mach_port_allocate(child, MACH_PORT_RIGHT_RECEIVE,
						&name);
		if (kr == KERN_SUCCESS)
			kr = mach_port_extract_right(child, name,
						     MACH_MSG_TYPE_MAKE_SEND,
						     &send, &sendtype);
		if (kr == KERN_SUCCESS) {
			/* moved with the request, whatever the answer */
			kr = mach_port_insert_right(child, name, send,
						    MACH_MSG_TYPE_MOVE_SEND);
			send = MACH_PORT_NULL;
		}
		if (kr == KERN_SUCCESS)
			kr = arm_fifty_seven_start(child,
						   arm_fifty_seven_server,
						   name);
		if (kr == KERN_SUCCESS)
			kr = arm_fifty_seven_start(child, arm_fifty_seven_asker,
						   name);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [57] round %d: a child with a port of "
			       "its own and two threads could not be started "
			       "(%d) — WRONG\n", round, kr);
			if (child != MACH_PORT_NULL) {
				(void) task_terminate(child);
				(void) mach_port_deallocate(me, child);
			}
			return 0;
		}

		nap(ARM57_RUN_MS);

		kr = task_terminate(child);
		if (kr == KERN_SUCCESS)
			kr = mach_port_type(me, child, &type);
		(void) mach_port_deallocate(me, child);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [57] round %d: terminating the child, or "
			       "asking about its port after, answered %d — "
			       "WRONG\n", round, kr);
			return 0;
		}
		if (!(type & MACH_PORT_TYPE_DEAD_NAME)) {
			printf("act_test: [57] round %d: the terminated child's "
			       "port is not a dead name (type 0x%x) — WRONG\n",
			       round, type);
			return 0;
		}
	}

	printf("act_test: [57] %d children terminated, each with a thread "
	       "asking a port of its own through mach_msg()'s hot path, and "
	       "the kernel came through: every child's port was a dead name "
	       "after (#940)\n", ARM57_ROUNDS);
	return 1;
}

/*
 * Arm fifty-eight: a task carries a name (#963).
 *
 * urmach_task_set_name names a task and urmach_task_get_name reads the name
 * back, whole: a driver task is to be named after its device.  Asked of this
 * task, and of a child made the way fork() makes one after this task was
 * named -- which must be born with no name, since a child of a driver is not
 * the device.  Then what may not be a name:
 *
 *  - 32 characters, sent without a terminator so that they reach the kernel,
 *    and a name with a tab, and one with DEL: KERN_INVALID_ARGUMENT, with the
 *    name before left as it was -- nothing is cut;
 *  - 40 characters and their terminator: MIG's own stub refuses them before
 *    sending, MIG_ARRAY_TOO_LARGE, and the name is still the one before.
 *
 * And the edges of what may: 31 characters, the most a name holds; a name
 * sent without its terminator, which is the bytes sent; and an empty one,
 * which takes the name away.  Every name read back is printed as it was read.
 */
#define	ARM58_NAME	"act_test@58"
#define	ARM58_CHILD	"child@58"
#define	ARM58_LONGEST	"0123456789abcdefghijklmnopqrstu"	/* 31 */
#define	ARM58_TOO_LONG	"0123456789abcdefghijklmnopqrstuv"	/* 32 */
#define	ARM58_FAR_TOO_LONG "0123456789abcdefghijklmnopqrstuvwxyz0123" /* 40 */
#define	ARM58_NO_NUL	"nonul@58"

/* `task''s name into `out' (URMACH_TASK_NAME_MAX bytes), terminated. */
static kern_return_t
arm58_get(mach_port_t task, char *out)
{
	urmach_task_name_data_t		buf;
	mach_msg_type_number_t		cnt = URMACH_TASK_NAME_MAX;
	kern_return_t			kr;

	memset(buf, 0, sizeof buf);
	out[0] = '\0';
	kr = urmach_task_get_name(task, buf, &cnt);
	if (kr != KERN_SUCCESS)
		return kr;
	if (cnt > URMACH_TASK_NAME_MAX)
		return KERN_FAILURE;
	memcpy(out, buf, cnt);
	out[cnt < URMACH_TASK_NAME_MAX ? cnt : URMACH_TASK_NAME_MAX - 1] = '\0';
	return KERN_SUCCESS;
}

/* Name `task' with the `cnt' bytes at `name'. */
static kern_return_t
arm58_set(mach_port_t task, const char *name, mach_msg_type_number_t cnt)
{
	return urmach_task_set_name(task, (char *) name, cnt);
}

/* Is `task''s name `want'?  Says WRONG, with what was read, if not. */
static int
arm58_is(mach_port_t task, const char *who, const char *after,
	 const char *want)
{
	char		got[URMACH_TASK_NAME_MAX];
	kern_return_t	kr = arm58_get(task, got);

	if (kr != KERN_SUCCESS) {
		printf("act_test: [58] %s's name could not be read after %s "
		       "(0x%x) — WRONG\n", who, after, kr);
		return 0;
	}
	if (strcmp(got, want) != 0) {
		printf("act_test: [58] after %s, %s's name reads \"%s\", not "
		       "\"%s\" — WRONG\n", after, who, got, want);
		return 0;
	}
	return 1;
}

/* A name that must be refused with `want', leaving this task's as it was. */
static int
arm58_refused(const char *what, const char *name, mach_msg_type_number_t cnt,
	      kern_return_t want)
{
	kern_return_t kr = arm58_set(mach_task_self(), name, cnt);

	if (kr != want) {
		printf("act_test: [58] %s answered 0x%x, not 0x%x — WRONG\n",
		       what, kr, want);
		return 0;
	}
	return arm58_is(mach_task_self(), "this task", what, ARM58_NAME);
}

static int
arm_fifty_eight_task_name(void)
{
	mach_port_t	me = mach_task_self();
	mach_port_t	child = MACH_PORT_NULL;
	char		got[URMACH_TASK_NAME_MAX];
	kern_return_t	kr;
	int		ok = 1;

	kr = arm58_set(me, ARM58_NAME, sizeof ARM58_NAME);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [58] naming this task \"%s\" answered 0x%x — "
		       "WRONG\n", ARM58_NAME, kr);
		return 0;
	}
	if (!arm58_is(me, "this task", "naming it", ARM58_NAME))
		return 0;

	kr = task_create(me, NULL, 0, TRUE, &child);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [58] a child could not be made (0x%x) — "
		       "WRONG\n", kr);
		return 0;
	}
	ok &= arm58_is(child, "a child made after this task was named",
		       "its birth", "");
	kr = arm58_set(child, ARM58_CHILD, sizeof ARM58_CHILD);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [58] naming the child through its port "
		       "answered 0x%x — WRONG\n", kr);
		ok = 0;
	} else
		ok &= arm58_is(child, "the child", "naming it", ARM58_CHILD);
	(void) task_terminate(child);
	(void) mach_port_deallocate(me, child);

	ok &= arm58_refused("a name of 32 characters",
			    ARM58_TOO_LONG, sizeof ARM58_TOO_LONG - 1,
			    KERN_INVALID_ARGUMENT);
	ok &= arm58_refused("a name with a tab", "act\ttest", 9,
			    KERN_INVALID_ARGUMENT);
	ok &= arm58_refused("a name with DEL", "act\177test", 9,
			    KERN_INVALID_ARGUMENT);
	ok &= arm58_refused("a name of 40 characters", ARM58_FAR_TOO_LONG,
			    sizeof ARM58_FAR_TOO_LONG, MIG_ARRAY_TOO_LARGE);

	kr = arm58_set(me, ARM58_LONGEST, sizeof ARM58_LONGEST);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [58] a name of 31 characters answered 0x%x — "
		       "WRONG\n", kr);
		ok = 0;
	} else
		ok &= arm58_is(me, "this task", "a name of 31 characters",
			       ARM58_LONGEST);
	kr = arm58_set(me, ARM58_NO_NUL, sizeof ARM58_NO_NUL - 1);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [58] a name sent without its terminator "
		       "answered 0x%x — WRONG\n", kr);
		ok = 0;
	} else
		ok &= arm58_is(me, "this task", "a name sent without its "
			       "terminator", ARM58_NO_NUL);
	kr = arm58_set(me, "", 1);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [58] an empty name answered 0x%x — WRONG\n",
		       kr);
		ok = 0;
	} else
		ok &= arm58_is(me, "this task", "an empty name", "");

	if (!ok)
		return 0;
	(void) arm58_get(me, got);
	/* #802: three lines, none near the console's 256 bytes. */
	printf("act_test: [58] this task was named \"%s\" and read back so, a "
	       "child made after it was born with no name and took \"%s\" "
	       "through its port\n", ARM58_NAME, ARM58_CHILD);
	printf("act_test: [58] and 32 characters, a tab and DEL were refused "
	       "and 40 refused by the stub, each leaving the name as it was\n");
	printf("act_test: [58] and 31 characters and a name without its "
	       "terminator were taken whole, and an empty name took it away "
	       "(\"%s\" now) (#963)\n", got);
	return 1;
}

/*
 * ── Arms sixty-one to sixty-four: threads that stop each other (#1192) ──
 *
 * thread_get_state(), thread_set_state(), thread_abort_safely() and
 * thread_terminate() stop their target first: they mark it, and wait until it
 * has left its processor.  A marked thread whose wait ends stays off the run
 * queues until it is let go, so two threads that had marked each other stayed
 * there for good, and so did three in a ring, and whatever came to end them.
 * Now a thread that is marked marks nobody before its own mark is gone.
 *
 * [61]	two threads, and then three in a ring, ask for each other's state until
 *	each has had its answers, or for a time, and all of them come back.
 * [62]	one of two such threads is terminated as they ask, and then their task.
 * [63]	a thread that is aborted while its target is being stopped is told so,
 *	KERN_ABORTED, by thread_get_state() and by thread_set_state().  They
 *	went on with a thread that could be running, and let go of a stop they
 *	did not have.
 * [64]	a thread that ends tasks is aborted, and asked for its state at once,
 *	over and over, and both go on.  task_terminate() tries again when a
 *	thread's stop is interrupted, and an aborted thread's waits all are: a
 *	marked one that waited for its own mark in such a wait would never
 *	leave the processor, which is what the one that marked it waits for.
 *
 * The threads of [61] and [62] are a child's, which has this task's memory and
 * shares a page with it, and they call traps only, as [14]'s do.  On a kernel
 * with the defect they stay as they are, with whatever tried to end them, and
 * this program goes on to its other arms.
 */
#define	RING_MOST	3
#define	RING_NAP_MS	2
#define	RING_BACK_MS	10000	/* the most a thread may take to come back */
#define	RING_GET_STATE_ID 2017	/* thread_get_state()'s msgh_id in mach.defs,
				   as the generated mach_user.c sends it */
#define	RING_FRAME	4096	/* more than ring_asker() and what it calls take
				   of a stack */

struct ring_thread {
	volatile mach_port_t	port;	/* the child's name for it */
	volatile uint64_t	frame;	/* its rsp is a little under this */
	volatile unsigned	asked;	/* answers it has had */
	volatile unsigned	not_ok;	/* those that were not KERN_SUCCESS */
	volatile int		last;	/* the last of these */
	volatile unsigned	astray;	/* states that were not the next one's */
	volatile int		done;
};

static struct ring_page {
	volatile int		of;	/* threads in the ring */
	volatile int		stop;	/* ask no more */
	struct ring_thread	th[RING_MOST];
}	*ring;				/* the page shared with the child */

union ring_msg {
	struct {
		mach_msg_header_t	head;
		NDR_record_t		ndr;
		thread_state_flavor_t	flavor;
		mach_msg_type_number_t	count;
	}	in;
	struct {
		mach_msg_header_t	head;
		NDR_record_t		ndr;
		kern_return_t		ret;
		mach_msg_type_number_t	count;
		struct x86_64_thread_state state;
	}	out;
	char	room[1024];		/* and the trailer */
};
_Static_assert(offsetof(union ring_msg, out.state) ==
	       offsetof(union ring_msg, out.count) +
	       sizeof(mach_msg_type_number_t), "the reply has a hole");

/* The state of `thread' asked for by hand, the reply received on `reply'. */
static int
ring_ask(mach_port_t thread, mach_port_t reply, union ring_msg *m)
{
	mach_msg_return_t	mr;

	m->in.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					      MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m->in.head.msgh_size = sizeof(m->in);
	m->in.head.msgh_remote_port = thread;
	m->in.head.msgh_local_port = reply;
	m->in.head.msgh_id = RING_GET_STATE_ID;
	m->in.ndr = NDR_record;
	m->in.flavor = x86_64_THREAD_STATE;
	m->in.count = x86_64_THREAD_STATE_COUNT;
	mr = mach_msg_overwrite_trap(&m->in.head, MACH_SEND_MSG | MACH_RCV_MSG,
				     sizeof(m->in), sizeof(*m), reply,
				     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL,
				     (mach_msg_header_t *) 0, 0);
	return mr != MACH_MSG_SUCCESS ? mr : m->out.ret;
}

/*
 * A thread of the child, at `place' in the ring: asks for the next one's, once
 * at least.  At one processor it can be stopped again and again by the one that
 * asks for its own, and be told to stop asking before it has begun.  It does not
 * step aside as [14]'s threads do: a stop gives a depressed thread its priority
 * back until it is on its way to ring 3, and these are stopped all the time.
 */
static void
ring_asker(mach_port_t place)
{
	struct ring_thread	*me = &ring->th[place];
	struct ring_thread	*next = &ring->th[(place + 1) % ring->of];
	mach_port_t		reply = mach_reply_port();
	union ring_msg		m;
	int			r;

	me->frame = (uint64_t) (uintptr_t) __builtin_frame_address(0);
	me->port = mach_thread_self();
	while (next->port == MACH_PORT_NULL)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
	do {
		r = ring_ask(next->port, reply, &m);
		if (r != KERN_SUCCESS) {
			me->last = r;
			me->not_ok++;
		} else if (next->frame - m.out.state.rsp >= RING_FRAME)
			me->astray++;
		me->asked++;
	} while (!ring->stop);
	me->done = 1;
	for (;;)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1000);
}

/*
 * A child with `of' threads in a ring, which stand behind this thread as
 * [14]'s do: at one processor it would have the processor back only at the end
 * of their quanta, and [62] took 7 to 11 s there (victus, 25/12).  They stood
 * behind everybody, at 28, and beside others that never sleep they could do
 * nothing for as long as the arms wait (#1223).
 */
static kern_return_t
ring_start(int of, mach_port_t *childp)
{
	mach_port_t	me = mach_task_self();
	vm_address_t	page = (vm_address_t) ring;
	kern_return_t	kr;
	int		i;

	*childp = MACH_PORT_NULL;
	if (ring == NULL) {
		kr = vm_allocate(me, &page, vm_page_size, TRUE);
		if (kr == KERN_SUCCESS)
			kr = vm_inherit(me, page, vm_page_size,
					VM_INHERIT_SHARE);
		if (kr != KERN_SUCCESS)
			return kr;
		ring = (struct ring_page *) page;
	}
	memset((void *) ring, 0, sizeof(*ring));
	ring->of = of;
	kr = task_create(me, NULL, 0, TRUE, childp);
	if (kr == KERN_SUCCESS)
		kr = arm_fourteen_behind_us(*childp);
	for (i = 0; kr == KERN_SUCCESS && i < of; i++)
		kr = arm_fifty_seven_start(*childp, ring_asker,
					   (mach_port_t) i);
	return kr;
}

/* The answers they have had, "12 and 34" or "12, 34 and 56". */
static const char *
ring_counts(void)
{
	static char	text[64];

	if (ring->of == 2)
		(void) snprintf(text, sizeof text, "%u and %u",
				ring->th[0].asked, ring->th[1].asked);
	else
		(void) snprintf(text, sizeof text, "%u, %u and %u",
				ring->th[0].asked, ring->th[1].asked,
				ring->th[2].asked);
	return text;
}

/*
 * Waits until they have had `answers' in all, or with none until all have come
 * back.  In all, and not each: at one processor the one that asks has its
 * target stopped again before it has run, until its quantum ends, and the
 * other's first answers came after up to a second (victus, 25/12).
 */
static int
ring_wait(unsigned answers, long *ms)
{
	struct act_window	w;
	unsigned		had;
	int			i, back, spent;

	act_window_start(&w, RING_NAP_MS);
	for (;;) {
		spent = act_window_spent(&w, RING_BACK_MS);
		had = back = 0;
		for (i = 0; i < ring->of; i++) {
			had += ring->th[i].asked;
			back += ring->th[i].done;
		}
		*ms = act_window_ms(&w);
		if (answers > 0 ? had >= answers : back == ring->of)
			return 1;
		if (spent)
			return 0;
		(void) act_window_nap(&w);
	}
}

#define	ARM61_ANSWERS	500	/* each has had, */
#define	ARM61_MOST_MS	500	/* or this has gone by */

static int
arm_sixty_one_ring(int of)
{
	mach_port_t		me = mach_task_self();
	mach_port_t		child;
	struct act_window	w;
	kern_return_t		kr;
	long			ran, ms = 0;
	int			i, few;

	kr = ring_start(of, &child);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [61] a child with %d threads that ask for "
		       "each other's state could not be started (%d) — WRONG\n",
		       of, kr);
		if (child != MACH_PORT_NULL) {
			(void) task_terminate(child);
			(void) mach_port_deallocate(me, child);
		}
		return 0;
	}
	act_window_start(&w, 1);
	do {
		(void) act_window_nap(&w);
		for (i = few = 0; i < of; i++)
			few += ring->th[i].asked < ARM61_ANSWERS;
		ran = act_window_ms(&w);
	} while (few > 0 && ran < ARM61_MOST_MS);
	ring->stop = 1;
	if (!ring_wait(0, &ms)) {
		printf("act_test: [61] %d threads that asked for each other's "
		       "state had not all come back %ld ms after they were "
		       "told to stop: %s answers — WRONG (#1192)\n",
		       of, ms, ring_counts());
		/* Left as they are: what ends a thread stops it first. */
		(void) mach_port_deallocate(me, child);
		return 0;
	}
	(void) task_terminate(child);
	(void) mach_port_deallocate(me, child);
	for (i = 0; i < of; i++)
		if (ring->th[i].not_ok != 0) {
			printf("act_test: [61] thread %d of %d had %u answers, "
			       "%u of them not KERN_SUCCESS (the last 0x%x) — "
			       "WRONG\n", i, of, ring->th[i].asked,
			       ring->th[i].not_ok, ring->th[i].last);
			return 0;
		} else if (ring->th[i].astray != 0) {
			printf("act_test: [61] %u of the %u states thread %d "
			       "of %d was told had a stack pointer that is not "
			       "in the stack of the thread it asked for — "
			       "WRONG\n", ring->th[i].astray, ring->th[i].asked,
			       i, of);
			return 0;
		}
	printf("act_test: [61] %d threads asked for each other's state for "
	       "%ld ms, %s answers, and all came back within %ld ms "
	       "(#1192)\n", of, ran, ring_counts(), ms);
	return 1;
}

static int
arm_sixty_one_threads_stop_each_other(void)
{
	return arm_sixty_one_ring(2) && arm_sixty_one_ring(3);
}

#define	ARM62_ROUNDS	20
#define	ARM62_ANSWERS	10	/* they have had in all, before the end */

static struct {
	mach_port_t		thread, task;
	volatile kern_return_t	thread_kr, task_kr;
	volatile int		back;	/* the calls that have come back */
}	arm62;

static void *
arm_sixty_two_ender(void *arg)
{
	(void) arg;
	arm62.thread_kr = thread_terminate(arm62.thread);
	arm62.back = 1;
	arm62.task_kr = task_terminate(arm62.task);
	arm62.back = 2;
	return NULL;
}

static int
arm_sixty_two_ended_as_they_stop_each_other(void)
{
	mach_port_t		me = mach_task_self();
	mach_port_t		child;
	thread_act_port_array_t	list;
	mach_msg_type_number_t	n;
	struct act_window	w;
	pthread_t		ender;
	kern_return_t		kr;
	long			ms;
	int			round, i;

	for (round = 0; round < ARM62_ROUNDS; round++) {
		kr = ring_start(2, &child);
		if (kr == KERN_SUCCESS && !ring_wait(ARM62_ANSWERS, &ms)) {
			printf("act_test: [62] round %d: two threads that ask "
			       "for each other's state had %s answers after "
			       "%ld ms — WRONG (#1192)\n", round,
			       ring_counts(), ms);
			(void) mach_port_deallocate(me, child);
			return 0;
		}
		if (kr == KERN_SUCCESS)
			kr = task_threads(child, &list, &n);
		if (kr != KERN_SUCCESS || n != 2) {
			printf("act_test: [62] round %d: a child with two "
			       "threads could not be started and listed (%d) — "
			       "WRONG\n", round, kr);
			return 0;
		}
		arm62.thread = list[round & 1];
		arm62.task = child;
		arm62.back = 0;
		if (pthread_create(&ender, NULL, arm_sixty_two_ender, NULL)
		    != 0) {
			printf("act_test: [62] pthread_create failed — "
			       "WRONG\n");
			return 0;
		}
		act_window_start(&w, 1);
		while (arm62.back < 2 && !act_window_spent(&w, RING_BACK_MS))
			(void) act_window_nap(&w);
		if (arm62.back < 2) {
			printf("act_test: [62] round %d: %s for each other's "
			       "state had not come back after %ld ms — WRONG "
			       "(#1192)\n", round,
			       arm62.back == 0 ? "thread_terminate() of one of "
					       "two threads that ask"
					       : "task_terminate() of a task "
					       "whose two threads ask",
			       act_window_ms(&w));
			return 0;
		}
		(void) pthread_join(ender, NULL);
		for (i = 0; i < 2; i++)
			(void) mach_port_deallocate(me, list[i]);
		(void) vm_deallocate(me, (vm_address_t) list,
				     n * sizeof(list[0]));
		(void) mach_port_deallocate(me, child);
		if (arm62.thread_kr != KERN_SUCCESS ||
		    arm62.task_kr != KERN_SUCCESS) {
			printf("act_test: [62] round %d: ending the thread "
			       "answered %d, and its task %d — WRONG\n", round,
			       arm62.thread_kr, arm62.task_kr);
			return 0;
		}
	}
	printf("act_test: [62] %d times one of two threads that asked for each "
	       "other's state was terminated, and then their task, and both "
	       "calls came back (#1192)\n", ARM62_ROUNDS);
	return 1;
}

#define	ARM63_MOST_MS	10000

static struct {
	volatile mach_port_t	target, asker;
	volatile unsigned long	spins;
	volatile unsigned	gets, sets, get_aborted, set_aborted;
	volatile int		ask, stop;
}	arm63;

/* In ring 3 for good, so that stopping it takes somebody a wait. */
static void *
arm_sixty_three_target(void *arg)
{
	(void) arg;
	arm63.target = mach_thread_self();
	while (!arm63.stop)
		arm63.spins++;
	return NULL;
}

static void *
arm_sixty_three_asker(void *arg)
{
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count;
	kern_return_t			kr;

	(void) arg;
	arm63.asker = mach_thread_self();
	while (arm63.ask) {
		count = x86_64_THREAD_STATE_COUNT;
		kr = thread_get_state(arm63.target, x86_64_THREAD_STATE,
				      (thread_state_t) &state, &count);
		arm63.gets++;
		if (kr == KERN_ABORTED)
			arm63.get_aborted++;
		if (kr != KERN_SUCCESS)
			continue;
		/* Its own state of a moment ago, in the same loop. */
		kr = thread_set_state(arm63.target, x86_64_THREAD_STATE,
				      (thread_state_t) &state, count);
		arm63.sets++;
		if (kr == KERN_ABORTED)
			arm63.set_aborted++;
	}
	return NULL;
}

static int
arm_sixty_three_interrupted_stop_is_told(void)
{
	pthread_t		target, asker;
	struct act_window	w;
	unsigned		aborts = 0;
	long			ms;
	int			told;

	memset((void *) &arm63, 0, sizeof(arm63));
	arm63.ask = 1;
	if (pthread_create(&target, NULL, arm_sixty_three_target, NULL) != 0) {
		printf("act_test: [63] pthread_create failed — WRONG\n");
		return 0;
	}
	/* Its state is set back only once it is in its loop. */
	act_window_start(&w, 1);
	while (arm63.spins == 0 && !act_window_spent(&w, RING_BACK_MS))
		(void) act_window_nap(&w);
	if (arm63.spins == 0 ||
	    pthread_create(&asker, NULL, arm_sixty_three_asker, NULL) != 0) {
		printf("act_test: [63] the threads could not be started — "
		       "WRONG\n");
		arm63.stop = 1;
		return 0;
	}
	act_window_start(&w, 1);
	for (;;) {
		told = arm63.get_aborted > 0 && arm63.set_aborted > 0;
		if (told || act_window_spent(&w, ARM63_MOST_MS))
			break;
		if (arm63.asker != MACH_PORT_NULL &&
		    thread_abort(arm63.asker) == KERN_SUCCESS)
			aborts++;
		(void) act_window_nap(&w);
	}
	ms = act_window_ms(&w);
	arm63.ask = 0;
	(void) pthread_join(asker, NULL);
	arm63.stop = 1;
	(void) pthread_join(target, NULL);
	(void) mach_port_deallocate(mach_task_self(), arm63.asker);
	(void) mach_port_deallocate(mach_task_self(), arm63.target);
	printf("act_test: [63] %u aborts in %ld ms of a thread that asked for "
	       "another's state and set it: KERN_ABORTED from %u of %u "
	       "thread_get_state()s and %u of %u thread_set_state()s%s "
	       "(#1192)\n", aborts, ms, arm63.get_aborted, arm63.gets,
	       arm63.set_aborted, arm63.sets, told ? "" : " — WRONG");
	return told;
}

#define	ARM64_ENDED	50	/* tasks, */
#define	ARM64_ASKED	50	/* and answers, */
#define	ARM64_MOST_MS	1000	/* or this has gone by */
#define	ARM64_THREADS	3

static struct {
	volatile mach_port_t	ender;
	volatile unsigned	ended, asked, not_ok;
	volatile int		last, stop, back;
}	arm64;

static void
arm_sixty_four_spinner(long which)
{
	(void) which;
	arm_fourteen_step_aside();
	for (;;)
		__asm__ volatile("pause");
}

static void *
arm_sixty_four_ender(void *arg)
{
	mach_port_t	me = mach_task_self(), child;
	int		i;

	(void) arg;
	arm64.ender = mach_thread_self();
	while (!arm64.stop) {
		if (task_create(me, NULL, 0, TRUE, &child) != KERN_SUCCESS)
			continue;
		/* One that an abort kept from starting is ended all the same. */
		for (i = 0; i < ARM64_THREADS; i++)
			(void) arm_fourteen_start(child,
						  arm_sixty_four_spinner, i);
		while (task_terminate(child) == MACH_SEND_INTERRUPTED)
			;
		(void) mach_port_deallocate(me, child);
		arm64.ended++;
	}
	__sync_fetch_and_add(&arm64.back, 1);
	return NULL;
}

static void *
arm_sixty_four_asker(void *arg)
{
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count;
	kern_return_t			kr;

	(void) arg;
	while (!arm64.stop) {
		count = x86_64_THREAD_STATE_COUNT;
		(void) thread_abort(arm64.ender);
		kr = thread_get_state(arm64.ender, x86_64_THREAD_STATE,
				      (thread_state_t) &state, &count);
		/* Not told to stop yet, the other thread is there to answer. */
		if (kr != KERN_SUCCESS && !arm64.stop) {
			arm64.last = kr;
			arm64.not_ok++;
		}
		arm64.asked++;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
	}
	__sync_fetch_and_add(&arm64.back, 1);
	return NULL;
}

static int
arm_sixty_four_ender_aborted_and_stopped(void)
{
	pthread_t		ender, asker;
	struct act_window	w;
	long			ms;

	memset((void *) &arm64, 0, sizeof(arm64));
	if (pthread_create(&ender, NULL, arm_sixty_four_ender, NULL) != 0) {
		printf("act_test: [64] pthread_create failed — WRONG\n");
		return 0;
	}
	act_window_start(&w, 1);
	while (arm64.ended == 0 && !act_window_spent(&w, RING_BACK_MS))
		(void) act_window_nap(&w);
	if (arm64.ended == 0 ||
	    pthread_create(&asker, NULL, arm_sixty_four_asker, NULL) != 0) {
		printf("act_test: [64] the threads could not be started — "
		       "WRONG\n");
		arm64.stop = 1;
		return 0;
	}
	act_window_start(&w, RING_NAP_MS);
	while ((arm64.ended < ARM64_ENDED || arm64.asked < ARM64_ASKED) &&
	       !act_window_over(&w, ARM64_MOST_MS))
		(void) act_window_nap(&w);
	arm64.stop = 1;
	act_window_start(&w, RING_NAP_MS);
	while (arm64.back < 2 && !act_window_spent(&w, RING_BACK_MS))
		(void) act_window_nap(&w);
	ms = act_window_ms(&w);
	if (arm64.back < 2) {
		printf("act_test: [64] a thread that ends tasks and the one "
		       "that aborts it and asks for its state had not come "
		       "back %ld ms after they were told to stop: %u tasks "
		       "ended, %u answers — WRONG (#1192)\n", ms, arm64.ended,
		       arm64.asked);
		return 0;
	}
	(void) pthread_join(ender, NULL);
	(void) pthread_join(asker, NULL);
	(void) mach_port_deallocate(mach_task_self(), arm64.ender);
	if (arm64.asked == 0 || arm64.not_ok != 0) {
		printf("act_test: [64] a thread that ends tasks was asked for "
		       "its state %u times, and %u answers were not "
		       "KERN_SUCCESS (the last %d) — WRONG\n", arm64.asked,
		       arm64.not_ok, arm64.last);
		return 0;
	}
	printf("act_test: [64] a thread ended %u tasks of %d threads as it was "
	       "aborted and asked for its state %u times, and both came back "
	       "within %ld ms (#1192)\n", arm64.ended, ARM64_THREADS,
	       arm64.asked, ms);
	return 1;
}

/*
 * ── Whether a processor was free as an arm waited (#1223) ──
 *
 * An arm that waits for a thread of a worse priority than the others' can spend
 * its patience without that thread having run once: at one processor, beside a
 * task that never sleeps, a nap gives the processor to that one.  It has read
 * nothing of the kernel then.  So an arm whose patience is spent takes away
 * what kept its thread behind the others, and sees whether it goes on.  One
 * that does not is WRONG.  One that does had nowhere to run if no processor was
 * idle meanwhile, and the arm is NOT ASKED; if one was, something else kept the
 * thread, and that is WRONG too.
 *
 * The kernel counts for how many ticks a processor is idle (#1022), and says
 * it is when what runs there is a thread whose priority is depressed.  A thread
 * that is ready to run leaves none idle: where they were for ACT_IDLE_MS in
 * all, more than any of these needs, it was waiting for something else.
 */
#define	ACT_IDLE_MS	100

struct act_idle {
	struct a56_load		before;
	struct act_window	w;
	int			read;
	long			ms;	/* idle, -1 if the kernel did not say */
	long			of;	/* of this, all processors together */
};

static void
act_idle_start(struct act_idle *o)
{
	o->read = a56_load_read(&o->before) == 0;
	act_window_start(&o->w, 1);
}

/* Whether a processor was free since then: -1 if the kernel did not say. */
static int
act_idle_was(struct act_idle *o)
{
	struct a56_load	after;
	natural_t	ticks, busy;

	o->of = act_window_ms(&o->w) * (long) processors();
	o->ms = -1;
	if (!o->read || a56_load_read(&after) != 0 ||
	    (ticks = after.ticks - o->before.ticks) == 0)
		return -1;
	busy = after.busy - o->before.busy;
	o->ms = (long) ((long long) o->of * (ticks - busy) / ticks);
	return o->ms >= ACT_IDLE_MS;
}

/* The same, in the words of a verdict. */
static const char *
act_idle_words(const struct act_idle *o)
{
	static char	words[96];

	if (o->ms < 0)
		return "whether a processor was idle was not told";
	snprintf(words, sizeof words, "the processors were idle for %ld ms of "
		 "%ld", o->ms, o->of);
	return words;
}

/*
 * ── Arm sixty-five: a stop leaves a thread's depression as it was (#1192) ──
 *
 * A thread that depresses its priority, with thread_switch(), runs last until
 * the time it gave is over.  Whoever stops it gives it its priority back for a
 * moment, so that it gets soon to where it stops, and the depression was
 * restored there if the thread had slept.  One that was stopped in a call, for
 * its state to be read, and let go while still in it, did not: it went on at its
 * full priority.  Here one is asked for its state in a receive, and is depressed
 * still when it has come back from it.
 *
 * It runs last on the way to its receive too, and back from it, and beside a
 * task that never sleeps it may do neither while the arm waits (#1223).
 */
#define	ARM65_DEPRESS_MS	600000	/* longer than the arm can take */
#define	ARM65_NOT_ASKED		(-1)	/* no processor was free */

static int	arm_thread_waiting(volatile mach_port_t *thread);

static struct {
	mach_port_t		port;
	volatile mach_port_t	self;	/* the thread, before it is depressed */
	volatile mach_port_t	thread;	/* and once it is */
	volatile int		back, stop;
}	arm65;

static void *
arm_sixty_five_receiver(void *arg)
{
	struct {
		mach_msg_header_t	head;
		char			room[128];
	}	m;

	(void) arg;
	arm65.self = mach_thread_self();
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_IDLE,
			     ARM65_DEPRESS_MS);
	arm65.thread = arm65.self;
	(void) mach_msg(&m.head, MACH_RCV_MSG, 0, sizeof m, arm65.port,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	arm65.back = 1;
	while (!arm65.stop)
		__asm__ volatile("pause");
	/*
	 * Not back to the pool depressed, as a56_victim(): whoever has it next,
	 * [66]'s maker to begin with, would run last until the depression's
	 * time was over (#1223).
	 */
	(void) thread_depress_abort(arm65.self);
	return NULL;
}

/* 1 depressed, 0 not, -1 when it cannot be asked. */
static int
arm_sixty_five_depressed(void)
{
	struct policy_timeshare_info	info;
	mach_msg_type_number_t		n = POLICY_TIMESHARE_INFO_COUNT;

	if (thread_info(arm65.thread, THREAD_SCHED_TIMESHARE_INFO,
			(thread_info_t) &info, &n) != KERN_SUCCESS)
		return -1;
	return info.depressed != 0;
}

/* The message that its receive waits for. */
static void
arm_sixty_five_send(void)
{
	mach_msg_header_t	m;

	memset(&m, 0, sizeof m);
	m.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.msgh_size = sizeof m;
	m.msgh_remote_port = arm65.port;
	(void) mach_msg(&m, MACH_SEND_MSG, sizeof m, 0, MACH_PORT_NULL,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

/* Whether it came back from its receive, before the patience was spent. */
static int
arm_sixty_five_back(int depressed)
{
	struct act_window	w;

	act_window_start(&w, RING_NAP_MS);
	while (!arm65.back && !act_window_spent(&w, RING_BACK_MS)) {
		/* Each time, for one that comes to depress itself only now. */
		if (!depressed)
			(void) thread_depress_abort(arm65.self);
		(void) act_window_nap(&w);
	}
	return arm65.back;
}

static void
arm_sixty_five_end(pthread_t t)
{
	arm65.stop = 1;
	(void) pthread_join(t, NULL);
	(void) mach_port_deallocate(mach_task_self(), arm65.self);
	(void) mach_port_destroy(mach_task_self(), arm65.port);
}

/*
 * The patience is spent, and the thread has not done `what'.  It goes on
 * undepressed, and the message it needs is sent, or was.
 */
static int
arm_sixty_five_behind(pthread_t t, struct act_idle *o, const char *what)
{
	long	ms = act_window_ms(&o->w);
	int	idle = act_idle_was(o);

	if (!arm_sixty_five_back(0)) {
		arm65.stop = 1;		/* should it come back after all */
		printf("act_test: [65] the thread had not %s after %ld ms, and "
		       "did not once its depression was ended — WRONG\n", what,
		       ms);
		return 0;
	}
	arm_sixty_five_end(t);
	if (idle != 0) {
		printf("act_test: [65] the thread had not %s after %ld ms; "
		       "%s — WRONG (#1223)\n", what, ms, act_idle_words(o));
		return 0;
	}
	printf("act_test: [65] NOT ASKED — the thread runs last and had not "
	       "%s after %ld ms; %s (#1223)\n", what, ms, act_idle_words(o));
	return ARM65_NOT_ASKED;
}

static int
arm_sixty_five_a_stop_keeps_a_depression(void)
{
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		n = x86_64_THREAD_STATE_COUNT;
	struct act_idle			idle;
	pthread_t			t;
	kern_return_t			kr;
	int				before, after;

	memset((void *) &arm65, 0, sizeof(arm65));
	act_idle_start(&idle);
	if (arm_ten_port(&arm65.port, 1) != KERN_SUCCESS ||
	    pthread_create(&t, NULL, arm_sixty_five_receiver, NULL) != 0) {
		printf("act_test: [65] no port or no thread — WRONG\n");
		return 0;
	}
	if (!arm_thread_waiting(&arm65.thread)) {
		arm_sixty_five_send();
		return arm_sixty_five_behind(t, &idle, "come to its receive");
	}
	before = arm_sixty_five_depressed();
	kr = thread_get_state(arm65.thread, x86_64_THREAD_STATE,
			      (thread_state_t) &state, &n);
	act_idle_start(&idle);
	arm_sixty_five_send();
	if (!arm_sixty_five_back(1))
		return arm_sixty_five_behind(t, &idle,
					     "come back from its receive");
	after = arm_sixty_five_depressed();
	arm_sixty_five_end(t);
	if (kr != KERN_SUCCESS || before != 1 || after != 1) {
		printf("act_test: [65] a thread that had depressed its priority "
		       "was%s depressed in its receive, and was%s once it had "
		       "been asked for its state there (%d) and had come back "
		       "— WRONG (#1192)\n", before == 1 ? "" : " not",
		       after == 1 ? "" : " not", kr);
		return 0;
	}
	printf("act_test: [65] a thread that had depressed its priority was "
	       "asked for its state in a receive, and was depressed still when "
	       "it had come back from it (#1192)\n");
	return 1;
}

/*
 * ── Arm sixty-six: a thread that is aborted makes its threads all the same
 * (#1192) ──
 *
 * pthread_create() reads the state of the thread it has made and sets it, and
 * that thread can be still on its way to where it waits to be resumed.  Aborted
 * as it waits for it, the one that makes it is told KERN_ABORTED since #1192,
 * and the library asks again.  Here a thread is aborted over and over as it
 * makes others, which stay until it has done, so that each is a new one of the
 * kernel's.  musl_test [72] asks the same of musl's.
 *
 * At one processor every new thread is asked about before it has run: what runs
 * as the maker waits is the thread that aborts it, and not the new one, whose
 * priority is the worse.  At more the new one is there in a few microseconds,
 * and an abort falls within them by chance.  The time between two aborts goes
 * from none to a few times those: with none the maker would wait for its own
 * lock, which each abort takes, and come to its question too late.
 *
 * The new threads run after everybody else's too, and the maker waits for each:
 * the naps can be spent with none of them run (#1223).  Then nobody aborts the
 * maker any more, and for half a second nothing else changes.  Until then this
 * arm has kept the only processor busy itself, all but its naps: from now on an
 * idle one says that the maker waits for something else.  After that all have
 * the priority they would have had.
 */
#define	ARM66_THREADS	100
#define	ARM66_PRIORITY	28	/* the new threads' */
#define	ARM66_STEPS	32	/* times between two aborts, each longer */
#define	ARM66_SPIN	250	/* by so many turns of a loop */
#define	ARM66_NAP	1024	/* aborts between two naps, which let all run */
#define	ARM66_NAPS	1000	/* the patience, counted and not timed (#1009) */
#define	ARM66_QUIET_MS	500	/* not aborted, and nothing else changed */
#define	ARM66_NOT_ASKED	(-1)	/* no processor was free */

static struct {
	volatile mach_port_t	maker;
	volatile int		start, made, error, done, go;
	pthread_t		t[ARM66_THREADS];
}	arm66;

static void *
arm_sixty_six_made(void *arg)
{
	while (!arm66.go)
		(void) nap(10);
	return arg;
}

static void *
arm_sixty_six_maker(void *arg)
{
	int	i, r;

	arm66.maker = mach_thread_self();
	while (!arm66.start)
		(void) nap(1);
	for (i = 0; i < ARM66_THREADS; i++) {
		r = pthread_create(&arm66.t[i], NULL, arm_sixty_six_made, NULL);
		if (r != 0) {
			arm66.error = r;
			break;
		}
		arm66.made++;
	}
	arm66.done = 1;
	return arg;
}

static int
arm_sixty_six_aborted_as_it_makes_threads(void)
{
	policy_timeshare_base_data_t	base, was;
	mach_msg_type_number_t		n = POLICY_TIMESHARE_BASE_COUNT;
	pthread_t			maker;
	struct act_window		w;
	struct act_idle			idle;
	unsigned			aborts = 0, round;
	volatile unsigned		spin;
	kern_return_t			kr, krb;
	long				ms, quiet;
	int				i, was_idle, made, spent;

	memset((void *) &arm66, 0, sizeof(arm66));
	kr = task_info(mach_task_self(), TASK_SCHED_TIMESHARE_INFO,
		       (task_info_t) &was, &n);
	if (kr != KERN_SUCCESS ||
	    pthread_create(&maker, NULL, arm_sixty_six_maker, NULL) != 0) {
		printf("act_test: [66] the thread to abort was not made "
		       "(task_info() 0x%x) — WRONG\n", kr);
		return 0;
	}
	act_window_start(&w, 1);
	while (arm66.maker == MACH_PORT_NULL &&
	       !act_window_spent(&w, RING_BACK_MS))
		(void) act_window_nap(&w);
	base.base_priority = ARM66_PRIORITY;	/* of those made from now on */
	kr = task_policy(mach_task_self(), POLICY_TIMESHARE, (integer_t *) &base,
			 POLICY_TIMESHARE_BASE_COUNT, FALSE, FALSE);
	act_idle_start(&idle);
	arm66.start = 1;
	act_window_start(&w, 1);
	for (round = 1; !arm66.done && !act_window_spent(&w, ARM66_NAPS);
	     round++) {
		if (thread_abort(arm66.maker) == KERN_SUCCESS)
			aborts++;
		if (round % ARM66_NAP == 0)
			(void) act_window_nap(&w);
		for (spin = round % ARM66_STEPS * ARM66_SPIN; spin > 0; spin--)
			continue;
		/* To the maker, for one that has the only processor. */
		(void) thread_switch(round % 8 == 0 ? arm66.maker :
				     MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
	}
	spent = !arm66.done;
	act_window_start(&w, 10);
	while (!arm66.done && !act_window_spent(&w, ARM66_QUIET_MS))
		(void) act_window_nap(&w);
	quiet = act_window_ms(&w);
	ms = act_window_ms(&idle.w);
	made = arm66.made;
	was_idle = act_idle_was(&idle);
	/*
	 * Those it has made as well: each is waited for below, and goes back to
	 * the pool with the priority it has.
	 */
	krb = task_policy(mach_task_self(), POLICY_TIMESHARE, (integer_t *) &was,
			  POLICY_TIMESHARE_BASE_COUNT, FALSE, TRUE);
	act_window_start(&w, 10);
	while (!arm66.done && !act_window_spent(&w, RING_BACK_MS))
		(void) act_window_nap(&w);
	arm66.go = 1;
	if (!arm66.done) {
		printf("act_test: [66] a thread aborted %u times had made %d of "
		       "%d threads after %ld ms, and %d when it had been left "
		       "alone for %ld — WRONG (#1192)\n", aborts, made,
		       ARM66_THREADS, ms, arm66.made, quiet +
		       act_window_ms(&w));
		return 0;
	}
	(void) pthread_join(maker, NULL);
	for (i = 0; i < arm66.made; i++)
		(void) pthread_join(arm66.t[i], NULL);
	(void) mach_port_deallocate(mach_task_self(), arm66.maker);
	if (arm66.made != ARM66_THREADS) {
		printf("act_test: [66] a thread aborted %u times made %d "
		       "threads, and pthread_create() said %d of the next — "
		       "WRONG (#1192)\n", aborts, arm66.made, arm66.error);
		return 0;
	}
	if (kr != KERN_SUCCESS || krb != KERN_SUCCESS) {
		printf("act_test: [66] task_policy() answered 0x%x and 0x%x — "
		       "WRONG\n", kr, krb);
		return 0;
	}
	if (!spent) {
		printf("act_test: [66] a thread aborted %u times in %ld ms as "
		       "it made %d threads made them all (#1192)\n", aborts, ms,
		       arm66.made);
		return 1;
	}
	printf("act_test: [66] %sa thread aborted %u times had made %d of %d "
	       "threads after %ld ms, the last %ld of them left alone; %s%s%s "
	       "(#1223)\n", was_idle == 0 ? "NOT ASKED — " : "", aborts, made,
	       ARM66_THREADS, ms, quiet, act_idle_words(&idle),
	       made == ARM66_THREADS ? "" :
	       "; it made the rest at this program's priority",
	       was_idle == 0 ? "" : " — WRONG");
	return was_idle == 0 ? ARM66_NOT_ASKED : 0;
}

/*
 * Arm twenty: thread_activation_create() makes nothing (#783).
 *
 * It made an empty activation -- no thread behind it -- in a port's thread
 * pool, the waiting room of OSF's migrating RPC, whose traps 35 and 36 are
 * not_implemented: nothing could ever come to one, and any task could make
 * one.  thread_policy() read through the missing thread to address 0, and a
 * zero user_stack was asked of by an assert.  The kernel refuses now, with
 * KERN_NOT_SUPPORTED, before it looks at what it is given, and both calls
 * here must be told that: the first offers what OSF wanted, a receive right
 * and a stack, the second a zero stack.  A thread is one object since #1073,
 * and there is no making a part of it: a call that makes something all the
 * same has made a thread, and what thread_policy() answers of it says so.
 * Returns 1 when refused, 0 when not, -1 when it could not be asked.
 */
static int
arm_twenty_no_empty_activation(void)
{
	static char		stack[4096];	/* offered, never run on */
	mach_port_t		port, act = MACH_PORT_NULL;
	policy_timeshare_base_data_t ts;
	kern_return_t		kr, kr0, krp;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [20] NOT ASKED — no receive right to offer: "
		       "0x%x\n", kr);
		return -1;
	}

	kr = thread_activation_create(mach_task_self(), port,
				      (vm_offset_t) (stack + sizeof stack),
				      sizeof stack, &act);
	if (kr == KERN_SUCCESS) {
		ts.base_priority = 12;
		krp = thread_policy(act, POLICY_TIMESHARE, (integer_t *) &ts,
				    POLICY_TIMESHARE_BASE_COUNT, FALSE);
		printf("act_test: [20] thread_activation_create() made an "
		       "activation, and thread_policy() on it answered 0x%x — "
		       "WRONG, it makes none (#783)\n", krp);
		(void) mach_port_deallocate(mach_task_self(), act);
	}
	kr0 = thread_activation_create(mach_task_self(), port, 0, 0, &act);
	(void) mach_port_mod_refs(mach_task_self(), port,
				  MACH_PORT_RIGHT_RECEIVE, -1);

	if (kr != KERN_NOT_SUPPORTED || kr0 != KERN_NOT_SUPPORTED) {
		printf("act_test: [20] thread_activation_create() answered 0x%x "
		       "with a stack and 0x%x without one, where it refuses with "
		       "KERN_NOT_SUPPORTED, 0x%x — WRONG (#783)\n",
		       kr, kr0, KERN_NOT_SUPPORTED);
		return 0;
	}
	printf("act_test: [20] thread_activation_create() refused with a stack "
	       "and without one, KERN_NOT_SUPPORTED both times: no activation "
	       "with no thread behind it can be made (#783)\n");
	return 1;
}

/*
 * Arm twenty-one: set_limit lowers a limit and never raises it (#786).
 *
 * thread_policy() with set_limit made the base it was given the thread's
 * limit, comparing it with nothing, so a task put a thread of its own at
 * priority 0, above every kernel thread; task_policy() did the same for a
 * task.  A thread made here and never started asks for priority 0 with
 * set_limit, and must be refused with KERN_POLICY_LIMIT, its policy, limit
 * and base read back as they were; a task made here asks the same and must be
 * refused too -- a child, so that a kernel without the fix changes nobody
 * act_test needs.  And a lower priority with set_limit stays granted: an
 * arm that passed by refusing everything would prove nothing.
 * Timesharing, the one policy every task may ask for: FIFO, which this arm
 * asked first, is refused before any limit is looked at since FIFO and RR
 * became the processor set's control port's to give (#786, arm 25).
 * Returns 1 when all three answers are right, 0 when not, -1 when it could
 * not be asked.
 */
static int
arm_twenty_one_set_limit_never_raises(void)
{
	thread_act_t			t;
	mach_port_t			child;
	kern_return_t			kr, krf, krt, krl;
	policy_timeshare_base_data_t	zero, ts;
	struct policy_timeshare_info	before, after;
	struct thread_basic_info	basic;
	mach_msg_type_number_t		n;

	if (thread_create(mach_task_self(), &t) != KERN_SUCCESS) {
		printf("act_test: [21] NOT ASKED — no thread to ask with\n");
		return -1;
	}
	n = POLICY_TIMESHARE_INFO_COUNT;
	if (thread_info(t, THREAD_SCHED_TIMESHARE_INFO, (thread_info_t) &before,
			&n) != KERN_SUCCESS) {
		printf("act_test: [21] NOT ASKED — the new thread is not "
		       "timesharing\n");
		(void) thread_terminate(t);
		(void) mach_port_deallocate(mach_task_self(), t);
		return -1;
	}

	zero.base_priority = 0;
	krf = thread_policy(t, POLICY_TIMESHARE, (integer_t *) &zero,
			    POLICY_TIMESHARE_BASE_COUNT, TRUE);
	n = THREAD_BASIC_INFO_COUNT;
	basic.policy = -1;
	(void) thread_info(t, THREAD_BASIC_INFO, (thread_info_t) &basic, &n);
	n = POLICY_TIMESHARE_INFO_COUNT;
	after.max_priority = after.base_priority = -1;
	kr = thread_info(t, THREAD_SCHED_TIMESHARE_INFO, (thread_info_t) &after,
			 &n);

	ts.base_priority = before.max_priority + 4;
	krl = thread_policy(t, POLICY_TIMESHARE, (integer_t *) &ts,
			    POLICY_TIMESHARE_BASE_COUNT, TRUE);
	(void) thread_terminate(t);
	(void) mach_port_deallocate(mach_task_self(), t);

	krt = KERN_FAILURE;
	if (task_create(mach_task_self(), (ledger_port_array_t) 0, 0, FALSE,
			&child) == KERN_SUCCESS) {
		krt = task_policy(child, POLICY_TIMESHARE, (integer_t *) &zero,
				  POLICY_TIMESHARE_BASE_COUNT, TRUE, FALSE);
		(void) task_terminate(child);
		(void) mach_port_deallocate(mach_task_self(), child);
	}

	if (krf != KERN_POLICY_LIMIT || krt != KERN_POLICY_LIMIT ||
	    krl != KERN_SUCCESS || kr != KERN_SUCCESS ||
	    basic.policy != POLICY_TIMESHARE ||
	    after.max_priority != before.max_priority ||
	    after.base_priority != before.base_priority) {
		printf("act_test: [21] asked for priority 0 with "
		       "set_limit: the thread answered 0x%x (policy %d, limit %d, "
		       "base %d, where they were %d and %d), a task 0x%x, and a "
		       "lower priority 0x%x — WRONG, a limit is lowered and never "
		       "raised (#786)\n", krf, (int) basic.policy,
		       after.max_priority, after.base_priority,
		       before.max_priority, before.base_priority, krt, krl);
		return 0;
	}
	printf("act_test: [21] a thread and a task asked for priority 0 "
	       "with set_limit: both refused with KERN_POLICY_LIMIT, the "
	       "thread's limit and base still %d and %d; a lower one, %d, "
	       "still granted (#786)\n", before.max_priority,
	       before.base_priority, ts.base_priority);
	return 1;
}

/*
 * Arm twenty-three (#786): the floating-point state thread_set_state() writes
 * is either refused or is what the thread finds.  Three answers:
 *  - a new thread's state reads back as the initial one: x87 control 037FH,
 *    every x87 register empty -- the ABRIDGED tag byte, 0 -- and MXCSR 1F80H;
 *  - an image whose MXCSR sets the lowest bit this processor's mask does not
 *    allow is refused, and the state read again is the one before;
 *  - XMM0 and MXCSR written into a thread that has never used SSE are the
 *    ones it finds when it starts.  With the header still saying SSE was
 *    initial, the restore gave it zeros.
 * The mask comes from an FXSAVE of this program's own: a thread that has
 * never been switched out has none in its image yet.
 * ⚠️ The refused image is never run.  On a kernel that accepted it, the next
 * one overwrites it before the thread starts, so the arm says WRONG and the
 * machine runs on.
 * Returns 1 when all three answers are right, 0 when not, -1 when it could
 * not be asked.
 */
#define	ARM23_WAIT_MS	2000
#define	ARM23_XMM0_LO	0x0123456789abcdefULL
#define	ARM23_XMM0_HI	0xfedcba9876543210ULL
#define	ARM23_MXCSR	0x3f80U		/* every exception masked, round down */

static volatile uint64_t	arm23_xmm0[2];
static volatile uint32_t	arm23_mxcsr;
static volatile int		arm23_looked;

/* What the started thread finds, read before anything else can touch it. */
static void
arm_twenty_three_look(void)
{
	uint64_t	x[2];
	uint32_t	m;

	__asm__ volatile("movdqu %%xmm0, %0\n\tstmxcsr %1"
			 : "=m" (x), "=m" (m));
	arm23_xmm0[0] = x[0];
	arm23_xmm0[1] = x[1];
	arm23_mxcsr = m;
	arm23_looked = 1;
	for (;;)
		;
}

static int
arm_twenty_three_float_state_is_what_the_thread_finds(void)
{
	static uint8_t			fx[512] __attribute__((aligned(16)));
	struct x86_64_float_state	first, again, bad, good;
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		n;
	thread_act_t			t;
	vm_address_t			stack = 0;
	kern_return_t			kr_bad, kr_good, kr_regs, kr_go;
	uint32_t			mask, bit;
	unsigned			i;
	int				init_ok, unchanged = 1;
	struct act_window		w;

	__asm__ volatile("fxsave %0" : "=m" (fx));
	mask = *(uint32_t *) (fx + 28);
	if (mask == 0)
		mask = 0x0000ffbfU;	/* SDM Vol. 1 §11.6.6: what zero means */
	bit = ~mask & (0U - ~mask);

	if (vm_allocate(mach_task_self(), &stack, vm_page_size, TRUE) !=
	    KERN_SUCCESS) {
		printf("act_test: [23] NOT ASKED — no page for a stack\n");
		return -1;
	}
	if (thread_create(mach_task_self(), &t) != KERN_SUCCESS) {
		printf("act_test: [23] NOT ASKED — no thread to ask with\n");
		(void) vm_deallocate(mach_task_self(), stack, vm_page_size);
		return -1;
	}
	n = x86_64_FLOAT_STATE_COUNT;
	if (thread_get_state(t, x86_64_FLOAT_STATE, (thread_state_t) &first,
			     &n) != KERN_SUCCESS) {
		printf("act_test: [23] NOT ASKED — no floating-point state to "
		       "read\n");
		(void) thread_terminate(t);
		(void) mach_port_deallocate(mach_task_self(), t);
		(void) vm_deallocate(mach_task_self(), stack, vm_page_size);
		return -1;
	}
	init_ok = *(uint16_t *) (first.fx_image + 0) == 0x037f &&
		  first.fx_image[4] == 0 &&
		  *(uint32_t *) (first.fx_image + 24) == 0x1f80;

	bad = first;
	*(uint32_t *) (bad.fx_image + 24) |= bit;
	kr_bad = thread_set_state(t, x86_64_FLOAT_STATE, (thread_state_t) &bad,
				  x86_64_FLOAT_STATE_COUNT);
	n = x86_64_FLOAT_STATE_COUNT;
	if (thread_get_state(t, x86_64_FLOAT_STATE, (thread_state_t) &again,
			     &n) != KERN_SUCCESS)
		unchanged = 0;
	for (i = 0; unchanged && i < sizeof(first.fx_image); i++)
		if (again.fx_image[i] != first.fx_image[i])
			unchanged = 0;

	good = first;
	*(uint64_t *) (good.fx_image + 160) = ARM23_XMM0_LO;
	*(uint64_t *) (good.fx_image + 168) = ARM23_XMM0_HI;
	*(uint32_t *) (good.fx_image + 24) = ARM23_MXCSR;
	kr_good = thread_set_state(t, x86_64_FLOAT_STATE,
				   (thread_state_t) &good,
				   x86_64_FLOAT_STATE_COUNT);

	for (i = 0; i < sizeof state; i++)
		((volatile char *) &state)[i] = 0;
	state.rip = (uint64_t) (uintptr_t) arm_twenty_three_look;
	state.rsp = stack + vm_page_size - 8;	/* as a call leaves it */
	state.rflags = 0x202;
	kr_regs = thread_set_state(t, x86_64_THREAD_STATE,
				   (thread_state_t) &state,
				   x86_64_THREAD_STATE_COUNT);
	kr_go = KERN_FAILURE;
	if (kr_good == KERN_SUCCESS && kr_regs == KERN_SUCCESS)
		kr_go = thread_resume(t);
	act_window_start(&w, 10);	/* #1009: a patience, counted */
	while (kr_go == KERN_SUCCESS && !arm23_looked &&
	       !act_window_spent(&w, ARM23_WAIT_MS)) {
		if (act_window_nap(&w) != MACH_RCV_TIMED_OUT)
			break;
	}
	(void) thread_terminate(t);
	(void) mach_port_deallocate(mach_task_self(), t);
	(void) vm_deallocate(mach_task_self(), stack, vm_page_size);

	if (!init_ok || kr_bad == KERN_SUCCESS || !unchanged ||
	    kr_good != KERN_SUCCESS || kr_regs != KERN_SUCCESS ||
	    kr_go != KERN_SUCCESS || !arm23_looked ||
	    arm23_xmm0[0] != ARM23_XMM0_LO || arm23_xmm0[1] != ARM23_XMM0_HI ||
	    arm23_mxcsr != ARM23_MXCSR) {
		/* #802: two lines, neither past the console's 256 bytes. */
		printf("act_test: [23] a new thread's state: x87 control 0x%x, "
		       "tag byte 0x%x, MXCSR 0x%x; an MXCSR with 0x%x set, "
		       "outside the mask 0x%x, answered 0x%x and left the state "
		       "%s — WRONG\n",
		       *(uint16_t *) (first.fx_image + 0), first.fx_image[4],
		       *(uint32_t *) (first.fx_image + 24), bit, mask, kr_bad,
		       /* not judged here (#839) */
		       unchanged ? "as it was" : "CHANGED");
		printf("act_test: [23] XMM0 0x%016llx%016llx and MXCSR 0x%x "
		       "written answered 0x%x, 0x%x, 0x%x, and the thread %s "
		       "XMM0 0x%016llx%016llx and MXCSR 0x%x — WRONG, written "
		       "is refused or found (#786)\n",
		       (unsigned long long) ARM23_XMM0_HI,
		       (unsigned long long) ARM23_XMM0_LO, ARM23_MXCSR,
		       kr_good, kr_regs, kr_go,
		       /* not judged here (#839) */
		       arm23_looked ? "found" : "NEVER LOOKED, so not",
		       (unsigned long long) arm23_xmm0[1],
		       (unsigned long long) arm23_xmm0[0], arm23_mxcsr);
		return 0;
	}
	/* #802: two lines, neither past the console's 256 bytes. */
	printf("act_test: [23] a new thread's state read back as the initial "
	       "one, x87 control 0x%x, tag byte 0x%x, MXCSR 0x%x; an MXCSR "
	       "with 0x%x set, outside the mask 0x%x, refused with 0x%x and "
	       "nothing changed\n",
	       *(uint16_t *) (first.fx_image + 0), first.fx_image[4],
	       *(uint32_t *) (first.fx_image + 24), bit, mask, kr_bad);
	printf("act_test: [23] XMM0 0x%016llx%016llx and MXCSR 0x%x written, "
	       "and the thread found both (#786)\n",
	       (unsigned long long) arm23_xmm0[1],
	       (unsigned long long) arm23_xmm0[0], arm23_mxcsr);
	return 1;
}

/*
 * Arm twenty-four (#786): a component the XSAVE header calls initial reads
 * as initial.  The thread puts ones in XMM0 and is stopped, so its area holds
 * them with SSE marked in use; then it runs VZEROALL and is stopped again.  A
 * processor that counts SSE initial after VZEROALL makes that second save
 * skip the XMM registers and clear the bit, and the ones stay in the area:
 * the read must give zero, which is what the restore would load.
 * Asked only where the processor says so, through XGETBV(1): TCG never
 * does, and there the second save writes the zeros itself.
 * Returns 1 when right, 0 when not, -1 when it could not be asked.
 */
#define	ARM24_WAIT_MS	2000

static volatile int		arm24_step;	/* 1 ones, 2 go, 3 zeroed */
static volatile uint64_t	arm24_xinuse;

static void
arm_twenty_four_zero_the_vectors(void)
{
	uint32_t	a, d;

	__asm__ volatile("pcmpeqd %%xmm0, %%xmm0" ::: "xmm0");
	arm24_step = 1;
	while (arm24_step != 2)
		;
	__asm__ volatile("vzeroall" ::: "xmm0", "xmm1", "xmm2", "xmm3",
			 "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9",
			 "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
	__asm__ volatile("xgetbv" : "=a" (a), "=d" (d) : "c" (1));
	arm24_xinuse = ((uint64_t) d << 32) | a;
	arm24_step = 3;
	for (;;)
		;
}

/* Wait for the thread to reach a step; 1 when it did. */
static int
arm_twenty_four_wait(int step)
{
	struct act_window	w;

	act_window_start(&w, 10);	/* #1009: a patience, counted */
	while (arm24_step != step && !act_window_spent(&w, ARM24_WAIT_MS)) {
		if (act_window_nap(&w) != MACH_RCV_TIMED_OUT)
			break;
	}
	return arm24_step == step;
}

/* Whether this processor has VZEROALL and XGETBV(1) for a ring-3 program. */
static int
arm_twenty_four_can_ask(void)
{
	uint32_t	a, b, c, d, lo, hi;

	__asm__ volatile("cpuid" : "=a" (a), "=b" (b), "=c" (c), "=d" (d)
			 : "a" (1), "c" (0));
	if (!(c & (1U << 27)) || !(c & (1U << 28)))	/* OSXSAVE, AVX */
		return 0;
	__asm__ volatile("xgetbv" : "=a" (lo), "=d" (hi) : "c" (0));
	if ((lo & 0x6) != 0x6)				/* XMM and YMM on */
		return 0;
	__asm__ volatile("cpuid" : "=a" (a), "=b" (b), "=c" (c), "=d" (d)
			 : "a" (0xd), "c" (1));
	return (a & (1U << 2)) != 0;			/* XGETBV with ECX=1 */
}

static int
arm_twenty_four_initial_reads_initial(void)
{
	struct x86_64_float_state	ones, zeroed;
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		n;
	thread_act_t			t;
	vm_address_t			stack = 0;
	kern_return_t			kr1 = KERN_FAILURE, kr2 = KERN_FAILURE;
	unsigned			i, ones_seen = 0, nonzero = 0;
	int				passed = 0;

	if (!arm_twenty_four_can_ask()) {
		printf("act_test: [24] NOT ASKED — no VZEROALL or no XGETBV(1) "
		       "here, so nothing asks the processor to count SSE "
		       "initial (#786)\n");
		return -1;
	}
	if (vm_allocate(mach_task_self(), &stack, vm_page_size, TRUE) !=
	    KERN_SUCCESS || thread_create(mach_task_self(), &t) !=
	    KERN_SUCCESS) {
		printf("act_test: [24] NOT ASKED — no stack or no thread\n");
		if (stack != 0)
			(void) vm_deallocate(mach_task_self(), stack,
					     vm_page_size);
		return -1;
	}

	for (i = 0; i < sizeof state; i++)
		((volatile char *) &state)[i] = 0;
	state.rip = (uint64_t) (uintptr_t) arm_twenty_four_zero_the_vectors;
	state.rsp = stack + vm_page_size - 8;	/* as a call leaves it */
	state.rflags = 0x202;
	arm24_step = 0;
	if (thread_set_state(t, x86_64_THREAD_STATE, (thread_state_t) &state,
			     x86_64_THREAD_STATE_COUNT) == KERN_SUCCESS &&
	    thread_resume(t) == KERN_SUCCESS && arm_twenty_four_wait(1)) {
		n = x86_64_FLOAT_STATE_COUNT;
		kr1 = thread_get_state(t, x86_64_FLOAT_STATE,
				       (thread_state_t) &ones, &n);
		for (i = 160; kr1 == KERN_SUCCESS && i < 176; i++)
			ones_seen += ones.fx_image[i] == 0xff;
		arm24_step = 2;
		if (arm_twenty_four_wait(3) && (arm24_xinuse & 2) == 0) {
			n = x86_64_FLOAT_STATE_COUNT;
			kr2 = thread_get_state(t, x86_64_FLOAT_STATE,
					       (thread_state_t) &zeroed, &n);
			for (i = 160; kr2 == KERN_SUCCESS && i < 416; i++)
				nonzero += zeroed.fx_image[i] != 0;
		}
	}
	(void) thread_terminate(t);
	(void) mach_port_deallocate(mach_task_self(), t);
	(void) vm_deallocate(mach_task_self(), stack, vm_page_size);

	if (arm24_step == 3 && (arm24_xinuse & 2) != 0) {
		printf("act_test: [24] NOT ASKED — after VZEROALL this processor "
		       "still counts SSE in use (XINUSE 0x%llx), so its saves "
		       "write the XMM registers either way (#786)\n",
		       (unsigned long long) arm24_xinuse);
		return -1;
	}
	if (kr1 != KERN_SUCCESS || ones_seen != 16 || kr2 != KERN_SUCCESS ||
	    nonzero != 0) {
		printf("act_test: [24] the thread got to step %d; the first read "
		       "answered 0x%x with %u of XMM0's 16 bytes all ones, and "
		       "after VZEROALL, with SSE initial (XINUSE 0x%llx), the "
		       "second answered 0x%x with %u nonzero bytes in XMM0-XMM15 "
		       "— WRONG, a component the header calls initial reads as "
		       "initial (#786)\n", arm24_step, kr1, ones_seen,
		       (unsigned long long) arm24_xinuse, kr2, nonzero);
		return 0;
	}
	passed = 1;
	printf("act_test: [24] XMM0 read back all ones, then after VZEROALL, "
	       "with the processor counting SSE initial (XINUSE 0x%llx), every "
	       "XMM register read back zero, what the restore would load "
	       "(#786)\n", (unsigned long long) arm24_xinuse);
	return passed;
}

/*
 * Arm twenty-five (#786): FIFO and RR are the processor set's control port's
 * to give.  Without it they are refused -- thread_policy() for a thread,
 * task_policy() for a task -- and with it thread_set_policy() still gives
 * them, or an arm that passed by refusing everything would prove nothing.
 * And a thread that asked for FIFO and was refused, started spinning, does not
 * hold the processor: this one naps and wakes beside it, which at one
 * processor is the whole point.
 * Returns 1 when all of it holds, 0 when not, -1 when it could not be asked.
 */
#define	ARM25_NAPS	5

static void
arm_twenty_five_spin(void)
{
	for (;;)
		;
}

static int
arm_twenty_five_fifo_rr_need_the_set(void)
{
	mach_port_t			me = mach_task_self();
	mach_port_t			host = mach_host_self();
	mach_port_t			host_priv = MACH_PORT_NULL;
	mach_port_t			device = MACH_PORT_NULL, lw = MACH_PORT_NULL;
	mach_port_t			lp = MACH_PORT_NULL, sec = MACH_PORT_NULL;
	mach_port_t			name = MACH_PORT_NULL, pset = MACH_PORT_NULL;
	mach_port_t			child = MACH_PORT_NULL;
	thread_act_t			quiet = MACH_PORT_NULL;
	thread_act_t			spinner = MACH_PORT_NULL;
	vm_address_t			stack = 0;
	policy_fifo_base_data_t		fifo;
	policy_fifo_limit_data_t	fifo_limit;
	policy_rr_base_data_t		rr;
	struct policy_timeshare_info	ts;
	struct thread_basic_info	basic;
	struct x86_64_thread_state	state;
	host_basic_info_data_t		hi;
	mach_msg_type_number_t		n;
	kern_return_t			kr_tf = KERN_FAILURE, kr_tr = KERN_FAILURE;
	kern_return_t			kr_task = KERN_FAILURE, kr_set = KERN_FAILURE;
	kern_return_t			kr_spin = KERN_FAILURE;
	int				naps = 0, cpus = 0, passed = -1;
	unsigned			i;

	n = POLICY_TIMESHARE_INFO_COUNT;
	if (bootstrap_ports(bootstrap_port, &host_priv, &device, &lw, &lp,
			    &sec) != KERN_SUCCESS ||
	    processor_set_default(host, &name) != KERN_SUCCESS ||
	    host_processor_set_priv(host_priv, name, &pset) != KERN_SUCCESS ||
	    thread_create(me, &quiet) != KERN_SUCCESS ||
	    thread_create(me, &spinner) != KERN_SUCCESS ||
	    vm_allocate(me, &stack, vm_page_size, TRUE) != KERN_SUCCESS ||
	    thread_info(quiet, THREAD_SCHED_TIMESHARE_INFO,
			(thread_info_t) &ts, &n) != KERN_SUCCESS)
		printf("act_test: [25] NOT ASKED — no privileged host port, "
		       "processor set, threads or stack to ask with\n");
	else {
		/* At the threads' own base: only the policy is in question. */
		fifo.base_priority = ts.base_priority;
		fifo_limit.max_priority = ts.base_priority;
		rr.quantum = 0;
		rr.base_priority = ts.base_priority;

		kr_tf = thread_policy(quiet, POLICY_FIFO, (integer_t *) &fifo,
				      POLICY_FIFO_BASE_COUNT, FALSE);
		kr_tr = thread_policy(quiet, POLICY_RR, (integer_t *) &rr,
				      POLICY_RR_BASE_COUNT, FALSE);
		if (task_create(me, (ledger_port_array_t) 0, 0, FALSE,
				&child) == KERN_SUCCESS) {
			kr_task = task_policy(child, POLICY_FIFO,
					      (integer_t *) &fifo,
					      POLICY_FIFO_BASE_COUNT, FALSE,
					      FALSE);
			(void) task_terminate(child);
		}

		kr_set = thread_set_policy(quiet, pset, POLICY_FIFO,
					   (integer_t *) &fifo,
					   POLICY_FIFO_BASE_COUNT,
					   (integer_t *) &fifo_limit,
					   POLICY_FIFO_LIMIT_COUNT);
		n = THREAD_BASIC_INFO_COUNT;
		basic.policy = -1;
		(void) thread_info(quiet, THREAD_BASIC_INFO,
				   (thread_info_t) &basic, &n);

		/* The spinner: refused, then started. */
		kr_spin = thread_policy(spinner, POLICY_FIFO,
					(integer_t *) &fifo,
					POLICY_FIFO_BASE_COUNT, FALSE);
		for (i = 0; i < sizeof state; i++)
			((volatile char *) &state)[i] = 0;
		state.rip = (uint64_t) (uintptr_t) arm_twenty_five_spin;
		state.rsp = stack + vm_page_size - 8;	/* as a call leaves it */
		state.rflags = 0x202;
		if (thread_set_state(spinner, x86_64_THREAD_STATE,
				     (thread_state_t) &state,
				     x86_64_THREAD_STATE_COUNT) == KERN_SUCCESS &&
		    thread_resume(spinner) == KERN_SUCCESS)
			for (i = 0; i < ARM25_NAPS; i++)
				if (nap(10) == MACH_RCV_TIMED_OUT)
					naps++;

		n = HOST_BASIC_INFO_COUNT;
		if (host_info(host, HOST_BASIC_INFO, (host_info_t) &hi,
			      &n) == KERN_SUCCESS)
			cpus = hi.avail_cpus;

		if (kr_tf != KERN_INVALID_POLICY ||
		    kr_tr != KERN_INVALID_POLICY ||
		    kr_task != KERN_INVALID_POLICY || kr_set != KERN_SUCCESS ||
		    basic.policy != POLICY_FIFO ||
		    kr_spin != KERN_INVALID_POLICY || naps != ARM25_NAPS) {
			printf("act_test: [25] without the set's port FIFO "
			       "answered 0x%x, RR 0x%x, a task's FIFO 0x%x; with "
			       "it 0x%x, policy %d; the spinner's FIFO 0x%x, and "
			       "%d of %d naps beside it at %d processors — WRONG, "
			       "FIFO and RR are the set's control port's to give "
			       "(#786)\n", kr_tf, kr_tr, kr_task, kr_set,
			       (int) basic.policy, kr_spin, naps, ARM25_NAPS,
			       cpus);
			passed = 0;
		} else {
			printf("act_test: [25] without the set's port a thread's "
			       "FIFO and RR and a task's FIFO were refused with "
			       "0x%x; with it FIFO was given, policy %d; a thread "
			       "refused FIFO spun, and this one woke from %d of %d "
			       "naps beside it at %d processors (#786)\n", kr_tf,
			       (int) basic.policy, naps, ARM25_NAPS, cpus);
			passed = 1;
		}
	}

	if (spinner != MACH_PORT_NULL) {
		(void) thread_terminate(spinner);
		(void) mach_port_deallocate(me, spinner);
	}
	if (quiet != MACH_PORT_NULL) {
		(void) thread_terminate(quiet);
		(void) mach_port_deallocate(me, quiet);
	}
	if (stack != 0)
		(void) vm_deallocate(me, stack, vm_page_size);
	if (child != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, child);
	if (pset != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, pset);
	if (name != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, name);
	if (host_priv != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, host_priv);
	if (device != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, device);
	if (lw != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, lw);
	if (lp != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, lp);
	if (sec != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, sec);
	(void) mach_port_deallocate(me, host);
	return passed;
}

/*
 * Arm twenty-two (#786): a processor's control port is the privileged host
 * port's to give.  host_processors() gave them for the name port every task
 * has, and with one processor_exit() was queued, and the action thread ended
 * in switch_to_shutdown_context(), which x86-64 panics in (#453).  Five
 * answers, each needed:
 *  - host_processors() by the name port is refused;
 *  - host_processors() by the privileged port still answers -- the same
 *    call, so the port is the only thing the refusal can be about;
 *  - host_processor_info() by the name port answers the information alone,
 *    one record per processor, as many as the privileged call lists;
 *  - processor_get_assignment() of each says the default set;
 *  - processor_exit() of the last one listed is refused with
 *    KERN_NOT_SUPPORTED, and this program runs on to say so.
 * ⚠️ At one processor the one asked is the only one, the last of its set,
 * and a kernel that queued it would first stop every thread in the set: a
 * machine that stops, not one that panics.  The ablations run at four, where
 * the last one listed is not the one that booted.
 * Returns 1 when all five answers are right, 0 when not, -1 when it could not
 * be asked.
 */
static int
arm_twenty_two_processor_ports_are_privileged(void)
{
	mach_port_t		me = mach_task_self();
	mach_port_t		host = mach_host_self();
	mach_port_t		host_priv = MACH_PORT_NULL, device = MACH_PORT_NULL;
	mach_port_t		lw = MACH_PORT_NULL, lp = MACH_PORT_NULL;
	mach_port_t		sec = MACH_PORT_NULL, dflt = MACH_PORT_NULL;
	processor_port_array_t	by_name = NULL, list = NULL;
	mach_msg_type_number_t	n_by_name = 0, n = 0, ints;
	integer_t		info[PROCESSOR_INFO_ARRAY_MAX];
	natural_t		answered = 0;
	kern_return_t		kr_name, kr_priv, kr_info, kr_exit = KERN_FAILURE;
	unsigned		i, in_default = 0;
	int			passed = -1;

	if (bootstrap_ports(bootstrap_port, &host_priv, &device, &lw, &lp,
			    &sec) != KERN_SUCCESS ||
	    processor_set_default(host, &dflt) != KERN_SUCCESS)
		printf("act_test: [22] NOT ASKED — no privileged host port or "
		       "no default processor set\n");
	else {
		kr_name = host_processors(host, &by_name, &n_by_name);
		kr_priv = host_processors(host_priv, &list, &n);
		ints = PROCESSOR_INFO_ARRAY_MAX;
		kr_info = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO,
					      &answered, info, &ints);

		for (i = 0; kr_priv == KERN_SUCCESS && i < n; i++) {
			mach_port_t	assigned = MACH_PORT_NULL;

			/* The same port, so the same name in this space. */
			if (processor_get_assignment(list[i], &assigned) ==
			    KERN_SUCCESS) {
				if (assigned == dflt)
					in_default++;
				(void) mach_port_deallocate(me, assigned);
			}
		}
		if (kr_priv == KERN_SUCCESS && n > 0)
			kr_exit = processor_exit(list[n - 1]);

		if (kr_name == KERN_SUCCESS || kr_priv != KERN_SUCCESS ||
		    n == 0 || kr_info != KERN_SUCCESS || answered != n ||
		    ints != answered * PROCESSOR_CPU_LOAD_INFO_COUNT ||
		    in_default != n || kr_exit != KERN_NOT_SUPPORTED) {
			/* #802: two lines, neither past 256 bytes. */
			printf("act_test: [22] host_processors answered the name "
			       "port 0x%x and the privileged one 0x%x, %u "
			       "processors; host_processor_info 0x%x, %u "
			       "processors in %u ints\n",
			       kr_name, kr_priv, (unsigned) n, kr_info,
			       (unsigned) answered, (unsigned) ints);
			printf("act_test: [22] %u in the default set; "
			       "processor_exit 0x%x — WRONG, a processor's port "
			       "is the privileged host port's to give (#786)\n",
			       in_default, kr_exit);
			passed = 0;
		} else {
			/* #802: two lines, neither past 256 bytes. */
			printf("act_test: [22] host_processors refused the name "
			       "port with 0x%x and gave the privileged one %u "
			       "processors, every one in the default set\n",
			       kr_name, (unsigned) n);
			printf("act_test: [22] host_processor_info answered the "
			       "name port %u processors in %u ints; processor_exit "
			       "of the last one refused with 0x%x, and the machine "
			       "runs on (#786)\n",
			       (unsigned) answered, (unsigned) ints, kr_exit);
			passed = 1;
		}
	}

	for (i = 0; i < n_by_name; i++)
		(void) mach_port_deallocate(me, by_name[i]);
	if (by_name != NULL)
		(void) vm_deallocate(me, (vm_address_t) by_name,
				     n_by_name * sizeof(*by_name));
	for (i = 0; i < n; i++)
		(void) mach_port_deallocate(me, list[i]);
	if (list != NULL)
		(void) vm_deallocate(me, (vm_address_t) list,
				     n * sizeof(*list));
	if (dflt != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, dflt);
	if (host_priv != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, host_priv);
	if (device != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, device);
	if (lw != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, lw);
	if (lp != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, lp);
	if (sec != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, sec);
	(void) mach_port_deallocate(me, host);
	return passed;
}

/* ----------------------------------------------------------------
 * Arm twenty-six: what a receive that slept gives back in the six
 * registers the contract preserves (#771)
 * ---------------------------------------------------------------- */

/*
 * Arm five's other half.  <syscall/syscall.h> says rbx, rbp and r12-r15 come
 * back from a trap as they went in: the kernel's compiled C has kept them.  And
 * while the thread is in the trap, whoever stops it and reads it finds them in
 * the frame the entry wrote, if the entry put them there.  Until #771 it did
 * not, and thread_get_state() of a server asleep in its receive, which is where
 * a server is, answered with the rbp, r14 and r15 of that server's last trap,
 * or the zeros its frame began with.  From #771 to #1078 the receive itself
 * came back through that frame, and #771's first version woke every server
 * with those.
 *
 * So the call is made the way a program makes it, through libmach's stub,
 * with a pattern in each of the six (preserved.S: C cannot hold a value in a
 * named register across a call), and it is made to sleep.  The message comes
 * from a thread of this program, sent only once the kernel reports the
 * receiver WAITING -- which it reports after thread_dispatch() has cleared
 * TH_RUN, so the receiver has blocked and been switched away from.  That says
 * it sleeps, not where; the first call below is what makes it the receive.
 * Before it sends, the thread reads the receiver's registers.  The stub
 * keeps rbx, r12 and r13 itself, around the three arguments it carries in
 * them: on this trap, rbp, r14 and r15 are the kernel's to keep, and the three
 * that whoever reads the thread has to find.
 *
 * ⚠️ A receive that did not sleep asked nothing of either, so a sender that
 * never saw the receiver waiting makes this arm NOT ASKED, not passed.  The
 * first call, with a zero timeout, is not the question either: it brings the
 * helper's pages in before the receiver can be seen WAITING, since a thread
 * asleep in a page fault on its way into the receive reports the same.  It is
 * checked all the same: the promise is one for a call that sleeps and for one
 * that does not.
 */
extern mach_msg_return_t		arm26_trap_with_patterns(
					    const unsigned long long *args,
					    unsigned long long *got);
extern const unsigned long long		arm26_patterns[6];

static mach_port_t		arm_26_port;
static volatile mach_port_t	arm_26_receiver;
static volatile int		arm_26_ready;
static volatile int		arm_26_saw_waiting;
static volatile kern_return_t	arm_26_send_kr = -1;
static volatile kern_return_t	arm_26_read_kr = -1;
static struct x86_64_thread_state	arm_26_asleep;

static void *
arm_26_sender(void *arg)
{
	mach_msg_header_t	msg;
	struct act_window	w;
	int			i;

	(void) arg;

	for (i = 0; i < PATIENCE && !arm_26_ready; i++)
		nap(100);

	/* #1009: 10 s by the clock, not 1000 naps of 10 ms. */
	act_window_start(&w, 10);
	while (arm_26_ready && !act_window_over(&w, 10 * PATIENCE * 10)) {
		struct thread_basic_info	basic;
		mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;

		basic.run_state = 0;
		(void) thread_info(arm_26_receiver, THREAD_BASIC_INFO,
				   (thread_info_t) &basic, &n);
		if (basic.run_state == TH_STATE_WAITING) {
			arm_26_saw_waiting = 1;
			break;
		}
		(void) act_window_nap(&w);
	}

	if (arm_26_saw_waiting) {
		mach_msg_type_number_t	n = x86_64_THREAD_STATE_COUNT;

		arm_26_read_kr = thread_get_state(arm_26_receiver,
						  x86_64_THREAD_STATE,
						  (thread_state_t)
						  &arm_26_asleep, &n);
	}

	/*
	 * Sent whether or not the receiver was seen waiting: its receive has no
	 * timeout, and this is the only thing that ends it.
	 */
	msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
	msg.msgh_size = sizeof msg;
	msg.msgh_remote_port = arm_26_port;
	msg.msgh_local_port = MACH_PORT_NULL;
	msg.msgh_id = 771;
	arm_26_send_kr = mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0,
				  MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
				  MACH_PORT_NULL);
	return NULL;
}

/* The first of the six that is not its pattern, by name; 0 if none is. */
static const char *
arm_26_lost(const unsigned long long *got, unsigned long long *bad)
{
	static const char *const nm[6] = {
		"rbx", "rbp", "r12", "r13", "r14", "r15"
	};
	int	j;

	for (j = 0; j < 6; j++)
		if (got[j] != arm26_patterns[j]) {
			*bad = got[j];
			return nm[j];
		}
	return 0;
}

/* The port given back on every way out, and the verdict passed through. */
static int
arm_26_done(int verdict)
{
	(void) mach_port_destroy(mach_task_self(), arm_26_port);
	return verdict;
}

static int
arm_twenty_six_a_receive_that_slept_keeps_six(void)
{
	pthread_t		sender;
	struct roomy_msg	msg;
	unsigned long long	args[9], got[6], bad = 0;
	mach_msg_return_t	mr;
	kern_return_t		kr;
	const char		*lost;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&arm_26_port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [26] mach_port_allocate failed (%d) — WRONG\n",
		       kr);
		return 0;
	}

	/* mach_msg_overwrite_trap()'s nine, as libmach's mach_msg() passes them. */
	args[0] = (unsigned long long) (uintptr_t) &msg.h;
	args[1] = MACH_RCV_MSG | MACH_RCV_TIMEOUT;
	args[2] = 0;
	args[3] = sizeof msg;
	args[4] = arm_26_port;
	args[5] = 0;				/* the first call waits for nothing */
	args[6] = MACH_PORT_NULL;
	args[7] = 0;				/* MACH_MSG_NULL: into msg */
	args[8] = 0;

	mr = arm26_trap_with_patterns(args, got);
	if (mr != MACH_RCV_TIMED_OUT) {
		printf("act_test: [26] a receive with a zero timeout on an empty "
		       "port answered 0x%x, not MACH_RCV_TIMED_OUT — WRONG\n", mr);
		return arm_26_done(0);
	}
	lost = arm_26_lost(got, &bad);
	if (lost != 0) {
		printf("act_test: [26] %s came back from a receive that did not "
		       "wait holding 0x%llx, not the pattern it went in with, "
		       "and the contract preserves it — WRONG\n", lost, bad);
		return arm_26_done(0);
	}

	arm_26_receiver = mach_thread_self();
	if (pthread_create(&sender, NULL, arm_26_sender, NULL) != 0) {
		printf("act_test: [26] pthread_create failed — WRONG\n");
		(void) mach_port_deallocate(mach_task_self(), arm_26_receiver);
		return arm_26_done(0);
	}

	args[1] = MACH_RCV_MSG;
	args[5] = MACH_MSG_TIMEOUT_NONE;
	arm_26_ready = 1;
	mr = arm26_trap_with_patterns(args, got);
	arm_26_ready = 0;
	(void) pthread_join(sender, NULL);
	(void) mach_port_deallocate(mach_task_self(), arm_26_receiver);

	if (mr != MACH_MSG_SUCCESS || arm_26_send_kr != MACH_MSG_SUCCESS) {
		printf("act_test: [26] the receive answered 0x%x and the send "
		       "0x%x — WRONG\n", mr, arm_26_send_kr);
		return arm_26_done(0);
	}
	if (!arm_26_saw_waiting) {
		printf("act_test: [26] NOT ASKED — the sender never saw the "
		       "receiver WAITING, so the receive may not have slept, and "
		       "nobody read it asleep (#771)\n");
		return arm_26_done(-1);
	}
	lost = arm_26_lost(got, &bad);
	if (lost != 0) {
		printf("act_test: [26] %s came back from a receive that slept "
		       "holding 0x%llx, not the pattern it went in with, and the "
		       "contract preserves it (#771) — WRONG\n", lost, bad);
		return arm_26_done(0);
	}

	/* The three that the stub leaves alone, as they were read in its sleep. */
	if (arm_26_read_kr != KERN_SUCCESS ||
	    arm_26_asleep.rbp != arm26_patterns[1] ||
	    arm_26_asleep.r14 != arm26_patterns[4] ||
	    arm_26_asleep.r15 != arm26_patterns[5]) {
		printf("act_test: [26] thread_get_state() of the thread asleep in "
		       "the receive answered %d, rbp 0x%llx, r14 0x%llx and r15 "
		       "0x%llx, not the patterns they held (#771, #1078) — "
		       "WRONG\n", arm_26_read_kr,
		       (unsigned long long) arm_26_asleep.rbp,
		       (unsigned long long) arm_26_asleep.r14,
		       (unsigned long long) arm_26_asleep.r15);
		return arm_26_done(0);
	}

	printf("act_test: [26] a receive the kernel reported WAITING came back "
	       "with rbx, rbp and r12-r15 as they went in, and thread_get_state() "
	       "read them there while it slept: rbp 0x%llx, r14 0x%llx, r15 "
	       "0x%llx (#771)\n", got[1], got[4], got[5]);
	return arm_26_done(1);
}

/*
 * Arm twenty-seven (#808): a send whose size cannot take the trailer is
 * refused, cleanly, before the kernel adds the trailer to it.
 *
 * ipc_kmsg_get() sizes the kernel buffer by `send_size + MAX_TRAILER_SIZE' in
 * mach_msg_size_t, which is 32 bits, and then copies `send_size' bytes into
 * it.  A send_size near 2^32 wraps the sum to a small buffer and the copy runs
 * past it -- the kernel heap overrun of #808.  The fix refuses such a size up
 * front with MACH_SEND_TOO_LARGE, before any buffer or copy, so on a healthy
 * tree this arm overruns nothing: the trap returns at its first test.
 *
 * The message is a bare header with a real send right as its destination, so
 * nothing but its size is wrong; the size check precedes the port work, so the
 * destination only keeps the trap on the ordinary send path.
 */
static int
arm_twenty_seven_send_size_cannot_take_the_trailer(void)
{
	mach_port_t		port;
	mach_msg_header_t	hdr;
	mach_msg_return_t	mr;
	kern_return_t		kr;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [27] mach_port_allocate failed (%d) — "
		       "WRONG\n", kr);
		return 0;
	}
	kr = mach_port_insert_right(mach_task_self(), port, port,
				    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [27] insert_right failed (%d) — WRONG\n", kr);
		(void) mach_port_destroy(mach_task_self(), port);
		return 0;
	}

	hdr.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	hdr.msgh_size = sizeof hdr;
	hdr.msgh_remote_port = port;
	hdr.msgh_local_port = MACH_PORT_NULL;
	hdr.msgh_reserved = 0;
	hdr.msgh_id = 0;

	/*
	 * A multiple of four, at least a header, and larger than any size the
	 * trailer fits after: the value the kernel must refuse rather than add
	 * to.  The buffer handed over is one header; the fix never reads past
	 * it.
	 */
	mr = mach_msg(&hdr, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
		      (mach_msg_size_t) 0xFFFFFFFCu, 0, MACH_PORT_NULL,
		      0, MACH_PORT_NULL);

	(void) mach_port_destroy(mach_task_self(), port);

	if (mr != MACH_SEND_TOO_LARGE) {
		printf("act_test: [27] a send of 0xFFFFFFFC bytes answered "
		       "0x%x, not MACH_SEND_TOO_LARGE — WRONG (#808)\n",
		       (int) mr);
		return 0;
	}

	printf("act_test: [27] a send whose size cannot take the trailer was "
	       "refused with MACH_SEND_TOO_LARGE, before the buffer (#808)\n");
	return 1;
}

/*
 * A receive right with a send right beside it, for the arms below that only
 * need a port of their own.  MACH_PORT_NULL, said, when either step fails.
 */
static mach_port_t
arm_own_port(int arm)
{
	mach_port_t	port;
	kern_return_t	kr;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [%d] mach_port_allocate failed (%d) — "
		       "WRONG\n", arm, kr);
		return MACH_PORT_NULL;
	}
	kr = mach_port_insert_right(mach_task_self(), port, port,
				    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [%d] insert_right failed (%d) — WRONG\n",
		       arm, kr);
		(void) mach_port_destroy(mach_task_self(), port);
		return MACH_PORT_NULL;
	}
	return port;
}

/*
 * Arm twenty-eight (#808): a send past the largest message the kernel takes
 * inline is refused as too large, not left to fail for want of a buffer.
 *
 * The kernel's buffer for a message comes from kalloc, which has nothing past
 * kalloc_map -- 8 MiB -- to give.  Since #808 a send past IKM_MAX_MSG_SIZE, a
 * little less than that, is answered MACH_SEND_TOO_LARGE before any buffer is
 * asked for; before it the size passed the only bound there was, the
 * allocation failed, and the answer was MACH_SEND_NO_BUFFER.  The message is a
 * bare header at the start of 8 MiB and a page of mapped memory, so a kernel
 * that tried to copy it in would find every byte it asked for.
 */
#define	A28_SIZE	((mach_msg_size_t) (8u * 1024 * 1024 + 4))

static int
arm_twenty_eight_send_past_the_inline_limit(void)
{
	vm_address_t		buf = 0;
	vm_size_t		len = A28_SIZE + vm_page_size;
	mach_msg_header_t	*hdr;
	mach_msg_return_t	mr;
	mach_port_t		port;
	kern_return_t		kr;

	kr = vm_allocate(mach_task_self(), &buf, len, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [28] vm_allocate of %lu bytes failed (%d) — "
		       "WRONG\n", (unsigned long) len, kr);
		return 0;
	}
	port = arm_own_port(28);
	if (port == MACH_PORT_NULL) {
		(void) vm_deallocate(mach_task_self(), buf, len);
		return 0;
	}

	hdr = (mach_msg_header_t *) buf;
	hdr->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	hdr->msgh_size = A28_SIZE;
	hdr->msgh_remote_port = port;
	hdr->msgh_local_port = MACH_PORT_NULL;
	hdr->msgh_reserved = 0;
	hdr->msgh_id = 0;

	mr = mach_msg(hdr, MACH_SEND_MSG | MACH_SEND_TIMEOUT, A28_SIZE, 0,
		      MACH_PORT_NULL, 0, MACH_PORT_NULL);

	(void) mach_port_destroy(mach_task_self(), port);
	(void) vm_deallocate(mach_task_self(), buf, len);

	if (mr != MACH_SEND_TOO_LARGE) {
		printf("act_test: [28] a send of %u bytes, past the largest "
		       "inline message, answered 0x%x%s, not MACH_SEND_TOO_LARGE "
		       "— WRONG (#808)\n", (unsigned) A28_SIZE, (int) mr,
		       mr == MACH_SEND_NO_BUFFER
		       ? " (MACH_SEND_NO_BUFFER: the kernel tried to allocate it)"
		       : "");
		return 0;
	}

	printf("act_test: [28] a send of %u bytes, past the largest inline "
	       "message, was refused with MACH_SEND_TOO_LARGE before any "
	       "buffer (#808)\n", (unsigned) A28_SIZE);
	return 1;
}

/*
 * Arm twenty-nine (#808): a receive is measured with the trailer it asks for.
 *
 * The queue compared the message with rcv_size less the smallest trailer,
 * because mach_msg_receive() handed it the timeout bit and nothing else of
 * the option, while the copyout then wrote the trailer the option asked for:
 * a message that fitted with the smallest trailer and not with the sender's
 * was taken, and written past rcv_size into the receiver's own memory.  Here
 * the buffer is rcv_size bytes with canaries after them, rcv_size holding the
 * message and the smallest trailer only; the receive must answer
 * MACH_RCV_TOO_LARGE and leave every canary.
 */
#define	A29_CANARY	0xa5

static int
arm_twenty_nine_receive_measured_with_its_trailer(void)
{
	struct {
		mach_msg_header_t	h;
		unsigned int		body[6];
	} out;
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[256];
	} in;
	mach_msg_size_t		rcv_size = sizeof out + sizeof (mach_msg_trailer_t);
	mach_msg_return_t	mr;
	mach_port_t		port;
	unsigned		i, hit = 0;

	port = arm_own_port(29);
	if (port == MACH_PORT_NULL)
		return 0;

	out.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	out.h.msgh_size = sizeof out;
	out.h.msgh_remote_port = port;
	out.h.msgh_local_port = MACH_PORT_NULL;
	out.h.msgh_reserved = 0;
	out.h.msgh_id = 29;
	for (i = 0; i < 6; i++)
		out.body[i] = i;

	mr = mach_msg(&out.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof out, 0,
		      MACH_PORT_NULL, 0, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS) {
		printf("act_test: [29] the send answered 0x%x — WRONG\n",
		       (int) mr);
		(void) mach_port_destroy(mach_task_self(), port);
		return 0;
	}

	for (i = 0; i < sizeof in.bytes; i++)
		in.bytes[i] = A29_CANARY;

	mr = mach_msg(&in.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT |
		      MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
		      MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_SENDER),
		      0, rcv_size, port, 0, MACH_PORT_NULL);

	for (i = rcv_size; i < sizeof in.bytes; i++)
		if (in.bytes[i] != A29_CANARY)
			hit++;

	(void) mach_port_destroy(mach_task_self(), port);

	if (mr != MACH_RCV_TOO_LARGE || hit != 0) {
		printf("act_test: [29] a %u-byte message received into %u bytes "
		       "with the sender's trailer asked for answered 0x%x, and %u "
		       "bytes past rcv_size changed — WRONG, expected "
		       "MACH_RCV_TOO_LARGE and none (#808)\n",
		       (unsigned) sizeof out, (unsigned) rcv_size, (int) mr, hit);
		return 0;
	}

	printf("act_test: [29] a %u-byte message received into %u bytes with the "
	       "sender's trailer asked for was MACH_RCV_TOO_LARGE, and nothing "
	       "past rcv_size changed (#808)\n", (unsigned) sizeof out,
	       (unsigned) rcv_size);
	return 1;
}

/*
 * Arm thirty (#808): a scatter list is measured with its body's own size.
 *
 * With MACH_RCV_OVERWRITE the receive buffer, past its header, is a list of
 * descriptors: a body, then as many descriptors as the body says.  The check
 * added the count's 4 bytes for the body, which on x86-64 is 8, so a list
 * that ended 4 bytes short of its last descriptor passed it.  Here the list
 * is a body that says one descriptor and room for 4 bytes less than that,
 * and no message is queued: the receive must answer MACH_RCV_INVALID_TYPE,
 * from the list, before it looks at the queue -- a kernel that let the list
 * through answers MACH_RCV_TIMED_OUT instead.
 */
static int
arm_thirty_scatter_list_one_word_short(void)
{
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[128];
	} buf;
	mach_msg_body_t		*body = (mach_msg_body_t *) (&buf.h + 1);
	mach_msg_size_t		scatter_size;
	mach_msg_return_t	mr;
	mach_port_t		port;
	unsigned		i;

	scatter_size = sizeof (mach_msg_header_t) + 4
		       + sizeof (mach_msg_descriptor_t);

	port = arm_own_port(30);
	if (port == MACH_PORT_NULL)
		return 0;

	for (i = 0; i < sizeof buf.bytes; i++)
		buf.bytes[i] = 0;
	body->msgh_descriptor_count = 1;

	mr = mach_msg_overwrite(&buf.h, MACH_RCV_MSG | MACH_RCV_OVERWRITE |
				MACH_RCV_TIMEOUT, 0, sizeof buf, port, 0,
				MACH_PORT_NULL, &buf.h, scatter_size);

	(void) mach_port_destroy(mach_task_self(), port);

	if (mr != MACH_RCV_INVALID_TYPE) {
		printf("act_test: [30] a scatter list of %u bytes for one "
		       "%u-byte descriptor after an %u-byte body answered 0x%x, "
		       "not MACH_RCV_INVALID_TYPE — WRONG (#808)\n",
		       (unsigned) (scatter_size - sizeof (mach_msg_header_t)),
		       (unsigned) sizeof (mach_msg_descriptor_t),
		       (unsigned) sizeof (mach_msg_body_t), (int) mr);
		return 0;
	}

	printf("act_test: [30] a scatter list of %u bytes for one %u-byte "
	       "descriptor after an %u-byte body was refused with "
	       "MACH_RCV_INVALID_TYPE (#808)\n",
	       (unsigned) (scatter_size - sizeof (mach_msg_header_t)),
	       (unsigned) sizeof (mach_msg_descriptor_t),
	       (unsigned) sizeof (mach_msg_body_t));
	return 1;
}

/*
 * Arm thirty-one (#840): a complex message's descriptor count is bounded by
 * the message's size in bytes.
 *
 * ipc_kmsg_copyin_body() compared the descriptors' end with
 * `&kmsg->ikm_header + msgh_size', a sum that moves msgh_size headers of 24
 * bytes: a count of up to 24 times what the message holds passed, and the
 * descriptors past its end were taken as its own.  Here a message holds one
 * port descriptor and says two, then fifty, and each send must answer
 * MACH_SEND_MSG_TOO_SMALL.  One too many goes first: on a kernel without the
 * bound the second descriptor is read from just past the message, where the
 * kernel's own trailer lies, and the send answers something else -- fifty
 * would read whatever follows the buffer, so it is not asked after a WRONG.
 */
static int
arm_thirty_one_descriptor_count_past_the_message(void)
{
	struct {
		mach_msg_header_t		h;
		mach_msg_body_t			b;
		mach_msg_port_descriptor_t	d;
	} m;
	static const unsigned	says[] = { 2, 50 };
	mach_msg_return_t	mr;
	mach_port_t		port;
	unsigned		i, j;

	port = arm_own_port(31);
	if (port == MACH_PORT_NULL)
		return 0;

	for (i = 0; i < sizeof says / sizeof says[0]; i++) {
		for (j = 0; j < sizeof m; j++)
			((unsigned char *) &m)[j] = 0;
		m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX
				| MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		m.h.msgh_size = sizeof m;
		m.h.msgh_remote_port = port;
		m.h.msgh_local_port = MACH_PORT_NULL;
		m.h.msgh_id = 31;
		m.b.msgh_descriptor_count = says[i];
		m.d.name = MACH_PORT_NULL;
		m.d.disposition = MACH_MSG_TYPE_COPY_SEND;
		m.d.type = MACH_MSG_PORT_DESCRIPTOR;

		mr = mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m,
			      0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
		if (mr != MACH_SEND_MSG_TOO_SMALL) {
			printf("act_test: [31] a %u-byte message holding one "
			       "descriptor and saying %u answered 0x%x, not "
			       "MACH_SEND_MSG_TOO_SMALL — WRONG (#840)\n",
			       (unsigned) sizeof m, says[i], (int) mr);
			(void) mach_port_destroy(mach_task_self(), port);
			return 0;
		}
	}

	(void) mach_port_destroy(mach_task_self(), port);
	printf("act_test: [31] a %u-byte message holding one descriptor and "
	       "saying 2, then 50, was refused with MACH_SEND_MSG_TOO_SMALL "
	       "both times (#840)\n", (unsigned) sizeof m);
	return 1;
}

/*
 * Arm thirty-two (#841): an exception answered with more than the kernel's
 * stub asked for is a failed answer, and nothing more.
 *
 * The kernel raises an exception with mach_msg_rpc_from_kernel(), receiving
 * the answer into the generated stub's union of request and reply, on its own
 * stack, with rcv_size the reply it expects -- 36 bytes for exception_raise.
 * The size of the answer is the answerer's.  When it was larger, the kernel
 * said MACH_RCV_TOO_LARGE, but copied all of it into that union first.
 *
 * Here a thread's own exception port gets the exception and is answered with
 * 4096 bytes of zeroes, then the task's port gets it, as it must when the
 * thread's answer failed, and the thread is ended there.  A kernel that copies
 * the 4096 bytes writes them over its own stack, and the returns that follow
 * come back to nothing.  The address the thread loads from is mapped by no arm.
 */
#define	A32_PROBE	((vm_offset_t) 0x0000500000000000ULL)
#define	A32_ANSWER	4096
#define	A32_RAISE_ID	2401	/* exception_raise, exc.defs */

static mach_port_t		arm_thirty_two_port;
static volatile kern_return_t	arm_thirty_two_set_kr = -1;

static void *
arm_thirty_two_victim(void *arg)
{
	(void) arg;
	arm_thirty_two_thread = mach_thread_self();
	arm_thirty_two_set_kr =
	    thread_set_exception_ports(arm_thirty_two_thread,
				       EXC_MASK_BAD_ACCESS, arm_thirty_two_port,
				       EXCEPTION_DEFAULT, THREAD_STATE_NONE);
	if (arm_thirty_two_set_kr == KERN_SUCCESS)
		(void) *(volatile unsigned long *) A32_PROBE;
	return NULL;
}

static int
arm_thirty_two_exception_answered_too_large(void)
{
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[1024];
	} req, kreq, kans;
	static union {
		mach_msg_header_t	h;
		unsigned char		bytes[A32_ANSWER];
	} ans;
	mach_port_t		tport, kport;
	mach_msg_return_t	mr, sent = MACH_MSG_SUCCESS;
	kern_return_t		kr;
	pthread_t		victim;
	unsigned		i;
	int			ok = 0;

	tport = arm_own_port(32);
	if (tport == MACH_PORT_NULL)
		return 0;
	kport = arm_own_port(32);
	if (kport == MACH_PORT_NULL) {
		(void) mach_port_destroy(mach_task_self(), tport);
		return 0;
	}
	kr = task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS,
				      kport, EXCEPTION_DEFAULT,
				      THREAD_STATE_NONE);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [32] task_set_exception_ports failed (%d) — "
		       "WRONG\n", kr);
		(void) mach_port_destroy(mach_task_self(), tport);
		(void) mach_port_destroy(mach_task_self(), kport);
		return 0;
	}

	arm_thirty_two_port = tport;
	arm_thirty_two_armed = 1;
	if (pthread_create(&victim, NULL, arm_thirty_two_victim, NULL) != 0) {
		printf("act_test: [32] pthread_create failed — WRONG\n");
		arm_thirty_two_armed = 0;
		ok = -1;
	}

	/* The thread's port first: the request, and an answer far too large. */
	if (ok == 0) {
		mr = mach_msg(&req.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			      sizeof req, tport, 5000, MACH_PORT_NULL);
		if (mr != MACH_MSG_SUCCESS || req.h.msgh_id != A32_RAISE_ID) {
			printf("act_test: [32] the thread's port got 0x%x, id %d, "
			       "not exception_raise (the set answered %d) — "
			       "WRONG\n", (int) mr,
			       mr == MACH_MSG_SUCCESS ? req.h.msgh_id : -1,
			       (int) arm_thirty_two_set_kr);
			ok = -1;
		}
	}
	if (ok == 0) {
		for (i = 0; i < sizeof ans.bytes; i++)
			ans.bytes[i] = 0;
		ans.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
		ans.h.msgh_size = A32_ANSWER;
		ans.h.msgh_remote_port = req.h.msgh_remote_port;
		ans.h.msgh_local_port = MACH_PORT_NULL;
		ans.h.msgh_id = req.h.msgh_id + 100;
		sent = mach_msg(&ans.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
				A32_ANSWER, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);

		/*
		 * The request was received raw, not through exc_server, so its
		 * two rights -- the thread's and the task's -- are this arm's
		 * to give back.
		 */
		{
			struct {
				mach_msg_header_t		h;
				mach_msg_body_t			b;
				mach_msg_port_descriptor_t	thread, task;
			} *rq = (void *) &req;

			if ((req.h.msgh_bits & MACH_MSGH_BITS_COMPLEX)
			    && rq->b.msgh_descriptor_count >= 2) {
				(void) mach_port_deallocate(mach_task_self(),
							    rq->thread.name);
				(void) mach_port_deallocate(mach_task_self(),
							    rq->task.name);
			}
		}

		/* Then the task's port, answered by catch_exception_raise(). */
		mr = mach_msg(&kreq.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			      sizeof kreq, kport, 5000, MACH_PORT_NULL);
		if (mr == MACH_MSG_SUCCESS) {
			(void) exc_server(&kreq.h, &kans.h);
			(void) mach_msg(&kans.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
					kans.h.msgh_size, 0, MACH_PORT_NULL, 0,
					MACH_PORT_NULL);
		}
	}

	arm_thirty_two_armed = 0;
	(void) task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS,
					MACH_PORT_NULL, EXCEPTION_DEFAULT,
					THREAD_STATE_NONE);
	if (arm_thirty_two_thread != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(),
					    arm_thirty_two_thread);
	(void) mach_port_destroy(mach_task_self(), tport);
	(void) mach_port_destroy(mach_task_self(), kport);

	if (ok != 0)
		return 0;
	if (sent != MACH_MSG_SUCCESS || !arm_thirty_two_task_seen
	    || arm_thirty_two_exception != EXC_BAD_ACCESS
	    || arm_thirty_two_named_the_victim != 1) {
		printf("act_test: [32] after a %d-byte answer at the thread's "
		       "port (sent 0x%x), the task's port %s exception %d, "
		       "naming the thread %d — WRONG, expected EXC_BAD_ACCESS "
		       "there, for the same thread (#841)\n", A32_ANSWER,
		       (int) sent, arm_thirty_two_task_seen ? "got"
						     : "never got",
		       arm_thirty_two_exception,
		       arm_thirty_two_named_the_victim);
		return 0;
	}

	printf("act_test: [32] an exception answered at the thread's port with "
	       "%d bytes, where the kernel's stub reads 36, was taken as a "
	       "failed answer and went on to the task's port (#841)\n",
	       A32_ANSWER);
	return 1;
}

/*
 * Arm thirty-three (#842): a receive asking for a trailer this kernel does not
 * have is refused before anything is received.
 *
 * The elements a receive asks for are four bits of its option, and indexed a
 * table of three trailer sizes with nothing to stop them: past it, a value
 * read from beyond the table became the trailer's size.  Here three receives
 * ask for elements 3 and 15 and for trailer format 1, on a port with nothing
 * queued and a timeout of zero.  Each must answer MACH_RCV_INVALID_TRAILER; a
 * kernel that does not look answers MACH_RCV_TIMED_OUT, before it gets as far
 * as the table, so asking is safe there too.
 */
static int
arm_thirty_three_trailer_not_there(void)
{
	static const struct {
		mach_msg_option_t	trailer;
		const char		*what;
	} ask[] = {
		{ MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0)
		  | MACH_RCV_TRAILER_ELEMENTS(3), "element 3" },
		{ MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0)
		  | MACH_RCV_TRAILER_ELEMENTS(15), "element 15" },
		{ MACH_RCV_TRAILER_TYPE(1), "format 1" },
	};
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[256];
	} buf;
	mach_msg_return_t	mr;
	mach_port_t		port;
	unsigned		i;

	port = arm_own_port(33);
	if (port == MACH_PORT_NULL)
		return 0;

	for (i = 0; i < sizeof ask / sizeof ask[0]; i++) {
		mr = mach_msg(&buf.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT
			      | ask[i].trailer, 0, sizeof buf, port, 0,
			      MACH_PORT_NULL);
		if (mr != MACH_RCV_INVALID_TRAILER) {
			printf("act_test: [33] a receive asking for trailer %s "
			       "answered 0x%x, not MACH_RCV_INVALID_TRAILER — "
			       "WRONG (#842)\n", ask[i].what, (int) mr);
			(void) mach_port_destroy(mach_task_self(), port);
			return 0;
		}
	}

	(void) mach_port_destroy(mach_task_self(), port);
	printf("act_test: [33] receives asking for trailer element 3, element "
	       "15 and format 1 were each refused with MACH_RCV_INVALID_TRAILER "
	       "(#842)\n");
	return 1;
}

/*
 * Arm thirty-four (#844): an RPC whose reply does not fit is told so with the
 * reply's own sequence number in its trailer.
 *
 * On the hot path of mach_msg_overwrite_trap(), a reply too large for
 * rcv_size goes to slow_copyout, where msg_receive_error() writes a header
 * and the trailer asked for -- and took the sequence number from a variable
 * only the slow receive sets, so on the hot path it was whatever the kernel's
 * stack held.  Here the reply port has had three messages received from it,
 * so the replies are its fourth and on, sequence numbers 3, 4, ...; a server
 * thread answers A34_ROUNDS RPCs, each with 256 bytes into a receive of 64
 * that asks for the sequence number, and each trailer must say its own reply's.
 *
 * Many rounds and not one, because only an RPC the hot path carries reaches
 * the defect, and one RPC did not reliably take it: a first ablation with a
 * single round caught 1 boot of 4.  After the first round the server is
 * already waiting in its receive when the next request comes, which is when
 * the hot path hands off.
 */
#define	A34_PRELOAD	3
#define	A34_ROUNDS	32
#define	A34_REPLY	256
#define	A34_RCV		64

static mach_port_t		arm_thirty_four_service;
static volatile mach_msg_return_t arm_thirty_four_server_rcv = -1;
static volatile mach_msg_return_t arm_thirty_four_server_snd = -1;

static void *
arm_thirty_four_server(void *arg)
{
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[256];
	} req;
	static union {
		mach_msg_header_t	h;
		unsigned char		bytes[A34_REPLY];
	} rep;
	unsigned	i, round;

	(void) arg;
	for (i = 0; i < sizeof rep.bytes; i++)
		rep.bytes[i] = 0;

	for (round = 0; round < A34_ROUNDS; round++) {
		arm_thirty_four_server_rcv =
		    mach_msg(&req.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			     sizeof req, arm_thirty_four_service, 10000,
			     MACH_PORT_NULL);
		if (arm_thirty_four_server_rcv != MACH_MSG_SUCCESS)
			return NULL;

		rep.h.msgh_bits = MACH_MSGH_BITS(
		    MACH_MSGH_BITS_REMOTE(req.h.msgh_bits), 0);
		rep.h.msgh_size = A34_REPLY;
		rep.h.msgh_remote_port = req.h.msgh_remote_port;
		rep.h.msgh_local_port = MACH_PORT_NULL;
		rep.h.msgh_id = req.h.msgh_id + 100;
		arm_thirty_four_server_snd =
		    mach_msg(&rep.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
			     A34_REPLY, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
	}
	return NULL;
}

static int
arm_thirty_four_rpc_reply_seqno(void)
{
	mach_msg_header_t	small;
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[A34_RCV];
	} buf;
	mach_msg_seqno_trailer_t	*tr;
	mach_port_t		reply;
	mach_msg_return_t	mr, bad_mr = MACH_MSG_SUCCESS;
	pthread_t		server;
	unsigned		i, round, bad_round = A34_ROUNDS;
	unsigned		bad_seqno = 0;

	arm_thirty_four_service = arm_own_port(34);
	if (arm_thirty_four_service == MACH_PORT_NULL)
		return 0;
	reply = arm_own_port(34);
	if (reply == MACH_PORT_NULL) {
		(void) mach_port_destroy(mach_task_self(),
					 arm_thirty_four_service);
		return 0;
	}

	/* Three messages through the reply port, so the next is number 3. */
	for (i = 0; i < A34_PRELOAD; i++) {
		small.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		small.msgh_size = sizeof small;
		small.msgh_remote_port = reply;
		small.msgh_local_port = MACH_PORT_NULL;
		small.msgh_reserved = 0;
		small.msgh_id = 34;
		mr = mach_msg(&small, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
			      sizeof small, 0, MACH_PORT_NULL, 0,
			      MACH_PORT_NULL);
		if (mr == MACH_MSG_SUCCESS)
			mr = mach_msg(&buf.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
				      sizeof buf, reply, 0, MACH_PORT_NULL);
		if (mr != MACH_MSG_SUCCESS) {
			printf("act_test: [34] message %u through the reply port "
			       "answered 0x%x — WRONG\n", i, (int) mr);
			(void) mach_port_destroy(mach_task_self(), reply);
			(void) mach_port_destroy(mach_task_self(),
						 arm_thirty_four_service);
			return 0;
		}
	}

	if (pthread_create(&server, NULL, arm_thirty_four_server, NULL) != 0) {
		printf("act_test: [34] pthread_create failed — WRONG\n");
		(void) mach_port_destroy(mach_task_self(), reply);
		(void) mach_port_destroy(mach_task_self(),
					 arm_thirty_four_service);
		return 0;
	}
	/* Let the server get to its receive, so the RPC can hand off to it. */
	for (i = 0; i < 20 && arm_thirty_four_server_rcv == -1; i++)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1);

	for (round = 0; round < A34_ROUNDS; round++) {
		for (i = 0; i < sizeof buf.bytes; i++)
			buf.bytes[i] = 0;
		buf.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
						 MACH_MSG_TYPE_MAKE_SEND_ONCE);
		buf.h.msgh_size = sizeof (mach_msg_header_t);
		buf.h.msgh_remote_port = arm_thirty_four_service;
		buf.h.msgh_local_port = reply;
		buf.h.msgh_reserved = 0;
		buf.h.msgh_id = 3400;
		mr = mach_msg(&buf.h, MACH_SEND_MSG | MACH_RCV_MSG
			      | MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0)
			      | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_SEQNO),
			      sizeof (mach_msg_header_t), A34_RCV, reply,
			      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		tr = (mach_msg_seqno_trailer_t *)
		     (buf.bytes + ((sizeof (mach_msg_header_t) + 3) & ~3UL));

		if (bad_round == A34_ROUNDS
		    && (mr != MACH_RCV_TOO_LARGE
			|| tr->msgh_seqno != A34_PRELOAD + round)) {
			bad_round = round;
			bad_seqno = (unsigned) tr->msgh_seqno;
			bad_mr = mr;
		}
		/* A request that was never sent leaves the server waiting. */
		if (mr != MACH_RCV_TOO_LARGE && mr != MACH_MSG_SUCCESS)
			break;
	}

	(void) pthread_join(server, NULL);
	(void) mach_port_destroy(mach_task_self(), reply);
	(void) mach_port_destroy(mach_task_self(), arm_thirty_four_service);

	if (bad_round < A34_ROUNDS) {
		printf("act_test: [34] RPC %u of %u, whose %u-byte reply does not "
		       "fit %u bytes, answered 0x%x, its trailer saying sequence "
		       "number %u (server: 0x%x, 0x%x) — WRONG, expected "
		       "MACH_RCV_TOO_LARGE and %u (#844)\n", bad_round + 1,
		       A34_ROUNDS, A34_REPLY, A34_RCV, (int) bad_mr, bad_seqno,
		       (int) arm_thirty_four_server_rcv,
		       (int) arm_thirty_four_server_snd,
		       A34_PRELOAD + bad_round);
		return 0;
	}

	printf("act_test: [34] %u RPCs whose %u-byte replies do not fit %u bytes "
	       "were each MACH_RCV_TOO_LARGE, their trailers saying their own "
	       "sequence numbers, %u to %u, read back (#844)\n", A34_ROUNDS,
	       A34_REPLY, A34_RCV, A34_PRELOAD, A34_PRELOAD + A34_ROUNDS - 1);
	return 1;
}

/*
 * Arm thirty-five (#843): an out-of-line port array the receiver has no room
 * for is released alone; the descriptors delivered before it stay delivered.
 *
 * ipc_kmsg_copyout_body() delivers a message's descriptors in order.  When
 * vm_allocate() failed for a port array in the receiver's map, it cleaned the
 * whole body from the first descriptor, so rights already moved to the
 * receiver were released a second time.
 *
 * Here a port P, with a no-senders notification asked for, has one send
 * right, and it travels in a port descriptor; a port array follows, and the
 * message is received with this task's address space full, so the array has
 * nowhere to go.  The receive must report the array's failure, P's right must
 * arrive, and P must not hear "no senders": the right is this task's again.
 * A kernel that releases it twice takes P's count of send rights to zero while
 * the right is held, and the notification comes.  Nothing is printed while
 * the space is full: printing may need memory.
 */
#define	A35_FILL_MAX	1024

static vm_address_t	a35_fill_addr[A35_FILL_MAX];
static vm_size_t	a35_fill_size[A35_FILL_MAX];

/* Every hole of the address space taken, largest first; the count taken. */
static unsigned
a35_fill_the_space(void)
{
	vm_size_t	size;
	unsigned	n = 0;

	for (size = (vm_size_t) 1 << 46; size >= vm_page_size; size >>= 1) {
		while (n < A35_FILL_MAX) {
			vm_address_t	addr = 0;

			if (vm_allocate(mach_task_self(), &addr, size, TRUE)
			    != KERN_SUCCESS)
				break;
			a35_fill_addr[n] = addr;
			a35_fill_size[n] = size;
			n++;
		}
	}
	return n;
}

static void
a35_empty_the_space(unsigned n)
{
	while (n > 0) {
		n--;
		(void) vm_deallocate(mach_task_self(), a35_fill_addr[n],
				     a35_fill_size[n]);
	}
}

static int
arm_thirty_five_port_array_with_no_room(void)
{
	struct {
		mach_msg_header_t		h;
		mach_msg_body_t			b;
		mach_msg_port_descriptor_t	port;
		mach_msg_ool_ports_descriptor_t	ports;
	} m;
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[512];
	} r, note;
	mach_port_t		dest, p, q, notify, prev = MACH_PORT_NULL;
	mach_port_t		one[1];
	mach_port_urefs_t	refs = 0;
	mach_msg_return_t	mr, sent, heard;
	vm_address_t		probe = 0;
	kern_return_t		kr, full;
	unsigned		filled, i;
	int			ok = 0;

	dest = arm_own_port(35);
	p = arm_own_port(35);		/* one send right: the one that travels */
	q = arm_own_port(35);
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&notify);
	if (dest == MACH_PORT_NULL || p == MACH_PORT_NULL
	    || q == MACH_PORT_NULL || kr != KERN_SUCCESS) {
		printf("act_test: [35] the ports could not be made — WRONG\n");
		return 0;
	}
	kr = mach_port_request_notification(mach_task_self(), p,
					    MACH_NOTIFY_NO_SENDERS, 0, notify,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [35] the no-senders request answered %d — "
		       "WRONG\n", kr);
		return 0;
	}

	for (i = 0; i < sizeof m; i++)
		((unsigned char *) &m)[i] = 0;
	m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX
			| MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.h.msgh_size = sizeof m;
	m.h.msgh_remote_port = dest;
	m.h.msgh_local_port = MACH_PORT_NULL;
	m.h.msgh_id = 35;
	m.b.msgh_descriptor_count = 2;
	m.port.name = p;
	m.port.disposition = MACH_MSG_TYPE_MOVE_SEND;
	m.port.type = MACH_MSG_PORT_DESCRIPTOR;
	one[0] = q;
	m.ports.address = one;
	m.ports.count = 1;
	m.ports.deallocate = FALSE;
	m.ports.copy = MACH_MSG_PHYSICAL_COPY;
	m.ports.disposition = MACH_MSG_TYPE_COPY_SEND;
	m.ports.type = MACH_MSG_OOL_PORTS_DESCRIPTOR;

	sent = mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0,
			MACH_PORT_NULL, 0, MACH_PORT_NULL);

	for (i = 0; i < sizeof r.bytes; i++)	/* its pages, touched now */
		r.bytes[i] = 0;

	/* ── the space full: no printing until it is emptied ── */
	filled = a35_fill_the_space();
	full = vm_allocate(mach_task_self(), &probe, vm_page_size, TRUE);
	mr = MACH_MSG_SUCCESS;
	if (sent == MACH_MSG_SUCCESS && full != KERN_SUCCESS)
		mr = mach_msg(&r.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			      sizeof r, dest, 0, MACH_PORT_NULL);
	if (full == KERN_SUCCESS)
		(void) vm_deallocate(mach_task_self(), probe, vm_page_size);
	a35_empty_the_space(filled);
	/* ── emptied ── */

	(void) mach_port_get_refs(mach_task_self(), p, MACH_PORT_RIGHT_SEND,
				  &refs);
	heard = mach_msg(&note.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			 sizeof note, notify, 200, MACH_PORT_NULL);

	if (sent != MACH_MSG_SUCCESS)
		printf("act_test: [35] the send answered 0x%x — WRONG\n",
		       (int) sent);
	else if (full == KERN_SUCCESS)
		printf("act_test: [35] %u allocations did not fill the address "
		       "space, a page was still free — WRONG\n", filled);
	else if ((mr & ~MACH_MSG_MASK) != MACH_RCV_BODY_ERROR
		 || (mr & MACH_MSG_VM_SPACE) == 0)
		printf("act_test: [35] a receive whose port array had no room "
		       "answered 0x%x, not MACH_RCV_BODY_ERROR with "
		       "MACH_MSG_VM_SPACE — WRONG (#843)\n", (int) mr);
	else if (heard == MACH_MSG_SUCCESS)
		printf("act_test: [35] P heard \"no senders\" (id %d) while this "
		       "task holds %u send right%s to it: the right delivered "
		       "was released again with the array — WRONG (#843)\n",
		       note.h.msgh_id, (unsigned) refs, refs == 1 ? "" : "s");
	else if (refs != 1)
		printf("act_test: [35] P's delivered send right is held %u "
		       "times, not once — WRONG (#843)\n", (unsigned) refs);
	else {
		printf("act_test: [35] with the address space full (%u "
		       "allocations), the port array failed alone, 0x%x, and "
		       "the right delivered before it stayed, held once and "
		       "with no \"no senders\" (#843)\n", filled, (int) mr);
		ok = 1;
	}

	(void) mach_port_destroy(mach_task_self(), dest);
	(void) mach_port_destroy(mach_task_self(), p);
	(void) mach_port_destroy(mach_task_self(), q);
	(void) mach_port_destroy(mach_task_self(), notify);
	return ok;
}

/*
 * Arm thirty-six (#810): a vm_write() of a small physical copy to an address
 * this task does not have is refused, and its copy is freed once.
 *
 * A small out-of-line region sent with MACH_MSG_PHYSICAL_COPY becomes a
 * kernel-buffer copy, and vm_write() hands it to
 * vm_map_copyout_kernel_buffer(), whose copyout fails on an address nothing
 * maps -- and which freed the buffer all the same, before the destruction of
 * the failed request freed it again.  The library's vm_write() takes a trap
 * and sends a virtual copy, so the request is built here by hand, to this
 * task's own port.
 *
 * 🔴 Sized as MIG sizes it, to the end of its last field: the server compares
 * msgh_size with 68, and sizeof the struct is 72 with its padding.  Sized 72 it
 * was refused with MIG_BAD_ARGUMENTS before vm_write() ran -- an error in the
 * reply, all this arm asked for, with the double free put back as without it:
 * the ablation was caught 0 times in 4 (02/11).  The reply must be the
 * copyout's own KERN_INVALID_ADDRESS, which only that routine gives here.
 *
 * 🔴 Then one message of A36_COPIES physical copies of that size, each with
 * bytes of its own, received and read back.  The copies' buffers come from one
 * kalloc zone through a per-processor magazine, last in first out and fifteen
 * deep, and a free into a full magazine goes to the zone's list instead
 * (kern/zalloc.c).  The element freed twice is handed out twice: by the next
 * two allocations when the magazine had room for both frees, or else once now
 * and once when the magazine is refilled from the zone, within thirty more.
 * Two copies asked for one at a time, as this arm first did, saw it in no boot
 * of 8 -- the kernel fell later, on an assertion about a port, or not at all.
 * Thirty-two in one copyin, back to back, take both.  A36_ROUNDS times.
 */
#define	A36_BYTES	64
#define	A36_COPIES	32
#define	A36_NOWHERE	((vm_address_t) 0x0000700000000000ULL)	/* no arm maps it */
#define	A36_VM_WRITE	2027	/* vm_write, mach.defs */
#define	A36_ROUNDS	16

union arm36_msg {
	struct {
		mach_msg_header_t		head;
		mach_msg_body_t			body;
		mach_msg_ool_descriptor_t	data;
		NDR_record_t			ndr;
		vm_address_t			address;
		mach_msg_type_number_t		count;
	}	in;
	struct {
		mach_msg_header_t	head;
		NDR_record_t		ndr;
		kern_return_t		ret;
	}	out;
	char	room[256];
};

struct arm36_many {
	mach_msg_header_t		head;
	mach_msg_body_t			body;
	mach_msg_ool_descriptor_t	data[A36_COPIES];
};

static unsigned char	arm36_bytes[A36_COPIES][A36_BYTES];

/* One message of A36_COPIES physical copies; copy j holds the byte 0x40 + j. */
static mach_msg_return_t
arm36_send_many(mach_port_t port)
{
	struct arm36_many	c;
	unsigned		i, j;

	for (j = 0; j < A36_COPIES; j++)
		for (i = 0; i < A36_BYTES; i++)
			arm36_bytes[j][i] = (unsigned char) (0x40 + j);
	for (i = 0; i < sizeof c; i++)
		((unsigned char *) &c)[i] = 0;
	c.head.msgh_bits = MACH_MSGH_BITS_COMPLEX
			   | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	c.head.msgh_size = sizeof c;
	c.head.msgh_remote_port = port;
	c.head.msgh_local_port = MACH_PORT_NULL;
	c.head.msgh_id = 36;
	c.body.msgh_descriptor_count = A36_COPIES;
	for (j = 0; j < A36_COPIES; j++) {
		c.data[j].address = arm36_bytes[j];
		c.data[j].size = A36_BYTES;
		c.data[j].deallocate = FALSE;
		c.data[j].copy = MACH_MSG_PHYSICAL_COPY;
		c.data[j].type = MACH_MSG_OOL_DESCRIPTOR;
	}
	return mach_msg(&c.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof c, 0,
			MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

/*
 * The copies back: how many of their bytes are not their own, and in
 * *firstp the first copy that has any.
 */
static int
arm36_receive_many(mach_port_t port, mach_msg_return_t *mrp, int *firstp)
{
	union {
		struct arm36_many	c;
		unsigned char		room[1024];
	} r;
	int		off = 0;
	unsigned	i, j;

	*firstp = -1;
	*mrp = mach_msg(&r.c.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			sizeof r, port, 1000, MACH_PORT_NULL);
	if (*mrp != MACH_MSG_SUCCESS)
		return -1;
	if (r.c.body.msgh_descriptor_count != A36_COPIES)
		return -1;
	for (j = 0; j < A36_COPIES; j++) {
		unsigned char	*got = (unsigned char *) r.c.data[j].address;
		int		bad = 0;

		for (i = 0; i < A36_BYTES; i++)
			if (got[i] != (unsigned char) (0x40 + j))
				bad++;
		if (bad != 0 && *firstp < 0)
			*firstp = (int) j;
		off += bad;
		(void) vm_deallocate(mach_task_self(), (vm_address_t) got,
				     r.c.data[j].size);
	}
	return off;
}

static int
arm_thirty_six_vm_write_small_physical_copy(void)
{
	union arm36_msg		m;
	static unsigned char	src[A36_BYTES];
	mach_port_t		reply, port;
	mach_msg_return_t	mr = MACH_MSG_SUCCESS, sent = MACH_MSG_SUCCESS;
	mach_msg_return_t	got = MACH_MSG_SUCCESS;
	kern_return_t		ret = KERN_INVALID_ADDRESS;
	int			off = 0, first = -1;
	unsigned		i, round;

	reply = arm_own_port(36);
	port = arm_own_port(36);
	if (reply == MACH_PORT_NULL || port == MACH_PORT_NULL)
		return 0;

	for (i = 0; i < A36_BYTES; i++)
		src[i] = 0x36;
	for (round = 0; round < A36_ROUNDS; round++) {
		for (i = 0; i < sizeof m; i++)
			((unsigned char *) &m)[i] = 0;
		m.in.head.msgh_bits = MACH_MSGH_BITS_COMPLEX
				      | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
						       MACH_MSG_TYPE_MAKE_SEND_ONCE);
		m.in.head.msgh_size = __builtin_offsetof(union arm36_msg, in.count)
				      + sizeof m.in.count;
		m.in.head.msgh_remote_port = mach_task_self();
		m.in.head.msgh_local_port = reply;
		m.in.head.msgh_id = A36_VM_WRITE;
		m.in.body.msgh_descriptor_count = 1;
		m.in.data.address = src;
		m.in.data.size = A36_BYTES;
		m.in.data.deallocate = FALSE;
		m.in.data.copy = MACH_MSG_PHYSICAL_COPY;
		m.in.data.type = MACH_MSG_OOL_DESCRIPTOR;
		m.in.ndr = NDR_record;
		m.in.address = A36_NOWHERE;
		m.in.count = A36_BYTES;

		mr = mach_msg(&m.in.head,
			      MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
			      m.in.head.msgh_size, sizeof m, reply, 5000,
			      MACH_PORT_NULL);
		ret = mr == MACH_MSG_SUCCESS ? m.out.ret : KERN_FAILURE;

		sent = arm36_send_many(port);
		off = sent == MACH_MSG_SUCCESS
		      ? arm36_receive_many(port, &got, &first) : -1;

		if (mr != MACH_MSG_SUCCESS || ret != KERN_INVALID_ADDRESS
		    || sent != MACH_MSG_SUCCESS || got != MACH_MSG_SUCCESS
		    || off != 0)
			break;
	}

	(void) mach_port_destroy(mach_task_self(), port);
	(void) mach_port_destroy(mach_task_self(), reply);

	if (mr != MACH_MSG_SUCCESS || ret != KERN_INVALID_ADDRESS) {
		printf("act_test: [36] round %u: a vm_write of a %d-byte physical "
		       "copy to 0x%lx answered 0x%x, its reply 0x%x — WRONG, "
		       "expected the copyout's KERN_INVALID_ADDRESS in the "
		       "reply (#810)\n", round + 1, A36_BYTES,
		       (unsigned long) A36_NOWHERE, (int) mr, (int) ret);
		return 0;
	}
	if (round < A36_ROUNDS) {
		printf("act_test: [36] round %u: after a refused vm_write, %d "
		       "physical copies of %d bytes in one message came back with "
		       "%d bytes not their own, the first at copy %d (send 0x%x, "
		       "receive 0x%x) — WRONG: one kalloc buffer handed out twice "
		       "(#810)\n", round + 1, A36_COPIES, A36_BYTES, off, first,
		       (int) sent, (int) got);
		return 0;
	}

	printf("act_test: [36] %u vm_writes of a %d-byte physical copy to 0x%lx "
	       "were each refused with KERN_INVALID_ADDRESS, and the %d copies of "
	       "that size sent after each in one message came back with their "
	       "own bytes (#810)\n", A36_ROUNDS, A36_BYTES,
	       (unsigned long) A36_NOWHERE, A36_COPIES);
	return 1;
}

/*
 * Arm thirty-seven (#812): a snapshot taken of memory never touched stays as
 * it was taken, however the memory is then read and written.
 *
 * vm_object_copy_delayed() write-protects only the pages resident when the
 * copy is taken.  A page first touched afterwards by a read was zero-filled
 * by vm_fault()'s fast path and mapped writable, so the write after it went
 * straight into the source -- where the copy reads it, through its shadow.
 * Here three snapshots are taken of a range never touched: vm_read(), vm_copy()
 * to a second range, and an out-of-line send to a port of this task not yet
 * received.  Then the range is read, so the fast path fills its pages, and
 * written.  All three snapshots must still read zero.
 *
 * 🔴 The range is mapped a second time first, with vm_remap() and no copy.  A
 * range just allocated has no object, and an anonymous object copies
 * symmetrically -- shadows and needs_copy, no object->copy -- so its snapshots
 * never reached the branch the fix is in: the ablation was caught 0 times in
 * 4 (02/11).  A second mapping of the same object makes it copy-delay
 * (vm_remap_extract(), as a shared fork does), and creates the object without
 * touching a page of it; each snapshot is then a delayed copy, and the read
 * after them is a zero fill in an object that has a copy.
 */
#define	A37_PAGES	2

/* How many bytes of [p, p + len) are not zero. */
static unsigned
a37_not_zero(const volatile unsigned char *p, vm_size_t len)
{
	unsigned	n = 0;
	vm_size_t	i;

	for (i = 0; i < len; i++)
		if (p[i] != 0)
			n++;
	return n;
}

static int
arm_thirty_seven_snapshot_of_untouched_memory(void)
{
	struct {
		mach_msg_header_t		head;
		mach_msg_body_t			body;
		mach_msg_ool_descriptor_t	data;
	} s;
	union {
		struct {
			mach_msg_header_t		head;
			mach_msg_body_t			body;
			mach_msg_ool_descriptor_t	data;
		} m;
		unsigned char	room[256];
	} r;
	vm_size_t		len = A37_PAGES * vm_page_size;
	vm_address_t		src = 0, dst = 0, alias = 0;
	vm_offset_t		rd = 0;
	mach_msg_type_number_t	rdcnt = 0;
	vm_prot_t		cur, max;
	kern_return_t		kr1, kr2, kr3;
	mach_msg_return_t	sent, got = MACH_RCV_TIMED_OUT;
	volatile unsigned char	*p;
	unsigned		bad_read = 0, bad_copy = 0, bad_msg = 0;
	unsigned		i, sum = 0;
	mach_port_t		port;

	port = arm_own_port(37);
	if (port == MACH_PORT_NULL)
		return 0;
	kr1 = vm_allocate(mach_task_self(), &src, len, TRUE);
	kr2 = vm_allocate(mach_task_self(), &dst, len, TRUE);
	kr3 = kr1 == KERN_SUCCESS
	      ? vm_remap(mach_task_self(), &alias, len, 0, TRUE, mach_task_self(),
			 src, FALSE, &cur, &max, VM_INHERIT_NONE)
	      : KERN_FAILURE;
	if (kr1 != KERN_SUCCESS || kr2 != KERN_SUCCESS || kr3 != KERN_SUCCESS) {
		printf("act_test: [37] vm_allocate answered %d and %d, the second "
		       "mapping %d — WRONG\n", kr1, kr2, kr3);
		(void) mach_port_destroy(mach_task_self(), port);
		return 0;
	}

	/* Three snapshots of a range nothing has touched. */
	kr1 = vm_read(mach_task_self(), src, len, &rd, &rdcnt);
	kr2 = vm_copy(mach_task_self(), src, len, dst);
	for (i = 0; i < sizeof s; i++)
		((unsigned char *) &s)[i] = 0;
	s.head.msgh_bits = MACH_MSGH_BITS_COMPLEX
			   | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	s.head.msgh_size = sizeof s;
	s.head.msgh_remote_port = port;
	s.head.msgh_local_port = MACH_PORT_NULL;
	s.head.msgh_id = 37;
	s.body.msgh_descriptor_count = 1;
	s.data.address = (void *) src;
	s.data.size = len;
	s.data.deallocate = FALSE;
	s.data.copy = MACH_MSG_VIRTUAL_COPY;
	s.data.type = MACH_MSG_OOL_DESCRIPTOR;
	sent = mach_msg(&s.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof s, 0,
			MACH_PORT_NULL, 0, MACH_PORT_NULL);

	/* Read first, so the fast path fills the pages; then write them. */
	p = (volatile unsigned char *) src;
	for (i = 0; i < A37_PAGES; i++)
		sum += p[i * vm_page_size];
	for (i = 0; i < len; i++)
		p[i] = 0x37;

	if (kr1 == KERN_SUCCESS)
		bad_read = a37_not_zero((const volatile unsigned char *) rd,
					rdcnt);
	if (kr2 == KERN_SUCCESS)
		bad_copy = a37_not_zero((const volatile unsigned char *) dst,
					len);
	if (sent == MACH_MSG_SUCCESS) {
		got = mach_msg(&r.m.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			       sizeof r, port, 1000, MACH_PORT_NULL);
		if (got == MACH_MSG_SUCCESS) {
			bad_msg = a37_not_zero(
			    (const volatile unsigned char *) r.m.data.address,
			    r.m.data.size);
			(void) vm_deallocate(mach_task_self(),
					     (vm_address_t) r.m.data.address,
					     r.m.data.size);
		}
	}

	if (kr1 == KERN_SUCCESS)
		(void) vm_deallocate(mach_task_self(), rd, rdcnt);
	(void) vm_deallocate(mach_task_self(), src, len);
	(void) vm_deallocate(mach_task_self(), alias, len);
	(void) vm_deallocate(mach_task_self(), dst, len);
	(void) mach_port_destroy(mach_task_self(), port);

	if (kr1 != KERN_SUCCESS || kr2 != KERN_SUCCESS
	    || sent != MACH_MSG_SUCCESS || got != MACH_MSG_SUCCESS) {
		printf("act_test: [37] the snapshots could not all be taken: "
		       "vm_read %d, vm_copy %d, send 0x%x, receive 0x%x "
		       "(sum %u) — WRONG\n", kr1, kr2, (int) sent, (int) got,
		       sum);
		return 0;
	}
	if (bad_read != 0 || bad_copy != 0 || bad_msg != 0) {
		printf("act_test: [37] after a read and a write of %lu bytes "
		       "never touched before, the snapshots taken earlier changed: "
		       "%u bytes of vm_read's, %u of vm_copy's, %u of the "
		       "out-of-line message's — WRONG (#812)\n",
		       (unsigned long) len, bad_read, bad_copy, bad_msg);
		return 0;
	}

	printf("act_test: [37] snapshots of %lu bytes never touched -- vm_read, "
	       "vm_copy and an out-of-line send -- read zero after the range "
	       "was read and then written (sum %u) (#812)\n",
	       (unsigned long) len, sum);
	return 1;
}

/*
 * Arm thirty-eight (#813): task_wire() is refused without the privileged host
 * port.
 *
 * task_wire() took the task's own port alone and set its map to wire every
 * entry it would ever create, with no limit anywhere: any task could wire all
 * it allocated, and drain the free pool of every task in the system.  It now
 * takes the privileged host port, as vm_wire() does.  Here it is asked on the
 * host's ordinary port and must answer KERN_INVALID_HOST.  A kernel that does
 * not ask sets the flag, and the arm clears it again at once, so the rest of
 * this program does not run with every allocation wired.
 */
static int
arm_thirty_eight_task_wire_unprivileged(void)
{
	mach_port_t	host = mach_host_self();
	kern_return_t	kr;

	kr = task_wire(host, mach_task_self(), TRUE);
	if (kr == KERN_SUCCESS)
		(void) task_wire(host, mach_task_self(), FALSE);
	(void) mach_port_deallocate(mach_task_self(), host);

	if (kr != KERN_INVALID_HOST) {
		printf("act_test: [38] task_wire on the host's ordinary port "
		       "answered %d, not KERN_INVALID_HOST (%d) — WRONG (#813)\n",
		       kr, KERN_INVALID_HOST);
		return 0;
	}

	printf("act_test: [38] task_wire on the host's ordinary port was "
	       "refused with KERN_INVALID_HOST, %d (#813)\n", kr);
	return 1;
}

/* A thread thread_create_running() starts needs somewhere to run; it spins
 * here until the trap that created it terminates it, so no fault reaches
 * act_test's exception port (#756).  It runs in act_test's own task, where
 * this code is mapped. */
static void
arm_sixteen_spin(void)
{
	for (;;)
		__asm__ __volatile__("pause");
}

/*
 * What one name of this task's space is, for [16]'s WRONG (#935): its rights
 * and, for a send right, whether it names a thread or a task.  The campaigns of
 * 0a30077e and 36617991 said "1 name(s) left behind" a hundred times and never
 * which.  Called only after the second count, so nothing here is counted.
 */
static void
arm_sixteen_say_name(const char *how, mach_port_t name, mach_port_type_t type)
{
	mach_port_t		me = mach_task_self();
	mach_port_urefs_t	refs = 0;

	if (type & MACH_PORT_TYPE_RECEIVE) {
		mach_port_status_t	st;
		mach_msg_type_number_t	n = MACH_PORT_RECEIVE_STATUS_COUNT;

		if (mach_port_get_attributes(me, name, MACH_PORT_RECEIVE_STATUS,
					     (mach_port_info_t) &st, &n)
		    == KERN_SUCCESS)
			printf("act_test: [16]   %s 0x%x, type 0x%x: a receive "
			       "right, %u queued, seqno %u, send rights %s, %u "
			       "send-once\n", how, name, type, st.mps_msgcount,
			       st.mps_seqno, st.mps_srights ? "out" : "none",
			       st.mps_sorights);
		else
			printf("act_test: [16]   %s 0x%x, type 0x%x: a receive "
			       "right whose status could not be read\n", how,
			       name, type);
	} else if (type & MACH_PORT_TYPE_SEND) {
		thread_basic_info_data_t	tb;
		task_basic_info_data_t		kb;
		mach_msg_type_number_t		tn = THREAD_BASIC_INFO_COUNT;
		mach_msg_type_number_t		kn = TASK_BASIC_INFO_COUNT;

		(void) mach_port_get_refs(me, name, MACH_PORT_RIGHT_SEND, &refs);
		if (thread_info(name, THREAD_BASIC_INFO, (thread_info_t) &tb,
				&tn) == KERN_SUCCESS)
			printf("act_test: [16]   %s 0x%x, type 0x%x: a send right "
			       "(%u urefs) to a thread, run state %d, suspend "
			       "count %d\n", how, name, type, refs, tb.run_state,
			       tb.suspend_count);
		else if (task_info(name, TASK_BASIC_INFO, (task_info_t) &kb,
				   &kn) == KERN_SUCCESS)
			printf("act_test: [16]   %s 0x%x, type 0x%x: a send right "
			       "(%u urefs) to a task, suspend count %d\n", how,
			       name, type, refs, kb.suspend_count);
		else
			printf("act_test: [16]   %s 0x%x, type 0x%x: a send right "
			       "(%u urefs) to neither a live thread nor a live "
			       "task\n", how, name, type, refs);
	} else if (type & MACH_PORT_TYPE_DEAD_NAME) {
		(void) mach_port_get_refs(me, name, MACH_PORT_RIGHT_DEAD_NAME,
					  &refs);
		printf("act_test: [16]   %s 0x%x, type 0x%x: a dead name "
		       "(%u urefs)\n", how, name, type, refs);
	} else
		printf("act_test: [16]   %s 0x%x, type 0x%x\n", how, name, type);
}

/* Every name that came, went or changed between two counts of the space. */
static void
arm_sixteen_say_difference(mach_port_array_t bn, mach_port_type_array_t bt,
			   mach_msg_type_number_t bc, mach_port_array_t an,
			   mach_port_type_array_t at, mach_msg_type_number_t ac)
{
	mach_msg_type_number_t	i, j;

	for (i = 0; i < ac; i++) {
		for (j = 0; j < bc && bn[j] != an[i]; j++)
			continue;
		if (j == bc)
			arm_sixteen_say_name("came:", an[i], at[i]);
		else if (bt[j] != at[i])
			arm_sixteen_say_name("changed:", an[i], at[i]);
	}
	for (j = 0; j < bc; j++) {
		for (i = 0; i < ac && an[i] != bn[j]; i++)
			continue;
		if (i == ac)
			printf("act_test: [16]   went: 0x%x, type 0x%x\n", bn[j],
			       bt[j]);
	}
}

/*
 * ── [16] A creation whose name cannot be copied out leaves no name behind ──
 *
 * syscall_thread_create(), syscall_thread_create_running() and
 * syscall_task_create() each put a send right in the caller's space and then
 * copy out its name.  Told to write the name at a page the caller cannot write,
 * the copyout fails: the object is torn down, and #662 adds the step that takes
 * the right back out too, so no name is left under a name the caller was never
 * told.  The arm counts the space's names with mach_port_names() before and
 * after; equal means nothing leaked.  The #662 ablation takes the step out, and
 * the count rises.  (act_test is x86-64 only; the same four traps carry the
 * same fix on i386.)
 *
 * #756: thread_create_running() is given a real x86-64 state -- rip at the spin
 * above, on a stack of its own -- so it creates the thread and reaches its own
 * copyout.  An earlier version passed a zero-length state, which was refused
 * with KERN_INVALID_ARGUMENT before it created, leaving that trap's fix
 * exercised only by the ablation.
 *
 * #1045: a name that came between the two counts and is gone 3 s on was not
 * the traps': a right they leave stays.  It was another thread's, passing
 * through -- libpthreads' orphan check is one: a joinable thread that has
 * exited and is not joined asks task_threads() every 2 s (#513), which hands
 * this space a send right for each of the task's threads and gives them back.
 * Then the arm counts again, A16_TRIES times in all, and a count that never
 * settles is NOT ASKED; WRONG is said only of names that stay.  The state for
 * thread_create_running is built once, before the first count.
 */
#define	ARM16_NOT_ASKED	(-1)
#define	A16_TRIES	3
#define	A16_SAME	0	/* the count after the traps was the one before */
#define	A16_STAYED	1	/* a name that came was there 3 s on */
#define	A16_PASSED	2	/* the names that came were gone 3 s on */
#define	A16_BROKEN	3	/* a count was refused, and said so */

/* A list of this space's names, from mach_port_names(). */
struct a16_list {
	mach_port_array_t	names;
	mach_port_type_array_t	types;
	mach_msg_type_number_t	n, nt;
};

static kern_return_t
a16_list_take(struct a16_list *l)
{
	l->names = 0;
	l->types = 0;
	l->n = l->nt = 0;
	return mach_port_names(mach_task_self(), &l->names, &l->n, &l->types,
			       &l->nt);
}

static void
a16_list_give(struct a16_list *l)
{
	if (l->names != 0)
		(void) vm_deallocate(mach_task_self(), (vm_address_t) l->names,
				     l->n * sizeof(*l->names));
	if (l->types != 0)
		(void) vm_deallocate(mach_task_self(), (vm_address_t) l->types,
				     l->nt * sizeof(*l->types));
	l->names = 0;
	l->types = 0;
}

static int
a16_has(const struct a16_list *l, mach_port_t name)
{
	mach_msg_type_number_t	i;

	for (i = 0; i < l->n; i++)
		if (l->names[i] == name)
			return 1;
	return 0;
}

/* Whether a name not in `before' but in `after' is in `later' too. */
static int
a16_came_stayed(const struct a16_list *before, const struct a16_list *after,
		const struct a16_list *later)
{
	mach_msg_type_number_t	i;

	for (i = 0; i < after->n; i++)
		if (!a16_has(before, after->names[i])
		    && a16_has(later, after->names[i]))
			return 1;
	return 0;
}

/*
 * This task's threads, by task_threads(), whose rights go back at once; -1 if
 * refused.  Asked outside the counts: it hands the space a name for each.
 */
static int
a16_threads(void)
{
	thread_act_array_t	list = 0;
	mach_msg_type_number_t	n = 0, i;

	if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS)
		return -1;
	for (i = 0; i < n; i++)
		(void) mach_port_deallocate(mach_task_self(), list[i]);
	(void) vm_deallocate(mach_task_self(), (vm_address_t) list,
			     n * sizeof(*list));
	return (int) n;
}

/* One count of the space across the three traps; A16_* says what it read. */
static int
arm_sixteen_try(int try, vm_address_t ro, int stated,
		struct x86_64_thread_state *rstate, mach_msg_type_number_t rcount,
		int *before_out, kern_return_t codes[3])
{
	mach_port_t		me = mach_task_self();
	struct a16_list		b, a, l;
	int			before, after, threads_b, threads_a, stayed;
	kern_return_t		kr;

	threads_b = a16_threads();
	kr = a16_list_take(&b);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [16] mach_port_names before (%d) — WRONG\n",
		       kr);
		return A16_BROKEN;
	}
	before = (int) b.n;	/* the list is kept, to say what changed */

	codes[0] = syscall_thread_create(me, (mach_port_t *) ro);
	codes[1] = stated
	    ? syscall_thread_create_running(me, x86_64_THREAD_STATE,
					    (natural_t *) rstate, rcount,
					    (mach_port_t *) ro)
	    : KERN_FAILURE;
	codes[2] = syscall_task_create(me, 0, 0, FALSE, (mach_port_t *) ro);

	kr = a16_list_take(&a);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [16] mach_port_names after (%d) — WRONG\n",
		       kr);
		a16_list_give(&b);
		return A16_BROKEN;
	}
	after = (int) a.n;
	*before_out = before;
	if (after == before) {
		a16_list_give(&a);
		a16_list_give(&b);
		return A16_SAME;
	}

	/*
	 * #935: which names, and whether they stay.  #1045: and this task's
	 * threads around the counts, read after them.
	 */
	threads_a = a16_threads();
	printf("act_test: [16] count %d of %d: %d name(s) came after creations "
	       "whose name could not be copied out (%d -> %d); this task had %d "
	       "thread(s) before the count and %d after it (#1045)\n", try,
	       A16_TRIES, after - before, before, after, threads_b, threads_a);
	arm_sixteen_say_difference(b.names, b.types, b.n, a.names, a.types, a.n);
	nap(3000);
	kr = a16_list_take(&l);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [16] mach_port_names 3 s later (%d) — WRONG\n",
		       kr);
		a16_list_give(&a);
		a16_list_give(&b);
		return A16_BROKEN;
	}
	stayed = a16_came_stayed(&b, &a, &l);
	printf("act_test: [16]   3 s later the space holds %u names (%d before "
	       "the traps, %d after)%s\n", l.n, before, after,
	       stayed ? "" : ", none of those that came");
	a16_list_give(&l);
	a16_list_give(&a);
	a16_list_give(&b);
	if (!stayed)
		return A16_PASSED;
	printf("act_test: [16] %d name(s) left behind after creations whose name "
	       "could not be copied out (%d -> %d): a right the caller was never "
	       "told and cannot release — WRONG (#662)\n", after - before,
	       before, after);
	return A16_STAYED;
}

static int
arm_sixteen_name_not_copied_out(void)
{
	mach_port_t			me = mach_task_self();
	vm_address_t			ro = 0, stack = 0;
	struct x86_64_thread_state	rstate;
	mach_msg_type_number_t		rcount = x86_64_THREAD_STATE_COUNT;
	mach_port_t			tmp = MACH_PORT_NULL;
	int				before = 0, try, got = A16_BROKEN;
	kern_return_t			kr, codes[3] = { 0, 0, 0 };

	/* A page the traps cannot write, so each copyout of the name fails. */
	kr = vm_allocate(me, &ro, vm_page_size, TRUE);
	if (kr == KERN_SUCCESS)
		kr = vm_protect(me, ro, vm_page_size, FALSE, VM_PROT_NONE);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [16] no unwritable page for the OUT name "
		       "(%d) — WRONG\n", kr);
		return 0;
	}

	/*
	 * #756: a valid x86-64 state for thread_create_running, so it creates
	 * the thread and reaches its copyout.  A fresh stopped thread gives a
	 * valid baseline (its cs, ss and rflags); rip goes to the spin and rsp
	 * to a stack of its own, eight below a 16-byte boundary as a call leaves
	 * it.  If the state cannot be built the arm still tests the other two.
	 * #1045: built once, before the first count, and not between them.
	 */
	kr = thread_create(me, &tmp);
	if (kr == KERN_SUCCESS)
		kr = thread_get_state(tmp, x86_64_THREAD_STATE,
				      (thread_state_t) &rstate, &rcount);
	if (tmp != MACH_PORT_NULL) {
		(void) thread_terminate(tmp);
		(void) mach_port_deallocate(me, tmp);
	}
	if (kr == KERN_SUCCESS)
		kr = vm_allocate(me, &stack, vm_page_size * 4, TRUE);
	if (kr == KERN_SUCCESS) {
		rstate.rip = (uint64_t) (uintptr_t) arm_sixteen_spin;
		rstate.rsp = (uint64_t) (stack + vm_page_size * 4 - 8);
	}

	for (try = 1; try <= A16_TRIES; try++) {
		got = arm_sixteen_try(try, ro, kr == KERN_SUCCESS, &rstate,
				      rcount, &before, codes);
		if (got != A16_PASSED)
			break;
	}
	(void) vm_protect(me, ro, vm_page_size, FALSE,
			  VM_PROT_READ | VM_PROT_WRITE);
	(void) vm_deallocate(me, ro, vm_page_size);

	switch (got) {
	case A16_SAME:
		printf("act_test: [16] a creation whose name could not be "
		       "copied out left no name behind: %d names before and "
		       "after, trap codes 0x%x/0x%x/0x%x%s (#662)\n", before,
		       codes[0], codes[1], codes[2],
		       try > 1 ? ", in a count after names passed through"
		       : "");
		return 1;
	case A16_PASSED:
		printf("act_test: [16] NOT ASKED — in each of %d counts names "
		       "came and were gone 3 s on: another thread's, passing "
		       "through, and the count never settled (#1045)\n",
		       A16_TRIES);
		return ARM16_NOT_ASKED;
	default:		/* A16_STAYED, A16_BROKEN: said */
		return 0;
	}
}

/*
 * ── [15] A kernel-loaded task is refused without the privileged host port ──
 *
 * syscall_kernel_task_create() (the trap) and kernel_task_create() (its RPC
 * twin, the MIG stub libmach links) each make a task in the kernel's own
 * address space.  #752 gave them an authority: the privileged host port.
 * Called without it -- MACH_PORT_NULL here -- both must refuse, and refuse the
 * same way (#548), or a task holding only its own task port could put a thread
 * into the kernel's address space.  This test is x86-64 only, where the answer
 * is KERN_NOT_SUPPORTED, the machine having no kernel-loaded task at all (#453);
 * the same shared check answers KERN_NO_ACCESS on i386, which the i386 suite
 * exercises by booting (bootstrap still loads a collocated server with the
 * privileged port it holds).
 *
 * Were the refusal taken out (the ablation), the task would be created and the
 * thread this arm then makes in it would reach pcb_user_to_kernel(), which on
 * x86-64 stops the machine (#453).  On the fixed tree that line is never run.
 */
static int
arm_fifteen_kernel_task_needs_privilege(void)
{
	mach_port_t		me = mach_task_self();
	mach_port_t		kt_trap = MACH_PORT_NULL, kt_rpc = MACH_PORT_NULL;
	const kern_return_t	want = KERN_NOT_SUPPORTED;	/* x86-64 (#453) */
	kern_return_t		kr_trap, kr_rpc;

	kr_trap = syscall_kernel_task_create(me, MACH_PORT_NULL, 0, 0, &kt_trap);
	kr_rpc = kernel_task_create(me, MACH_PORT_NULL, 0, 0, &kt_rpc);

	if (kr_trap == KERN_SUCCESS || kr_rpc == KERN_SUCCESS) {
		mach_port_t	kt = (kr_trap == KERN_SUCCESS) ? kt_trap : kt_rpc;
		mach_port_t	th = MACH_PORT_NULL;

		printf("act_test: [15] a kernel-loaded task was created without "
		       "the privileged host port — making a thread in it to "
		       "show the cost (#752/#453)\n");
		(void) thread_create(kt, &th);
		printf("act_test: [15] a kernel-loaded task was created without "
		       "privilege, and a thread in it did not stop the machine "
		       "— WRONG\n");
		if (th != MACH_PORT_NULL) {
			(void) thread_terminate(th);
			(void) mach_port_deallocate(me, th);
		}
		(void) task_terminate(kt);
		return 0;
	}

	if (kr_trap != kr_rpc) {
		printf("act_test: [15] the trap answered 0x%x and the RPC 0x%x "
		       "— the two paths must agree (#548/#752) — WRONG\n",
		       kr_trap, kr_rpc);
		return 0;
	}

	if (kr_trap != want) {
		printf("act_test: [15] refused with 0x%x, wanted 0x%x "
		       "(KERN_NOT_SUPPORTED, x86-64 has no kernel-loaded task) "
		       "— WRONG\n", kr_trap, want);
		return 0;
	}

	printf("act_test: [15] a kernel-loaded task is refused without the "
	       "privileged host port: the trap and the RPC both answered 0x%x "
	       "(#752)\n", kr_trap);
	return 1;
}

/* ----------------------------------------------------------------
 * Arms seventeen and eighteen: a return to ring 3 that IRETQ would refuse
 * (#780)
 * ----------------------------------------------------------------
 *
 * Arm six asks the syscall return, which since #518 refuses a non-canonical
 * rip before SYSRET can fault on it.  The other two ways back to ring 3 are
 * IRETQs -- the tail every thread return shares, and trap_common's -- and
 * nothing asked them the same question.  An IRETQ to a non-canonical rip is a
 * general protection fault at CPL 0, and since #770 it is taken with %rsp in
 * the thread's pcb: the fault's frame and the C that reports it went over the
 * pcb and the zone around it.  Before #770 it halted the machine.
 *
 * Arm seventeen asks the thread-return tail.  A thread created and given a
 * non-canonical rip before it ever ran starts through thread_bootstrap_return,
 * and its handler then answers "resume" without moving rip, a hundred times:
 * the thread comes back through thread_exception_return a hundred times.  The
 * tails start again at the top of the kernel stack, so a round costs nothing;
 * without that, each round would sit below the last until the stack ran out.
 *
 * Arm eighteen asks trap_common's: a thread spinning in ring 3 is suspended --
 * inside an interrupt, the only way into the kernel it has -- given a
 * non-canonical rip, and resumed.
 *
 * 🔴 UNDER KVM, NOT TCG.  TCG does not raise the #GP an IRETQ owes a
 * non-canonical target (#518, #516): there the iretq goes through and the
 * fetch after it faults in ring 3, so both arms pass under TCG with or without
 * the fix.  What makes them mean something is KVM, and an ablation per arm
 * that turns it red there.
 *
 * 🔥 Each announces what it is about to do before doing it, for arm six's
 * reason: on a kernel without the fix the machine stops at the iretq, and the
 * last line printed has to say what was being done.
 */
/* Arms seventeen and eighteen's state: declared with arm six's, above. */

/*
 * One exception message, waited for four seconds at most and answered -- with
 * a bound for arm six's reason: a kernel that delivers nothing must not take
 * the summary of the arms before it down with it.
 */
static kern_return_t
arm_780_serve_one(void)
{
	union {
		mach_msg_header_t	h;
		char			room[4096];
	} req, rep;
	kern_return_t	kr;

	kr = mach_msg(&req.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof req,
		      exc_port, 4000, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS)
		return kr;
	(void) exc_server(&req.h, &rep.h);
	if (rep.h.msgh_remote_port != MACH_PORT_NULL)
		(void) mach_msg(&rep.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
				rep.h.msgh_size, 0, MACH_PORT_NULL, 1000,
				MACH_PORT_NULL);
	return KERN_SUCCESS;
}

static int
arm_780_watch_bad_instruction(const char *tag)
{
	kern_return_t	kr;

	if (exc_port == MACH_PORT_NULL) {
		printf("act_test: %s no exception port — arm one did not get "
		       "far enough for this arm to mean anything — WRONG\n", tag);
		return 0;
	}
	kr = task_set_exception_ports(mach_task_self(),
				      EXC_MASK_BAD_INSTRUCTION, exc_port,
				      EXCEPTION_DEFAULT, THREAD_STATE_NONE);
	if (kr != KERN_SUCCESS) {
		printf("act_test: %s task_set_exception_ports failed (%d)"
		       " — WRONG\n", tag, kr);
		return 0;
	}
	return 1;
}

static int
arm_seventeen_start_at_a_noncanonical_rip(void)
{
	struct x86_64_thread_state	state;
	thread_act_t			t;
	vm_address_t			stack = 0;
	kern_return_t			kr;
	unsigned int			i;
	int				round;
	char				vendor[13];

	if (!arm_780_watch_bad_instruction("[17]"))
		return 0;

	kr = vm_allocate(mach_task_self(), &stack, vm_page_size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [17] no page for a stack (%d) — WRONG\n", kr);
		return 0;
	}
	kr = thread_create(mach_task_self(), &t);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [17] thread_create answered %d — WRONG\n", kr);
		return 0;
	}

	/*
	 * A whole state, written before the thread has ever run: zero, a stack
	 * of its own, and the address.  cs and ss are not ours to choose -- the
	 * kernel imposes them -- and the flags keep only what ring 3 may set.
	 */
	for (i = 0; i < sizeof state; i++)
		((volatile char *) &state)[i] = 0;
	state.rip = NONCANONICAL;
	state.rsp = stack + vm_page_size - 16;
	state.rflags = 0x202;
	kr = thread_set_state(t, x86_64_THREAD_STATE, (thread_state_t) &state,
			      x86_64_THREAD_STATE_COUNT);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [17] thread_set_state refused a non-canonical "
		       "rip with %d — not this kernel's answer (#780), and the "
		       "return path is left unasked — WRONG\n", kr);
		(void) thread_terminate(t);
		return 0;
	}

	arm_six_armed = 0;		/* arm six's victim is gone */
	arm_seventeen_thread = t;
	arm_seventeen_armed = 1;
	printf("act_test: [17] starting a thread at rip 0x%llx and answering "
	       "\"resume\" %d times; if the machine stops here, that is the "
	       "answer (#780)\n", NONCANONICAL, ARM17_ROUNDS);

	kr = thread_resume(t);
	if (kr != KERN_SUCCESS) {
		arm_seventeen_armed = 0;
		printf("act_test: [17] thread_resume answered %d — WRONG\n", kr);
		(void) thread_terminate(t);
		return 0;
	}

	for (round = 0; round < ARM17_ROUNDS; round++)
		if ((kr = arm_780_serve_one()) != KERN_SUCCESS)
			break;
	arm_seventeen_armed = 0;
	(void) mach_port_deallocate(mach_task_self(), t);
	(void) vm_deallocate(mach_task_self(), stack, vm_page_size);

	if (arm_seventeen_seen != ARM17_ROUNDS) {
		printf("act_test: [17] %d of %d exceptions arrived (the last wait "
		       "answered %d) — WRONG\n", arm_seventeen_seen, ARM17_ROUNDS,
		       kr);
		return 0;
	}
	if (arm_seventeen_others != 0) {
		printf("act_test: [17] %d exceptions named another thread "
		       "— WRONG\n", arm_seventeen_others);
		return 0;
	}
	if (arm_seventeen_exception != EXC_BAD_INSTRUCTION) {
		printf("act_test: [17] the exception was %d, not "
		       "EXC_BAD_INSTRUCTION (%d) — WRONG\n",
		       arm_seventeen_exception, EXC_BAD_INSTRUCTION);
		return 0;
	}

	cpu_vendor(vendor);
	printf("act_test: [17] a thread started at 0x%llx raised "
	       "EXC_BAD_INSTRUCTION code %d against itself %d times, was told to "
	       "resume each time, and the machine is still running to say so "
	       "— cpu %s (#780)\n", NONCANONICAL, arm_seventeen_code,
	       arm_seventeen_seen, vendor);
	return looked_before_iretq("[17]");
}

static void *
the_thread_stopped_in_a_trap(void *arg)
{
	(void) arg;

	arm_eighteen_thread = mach_thread_self();
	while (!arm_eighteen_stop)
		;
	/*
	 * Not reached when the arm works: the thread is terminated at the
	 * exception its poisoned frame raises.  Reached, it ran on past it.
	 */
	arm_eighteen_named_the_victim = -1;
	return NULL;
}

static int
arm_eighteen_stopped_in_a_trap(void)
{
	pthread_t			spinner;
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	kern_return_t			kr;
	int				i;
	unsigned long long		stopped_at;
	char				vendor[13];

	if (!arm_780_watch_bad_instruction("[18]"))
		return 0;

	if (pthread_create(&spinner, NULL, the_thread_stopped_in_a_trap,
			   NULL) != 0) {
		printf("act_test: [18] pthread_create failed — WRONG\n");
		return 0;
	}
	for (i = 0; i < PATIENCE && arm_eighteen_thread == MACH_PORT_NULL; i++)
		(void) nap(100);
	if (arm_eighteen_thread == MACH_PORT_NULL) {
		printf("act_test: [18] the spinner never published its port "
		       "— WRONG\n");
		return 0;
	}
	(void) nap(200);

	/*
	 * ⚠️ Stopped INSIDE ITS LOOP, and asked rather than assumed.  The
	 * spinner made one system call before it began to spin, and a thread
	 * stopped inside one leaves by the tail that arm seventeen's leaves by
	 * (#1198): the arm would pass, and the ablation of trap_common's check
	 * would stay green without saying why.  A rip in this function's own
	 * code means
	 * the thread was stopped where only an interrupt could have stopped it;
	 * anywhere else, it is let go and stopped again.
	 */
	for (i = 0; i < 10; i++) {
		kr = thread_suspend(arm_eighteen_thread);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [18] thread_suspend answered %d "
			       "— WRONG\n", kr);
			return 0;
		}
		count = x86_64_THREAD_STATE_COUNT;
		kr = thread_get_state(arm_eighteen_thread, x86_64_THREAD_STATE,
				      (thread_state_t) &state, &count);
		if (kr == KERN_SUCCESS
		    && state.rip >= (uintptr_t) the_thread_stopped_in_a_trap
		    && state.rip < (uintptr_t) the_thread_stopped_in_a_trap
				   + 0x100)
			break;
		(void) thread_resume(arm_eighteen_thread);
		(void) nap(50);
	}
	if (kr != KERN_SUCCESS || state.cs != 0x2bULL || state.ss != 0x23ULL
	    || i == 10) {
		printf("act_test: [18] thread_get_state answered %d, cs 0x%llx "
		       "ss 0x%llx rip 0x%llx after %d tries — not a ring-3 frame "
		       "inside the spinner's loop to poison — WRONG\n", kr,
		       (unsigned long long) state.cs,
		       (unsigned long long) state.ss,
		       (unsigned long long) state.rip, i);
		arm_eighteen_stop = 1;
		(void) thread_resume(arm_eighteen_thread);
		return 0;
	}
	stopped_at = state.rip;

	state.rip = NONCANONICAL;
	kr = thread_set_state(arm_eighteen_thread, x86_64_THREAD_STATE,
			      (thread_state_t) &state, count);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [18] thread_set_state refused a non-canonical "
		       "rip with %d — WRONG\n", kr);
		arm_eighteen_stop = 1;
		(void) thread_resume(arm_eighteen_thread);
		return 0;
	}

	arm_six_armed = 0;
	arm_eighteen_armed = 1;
	printf("act_test: [18] resuming a thread stopped inside a trap, its "
	       "frame now saying rip 0x%llx; if the machine stops here, that is "
	       "the answer (#780)\n", NONCANONICAL);
	(void) thread_resume(arm_eighteen_thread);

	kr = arm_780_serve_one();
	arm_eighteen_armed = 0;
	arm_eighteen_stop = 1;		/* for a thread that ran on */
	(void) mach_port_deallocate(mach_task_self(), arm_eighteen_thread);

	if (kr != KERN_SUCCESS) {
		printf("act_test: [18] no exception arrived within four seconds "
		       "(%d) — WRONG\n", kr);
		return 0;
	}
	if (arm_eighteen_named_the_victim != 1) {
		printf("act_test: [18] the exception %s — WRONG\n",
		       arm_eighteen_named_the_victim == -1
		       ? "came after the thread ran on past its trap"
		       : "named a thread that is not the one that was poisoned");
		return 0;
	}
	if (arm_eighteen_exception != EXC_BAD_INSTRUCTION) {
		printf("act_test: [18] the exception was %d, not "
		       "EXC_BAD_INSTRUCTION (%d) — WRONG\n",
		       arm_eighteen_exception, EXC_BAD_INSTRUCTION);
		return 0;
	}

	cpu_vendor(vendor);
	printf("act_test: [18] a thread stopped inside a trap at 0x%llx, in its "
	       "loop, and told to resume at 0x%llx raised EXC_BAD_INSTRUCTION "
	       "code %d against itself, and the machine is still running to say "
	       "so — cpu %s (#780)\n", stopped_at, NONCANONICAL,
	       arm_eighteen_code, vendor);
	return looked_before_iretq("[18]");
}

/* ----------------------------------------------------------------
 * Arm nineteen: the last page of the user half is nobody's (#780)
 * ----------------------------------------------------------------
 *
 * Code in the last page of the canonical half leaves it without a branch: an
 * instruction ending on its last byte, or a SYSCALL in its last two, gives the
 * kernel a user rip of 2^47 to return to.  So no task may map that page, and
 * the stacks that start at the top start a page lower.  Asked of this task's
 * own map: nothing there or above it, and an allocation there refused.  On a
 * kernel that still gave the page out, the region found is this program's own
 * stack.
 */
#define	LAST_USER_PAGE	((vm_address_t) 0x00007ffffffff000ULL)

static int
arm_nineteen_last_page_unmapped(void)
{
	vm_address_t			a = LAST_USER_PAGE, fixed = LAST_USER_PAGE;
	vm_size_t			sz = 0;
	vm_region_basic_info_data_t	bi;
	mach_msg_type_number_t		c = VM_REGION_BASIC_INFO_COUNT;
	mach_port_t			obj = MACH_PORT_NULL;
	kern_return_t			kr_region, kr_alloc;

	kr_region = vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO,
			      (vm_region_info_t) &bi, &c, &obj);
	kr_alloc = vm_allocate(mach_task_self(), &fixed, vm_page_size, FALSE);
	if (kr_alloc == KERN_SUCCESS)
		(void) vm_deallocate(mach_task_self(), fixed, vm_page_size);

	if (kr_region == KERN_SUCCESS) {
		printf("act_test: [19] a region at 0x%llx-0x%llx covers the last "
		       "page of the user half — WRONG (#780)\n",
		       (unsigned long long) a, (unsigned long long) (a + sz));
		return 0;
	}
	if (kr_alloc == KERN_SUCCESS) {
		printf("act_test: [19] vm_allocate gave this task the page at "
		       "0x%llx — WRONG (#780)\n",
		       (unsigned long long) LAST_USER_PAGE);
		return 0;
	}
	printf("act_test: [19] the last page of the user half, 0x%llx: "
	       "vm_region found nothing there or above (%d), and vm_allocate "
	       "there answered %d — no task can map it (#780)\n",
	       (unsigned long long) LAST_USER_PAGE, kr_region, kr_alloc);
	return 1;
}

/*
 * Arm thirty-nine (#777): a hand-off whose bet is lost is undone where it shows.
 *
 * A send with MACH_SEND_HANDOFF says "I block next", and queues the thread it
 * wakes on the sender's own processor, whose queue no other processor takes
 * from.  Two ways of not blocking next, each made certain here rather than
 * raced for:
 *
 *  - another call that is not a receive: a plain send to a port of our own;
 *  - a receive that finds a message: one put on that port before the send.
 *
 * Either way the woken thread must leave our queue and run.  The verdict is
 * the kernel's count of bets undone, and that the thread ran at all.  How soon
 * it ran is printed and not judged: without the undo it runs at the next tick
 * anyway, and under TCG on a busy host a good kernel can take as long, so a
 * limit here would fail good kernels in campaigns.
 *
 * The third thing is the window itself, which a boot does not hit on its own:
 * a server's reply and receive look at an empty queue, and a request arrives
 * before the receive.  That part counts and asks nothing, because it depends on
 * a race: ablations/777-widen-queue-fills-in-the-window.patch holds it open.
 *
 * Not asked where the hand-off is off: i386 without -X or -P.  Nor under -N: a
 * direct switch runs the receiver from inside the send, with no run queue and
 * no bet.  The kernel says so (arm_direct_switch()): whether the receiver has
 * run by the time the send comes back cannot, because with other processors the
 * sender can go on on one of them and be back first.
 */
#define	A39_WAKE	3900
#define	A39_RPC		3901
#define	A39_REPLY	3902	/* the widen holds this reply's window */
#define	A39_NOISE	3903
#define	A39_STOP	3904
#define	A39_TRIES	20
#define	A39_RPCS	300

static mach_port_t	arm_thirty_nine_port;
static volatile unsigned arm_thirty_nine_got;
static volatile mach_port_t arm_thirty_nine_thread;
static volatile int	arm_thirty_nine_stop;

/* #925: the receiver's way out, set as it returns: the last receive's answer. */
static volatile int	arm_thirty_nine_returned;
static volatile mach_msg_return_t arm_thirty_nine_rcv_mr;
static volatile int	arm_thirty_nine_rcv_id;

/*
 * #925: the structure each of the arm's threads finds as its own, written by
 * the thread as it returns.  A join waits on the handle pthread_create() gave;
 * the thread's exit works on what pthread_self() answers; the two must be one.
 */
static pthread_t volatile arm_thirty_nine_receiver_self;
static pthread_t volatile arm_thirty_nine_server_self;
static pthread_t volatile arm_thirty_nine_noise_self;

/*
 * A thread the kernel has in a wait.  A flag set before mach_msg() says only
 * that it is on its way, so a message sent on that word reaches a queue with no
 * receiver on it, and no hand-off is bet at all.  arm 39 and arm 40.
 *
 * The waits of these two arms sleep, as this one does.  A depressed
 * thread_switch() with nothing else to run comes back at once: 4000 of them were
 * 0.6 to 2 ms on a quiet desktop, and 2000 half of that, and a virtual processor
 * takes that long to wake where its host is shared.  From a send to the thread's
 * running was 5 us on that desktop and 1.3 ms at the median on EPYC under KVM,
 * and 19 boots of 2256 there said of a good kernel that a thread never came.
 */
/*
 * #1009: 40 s by the clock.  They were 4000 waits of 1 ms, which lasted a tick
 * each when this bound was set and passed -- 40 s -- and two since 963ca2cc,
 * 80 s.  The 40 that passed are kept.
 */
#define	ARM_WAITING_MS	40000

static int
arm_thread_waiting(volatile mach_port_t *thread)
{
	struct thread_basic_info	info;
	mach_msg_type_number_t		n;
	struct act_window		w;

	act_window_start(&w, 1);
	for (;;) {
		n = THREAD_BASIC_INFO_COUNT;
		if (*thread != MACH_PORT_NULL &&
		    thread_info(*thread, THREAD_BASIC_INFO, (thread_info_t) &info,
				&n) == KERN_SUCCESS &&
		    info.run_state == TH_STATE_WAITING)
			return 1;
		if (act_window_over(&w, ARM_WAITING_MS))
			return 0;
		act_window_wait(&w);
	}
}

/* -N, as the kernel says it.  arm 39 and arm 40. */
static int
arm_direct_switch(mach_port_t host)
{
	host_rpc_handoff_info_data_t	hi;
	mach_msg_type_number_t		c = HOST_RPC_HANDOFF_INFO_COUNT;

	return host_info(host, HOST_RPC_HANDOFF_INFO, (host_info_t) &hi, &c)
	    == KERN_SUCCESS && c == HOST_RPC_HANDOFF_INFO_COUNT &&
	    hi.direct_switch != 0;
}

static unsigned long long
arm_thirty_nine_tsc(void)
{
	return __builtin_ia32_rdtsc();
}

/*
 * How many of them go to a millisecond, as the kernel measured it (#1123); of a
 * kernel that does not say, a million, which is a slow machine's.
 */
static unsigned long long
arm_tsc_a_ms(mach_port_t host)
{
	host_time_info_data_t	ti;
	mach_msg_type_number_t	n = HOST_TIME_INFO_COUNT;
	unsigned long long	hz = 0;

	if (host_info(host, HOST_TIME_INFO, (host_info_t) &ti, &n) ==
	    KERN_SUCCESS && n >= HOST_TIME_INFO_COUNT)
		hz = (unsigned long long) ti.tsc_hz_high << 32 | ti.tsc_hz_low;
	return hz >= 1000 ? hz / 1000 : 1000000ULL;
}

static int
arm_thirty_nine_counts(mach_port_t host, unsigned *reach, unsigned *rcv,
		       unsigned *ret)
{
	host_rpc_handoff_info_data_t	hi;
	mach_msg_type_number_t		c = HOST_RPC_HANDOFF_INFO_COUNT;

	if (host_info(host, HOST_RPC_HANDOFF_INFO, (host_info_t) &hi, &c)
	    != KERN_SUCCESS || c != HOST_RPC_HANDOFF_INFO_COUNT)
		return 0;
	*reach = hi.reach;
	*rcv = hi.undone_receive;
	*ret = hi.undone_return;
	return 1;
}

static void *
arm_thirty_nine_receiver(void *arg)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;
	mach_msg_return_t	mr;

	(void) arg;
	arm_thirty_nine_thread = mach_thread_self();
	for (;;) {
		mr = mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof m,
			      arm_thirty_nine_port, MACH_MSG_TIMEOUT_NONE,
			      MACH_PORT_NULL);
		if (mr != MACH_MSG_SUCCESS || m.h.msgh_id != A39_WAKE) {
			arm_thirty_nine_rcv_mr = mr;
			arm_thirty_nine_rcv_id = mr == MACH_MSG_SUCCESS ?
						 m.h.msgh_id : 0;
			arm_thirty_nine_receiver_self = pthread_self();
			arm_thirty_nine_returned = 1;
			return NULL;
		}
		arm_thirty_nine_got++;
	}
}

/* A header-only message to `port', sent without waiting for room. */
static mach_msg_return_t
arm_thirty_nine_send(mach_port_t port, mach_msg_option_t option, int id)
{
	mach_msg_header_t	h;

	h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	h.msgh_size = sizeof h;
	h.msgh_remote_port = port;
	h.msgh_local_port = MACH_PORT_NULL;
	h.msgh_reserved = 0;
	h.msgh_id = id;
	return mach_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT | option,
			sizeof h, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

/*
 * The last message a server sees: the queue may be full, so until it is taken.
 * Answers the last send's result: MACH_MSG_SUCCESS once one went in (#925).
 */
/*
 * #1009: the 20 s the arms 39 and 40 give a thread, by the clock.  They were
 * 2000 waits of a tick, and since 963ca2cc each lasts two.
 */
#define	ARM39_WAIT_MS	20000

static unsigned	arm_thirty_nine_stop_tries;
static long	arm_thirty_nine_stop_ms;

static mach_msg_return_t
arm_thirty_nine_stop_it(void)
{
	mach_msg_return_t	mr = MACH_SEND_TIMED_OUT;
	struct act_window	w;

	act_window_start(&w, 1);
	for (;;) {
		mr = arm_thirty_nine_send(arm_thirty_nine_port, 0, A39_STOP);
		arm_thirty_nine_stop_tries = w.waits + 1;
		arm_thirty_nine_stop_ms = act_window_ms(&w);
		if (mr == MACH_MSG_SUCCESS ||
		    arm_thirty_nine_stop_ms >= ARM39_WAIT_MS)
			return mr;
		act_window_wait(&w);
	}
}

/*
 * #925: the receiver's port as the kernel counts it.  The count is what the
 * port has accepted and not given up, the limit what a send is measured
 * against, and the sequence number how many messages it has given to a
 * receiver: two WAKEs, and the STOP would be the third.
 */
static void
arm_thirty_nine_port_said(void)
{
	mach_port_status_t	st;
	mach_msg_type_number_t	n = MACH_PORT_RECEIVE_STATUS_COUNT;

	if (mach_port_get_attributes(mach_task_self(), arm_thirty_nine_port,
				     MACH_PORT_RECEIVE_STATUS,
				     (mach_port_info_t) &st, &n)
	    != KERN_SUCCESS) {
		printf("act_test: [39] the receiver's port refused its "
		       "status\n");
		return;
	}
	printf("act_test: [39] the receiver's port counts %u message(s) "
	       "against a limit of %u, and has given %u\n",
	       (unsigned) st.mps_msgcount, (unsigned) st.mps_qlimit,
	       (unsigned) st.mps_seqno);
}

/* #925: the receiver as the kernel sees it. */
static void
arm_thirty_nine_receiver_said(void)
{
	struct thread_basic_info	info;
	mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;

	if (arm_thirty_nine_thread == MACH_PORT_NULL ||
	    thread_info(arm_thirty_nine_thread, THREAD_BASIC_INFO,
			(thread_info_t) &info, &n) != KERN_SUCCESS) {
		printf("act_test: [39] the receiver refused its state\n");
		return;
	}
	printf("act_test: [39] the receiver: run_state %d, suspend_count %d, "
	       "flags 0x%x, asleep %d s\n", (int) info.run_state,
	       (int) info.suspend_count, (unsigned) info.flags,
	       (int) info.sleep_time);
}

/* #925: one structure's side of the join handshake, one line. */
static void
arm_thirty_nine_join_said(const char *who, const char *as, pthread_t t)
{
	int		detached, num_joiners;
	unsigned int	joiners, death;

	if (pthread_join_state_np(t, &detached, &num_joiners, &joiners,
				  &death) != 0) {
		printf("act_test: [39] the %s's %s %p is no thread's\n", who, as,
		       (void *) t);
		return;
	}
	printf("act_test: [39] the %s's %s %p: state %d (1 joinable, 2 "
	       "detached, 3 exited), joiners counted %d, joiners word %u, "
	       "death word %u\n", who, as, (void *) t, detached, num_joiners,
	       joiners, death);
}

/*
 * #925: a join with a bound.  In four boots pthread_join() of a thread that had
 * already exited did not return: the joiner slept on the thread's joiners word
 * while the thread slept on its death word.  So every join of this arm waits
 * ten seconds at most, and one that does not return says what the handshake
 * shows, on the handle pthread_create() gave and on the structure the thread
 * found as its own, and leaves the thread where it is.  Answers whether the
 * join returned.
 */
static int
arm_thirty_nine_join(pthread_t t, const char *who, pthread_t volatile *self)
{
	struct timespec	deadline;
	pthread_t	seen;
	int		r;

	if (getclock(TIMEOFDAY, &deadline) != 0) {
		printf("act_test: [39] no clock to bound the join of the %s "
		       "— WRONG\n", who);
		return 0;
	}
	deadline.tv_sec += PATIENCE / 10;
	r = pthread_timedjoin_np(t, NULL, &deadline);
	if (r == 0)
		return 1;
	seen = *self;
	printf("act_test: [39] the join of the %s answered %d %d s after it "
	       "was asked — WRONG\n", who, r, PATIENCE / 10);
	arm_thirty_nine_join_said(who, "handle", t);
	if (seen == (pthread_t) 0)
		printf("act_test: [39] the %s never said which structure was "
		       "its own\n", who);
	else if (seen != t)
		arm_thirty_nine_join_said(who, "own structure", seen);
	else
		printf("act_test: [39] the %s found the handle as its own "
		       "structure\n", who);
	return 0;
}

/*
 * #925: ends the receiver, and never waits for it without a bound.  The STOP
 * goes in, or the arm says what refused it.  The receiver returns on it within
 * PATIENCE naps, or the arm says what the receiver and its port look like.
 * Either way a receiver still in its receive is let out by destroying the
 * port, which ends the receive with MACH_RCV_PORT_DIED, so that act_test goes
 * on.  Answers whether the STOP ended it.
 */
static int
arm_thirty_nine_end_receiver(pthread_t receiver)
{
	mach_msg_return_t	mr = arm_thirty_nine_stop_it();
	int			i, ok = 0;

	if (mr != MACH_MSG_SUCCESS) {
		printf("act_test: [39] the STOP was refused %u times in %ld ms, "
		       "the last with 0x%x — WRONG\n",
		       arm_thirty_nine_stop_tries, arm_thirty_nine_stop_ms,
		       (int) mr);
		arm_thirty_nine_port_said();
	} else {
		for (i = 0; i < PATIENCE && !arm_thirty_nine_returned; i++)
			nap(100);
		if (!arm_thirty_nine_returned) {
			printf("act_test: [39] the STOP went in, and the "
			       "receiver had not returned %d ms later — "
			       "WRONG\n", PATIENCE * 100);
			arm_thirty_nine_port_said();
			arm_thirty_nine_receiver_said();
		} else if (arm_thirty_nine_rcv_mr != MACH_MSG_SUCCESS ||
			   arm_thirty_nine_rcv_id != A39_STOP)
			printf("act_test: [39] the receiver returned on 0x%x, "
			       "message %d, and not on the STOP — WRONG\n",
			       (int) arm_thirty_nine_rcv_mr,
			       arm_thirty_nine_rcv_id);
		else
			ok = 1;
	}
	if (!arm_thirty_nine_returned) {
		(void) mach_port_destroy(mach_task_self(),
					 arm_thirty_nine_port);
		arm_thirty_nine_port = MACH_PORT_NULL;
		for (i = 0; i < PATIENCE && !arm_thirty_nine_returned; i++)
			nap(100);
		if (!arm_thirty_nine_returned) {
			/* Not joined: the join would wait for ever. */
			printf("act_test: [39] the receiver did not return "
			       "when its port was destroyed either — WRONG\n");
			return 0;
		}
	}
	if (!arm_thirty_nine_join(receiver, "receiver",
				  &arm_thirty_nine_receiver_self))
		return 0;
	return ok;
}

static mach_msg_return_t
arm_thirty_nine_drain(mach_port_t port)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;

	return mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m,
			port, 0, MACH_PORT_NULL);
}

/*
 * One way of breaking the promise: `at_receive' or the plain send.  Answers
 * whether the kernel counted a bet undone and the thread ran.
 */
static int
arm_thirty_nine_break(mach_port_t host, mach_port_t own, int at_receive,
		      unsigned cpus)
{
	const char	*where = at_receive ? "a receive that found a message" :
					      "a call that was not a receive";
	unsigned	try, i, before, r0, t0, r1, t1, reach;
	unsigned long long start, took = 0;
	struct act_window w;

	for (try = 0; try < A39_TRIES; try++) {
		/*
		 * One call more each try, in turn, so that no try lines up with
		 * something periodic on the way: 622-widen-entry.patch yields
		 * at every fourth mach_msg(), and a try of a multiple of four
		 * gave this thread's processor to the wakee at the same call
		 * twenty times of twenty, a bet won and nothing to undo.
		 */
		for (i = 0; i < try % 4; i++)
			(void) arm_thirty_nine_counts(host, &reach, &r0, &t0);
		if (!arm_thread_waiting(&arm_thirty_nine_thread)) {
			printf("act_test: [39] the receiver never came to wait "
			       "— WRONG\n");
			return 0;
		}

		if (at_receive &&
		    arm_thirty_nine_send(own, 0, A39_NOISE) != MACH_MSG_SUCCESS) {
			printf("act_test: [39] the message for the receive "
			       "was refused — WRONG\n");
			return 0;
		}
		if (!arm_thirty_nine_counts(host, &reach, &r0, &t0))
			return 0;
		before = arm_thirty_nine_got;
		start = arm_thirty_nine_tsc();

		/* The bet, then the promise broken with no call between. */
		(void) arm_thirty_nine_send(arm_thirty_nine_port,
					    MACH_SEND_HANDOFF, A39_WAKE);
		if (at_receive)
			(void) arm_thirty_nine_drain(own);
		else
			(void) arm_thirty_nine_send(own, 0, A39_NOISE);

		if (cpus > 1)
			while (arm_thirty_nine_got == before &&
			       arm_thirty_nine_tsc() - start < 200000000ULL)
				;
		/* On one processor it can run only now. */
		act_window_start(&w, 1);
		while (arm_thirty_nine_got == before &&
		       !act_window_over(&w, ARM39_WAIT_MS))
			act_window_wait(&w);
		took = arm_thirty_nine_tsc() - start;
		if (arm_thirty_nine_got == before) {
			printf("act_test: [39] the thread woken before %s "
			       "never ran — WRONG\n", where);
			return 0;
		}
		if (!at_receive)
			(void) arm_thirty_nine_drain(own);
		if (!arm_thirty_nine_counts(host, &reach, &r1, &t1))
			return 0;
		if ((at_receive ? r1 - r0 : t1 - t0) != 0) {
			printf("act_test: [39] the bet lost at %s was undone, "
			       "try %u; the thread ran %llu TSC ticks after the "
			       "send\n", where, try + 1, took);
			return 1;
		}
	}
	printf("act_test: [39] %u bets lost at %s, none undone — WRONG\n",
	       A39_TRIES, where);
	return 0;
}

/* The server of the window: a reply and a receive in one call, or a receive. */
static void *
arm_thirty_nine_server(void *arg)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;
	mach_msg_return_t	mr;

	(void) arg;
	mr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m,
		      arm_thirty_nine_port, 10000, MACH_PORT_NULL);
	while (mr == MACH_MSG_SUCCESS && m.h.msgh_id != A39_STOP) {
		if (m.h.msgh_id == A39_RPC) {
			m.h.msgh_bits = MACH_MSGH_BITS(
			    MACH_MSGH_BITS_REMOTE(m.h.msgh_bits), 0);
			m.h.msgh_size = sizeof m.h;
			m.h.msgh_local_port = MACH_PORT_NULL;
			m.h.msgh_id = A39_REPLY;
			mr = mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG |
				      MACH_RCV_TIMEOUT, sizeof m.h, sizeof m,
				      arm_thirty_nine_port, 10000,
				      MACH_PORT_NULL);
		} else
			mr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
				      sizeof m, arm_thirty_nine_port, 10000,
				      MACH_PORT_NULL);
	}
	arm_thirty_nine_server_self = pthread_self();	/* #925 */
	return NULL;
}

/* A request now and then, for one to land in the window. */
static void *
arm_thirty_nine_noise(void *arg)
{
	unsigned long long	t;

	(void) arg;
	while (!arm_thirty_nine_stop) {
		(void) arm_thirty_nine_send(arm_thirty_nine_port, 0, A39_NOISE);
		t = arm_thirty_nine_tsc();
		while (arm_thirty_nine_tsc() - t < 100000ULL &&
		       !arm_thirty_nine_stop)
			;
	}
	arm_thirty_nine_noise_self = pthread_self();	/* #925 */
	return NULL;
}

/* Says how often the window closed on a request.  Asks nothing of the count. */
static int
arm_thirty_nine_window(mach_port_t host)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;
	pthread_t		server, noise;
	mach_port_t		reply;
	mach_msg_return_t	mr = MACH_MSG_SUCCESS;
	unsigned		i, reach, r0, t0, r1, t1;
	int			joined;

	reply = arm_own_port(39);
	if (reply == MACH_PORT_NULL)
		return 0;
	arm_thirty_nine_server_self = (pthread_t) 0;
	arm_thirty_nine_noise_self = (pthread_t) 0;
	if (!arm_thirty_nine_counts(host, &reach, &r0, &t0) ||
	    pthread_create(&server, NULL, arm_thirty_nine_server, NULL) != 0) {
		(void) mach_port_destroy(mach_task_self(), reply);
		return 0;
	}
	arm_thirty_nine_stop = 0;
	if (pthread_create(&noise, NULL, arm_thirty_nine_noise, NULL) != 0) {
		arm_thirty_nine_stop = 1;
		(void) arm_thirty_nine_stop_it();
		(void) arm_thirty_nine_join(server, "server",
					    &arm_thirty_nine_server_self);
		(void) mach_port_destroy(mach_task_self(), reply);
		return 0;
	}
	for (i = 0; i < A39_RPCS && mr == MACH_MSG_SUCCESS; i++) {
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					       MACH_MSG_TYPE_MAKE_SEND_ONCE);
		m.h.msgh_size = sizeof m.h;
		m.h.msgh_remote_port = arm_thirty_nine_port;
		m.h.msgh_local_port = reply;
		m.h.msgh_reserved = 0;
		m.h.msgh_id = A39_RPC;
		mr = mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG |
			      MACH_RCV_TIMEOUT, sizeof m.h, sizeof m, reply,
			      10000, MACH_PORT_NULL);
	}
	arm_thirty_nine_stop = 1;
	joined = arm_thirty_nine_join(noise, "noise thread",
				      &arm_thirty_nine_noise_self);
	(void) arm_thirty_nine_stop_it();
	joined &= arm_thirty_nine_join(server, "server",
				       &arm_thirty_nine_server_self);
	(void) mach_port_destroy(mach_task_self(), reply);
	if (mr != MACH_MSG_SUCCESS) {
		printf("act_test: [39] RPC %u of the window answered 0x%x — "
		       "WRONG\n", i, (int) mr);
		return 0;
	}
	if (!joined)
		return 0;
	if (!arm_thirty_nine_counts(host, &reach, &r1, &t1))
		return 0;
	printf("act_test: [39] the queue filled in the window %u time(s) in %u "
	       "RPCs\n", r1 - r0, A39_RPCS);
	return 1;
}

static int
arm_thirty_nine_asked(mach_port_t host)
{
	mach_port_t	own;
	pthread_t	receiver;
	unsigned	reach, r0, t0, cpus = processors();
	int		ok = 0;

	if (!arm_thirty_nine_counts(host, &reach, &r0, &t0)) {
		printf("act_test: [39] host_info refused the hand-off's counts "
		       "— WRONG\n");
		return 0;
	}
	if (reach == 0) {
		printf("act_test: [39] no hand-off on this kernel — NOT ASKED\n");
		return -1;
	}
	if (arm_direct_switch(host)) {
		printf("act_test: [39] a direct switch takes the wakeup, with no "
		       "bet to lose — NOT ASKED\n");
		return -1;
	}
	arm_thirty_nine_port = arm_own_port(39);
	if (arm_thirty_nine_port == MACH_PORT_NULL)
		return 0;
	own = arm_own_port(39);
	if (own == MACH_PORT_NULL) {
		(void) mach_port_destroy(mach_task_self(),
					 arm_thirty_nine_port);
		return 0;
	}
	arm_thirty_nine_thread = MACH_PORT_NULL;
	arm_thirty_nine_returned = 0;
	arm_thirty_nine_receiver_self = (pthread_t) 0;
	if (pthread_create(&receiver, NULL, arm_thirty_nine_receiver, NULL)
	    != 0) {
		printf("act_test: [39] pthread_create failed — WRONG\n");
	} else {
		ok = arm_thirty_nine_break(host, own, 0, cpus);
		ok &= arm_thirty_nine_break(host, own, 1, cpus);
		/* #925: a receiver the STOP did not end has no port left. */
		if (!arm_thirty_nine_end_receiver(receiver))
			ok = 0;
		if (arm_thirty_nine_thread != MACH_PORT_NULL)
			(void) mach_port_deallocate(mach_task_self(),
						    arm_thirty_nine_thread);
		if (arm_thirty_nine_port != MACH_PORT_NULL && cpus > 1 &&
		    arm_thirty_nine_window(host) == 0)
			ok = 0;
	}
	(void) mach_port_destroy(mach_task_self(), own);
	if (arm_thirty_nine_port != MACH_PORT_NULL)
		(void) mach_port_destroy(mach_task_self(),
					 arm_thirty_nine_port);
	if (ok)
		printf("act_test: [39] a lost bet is undone, at a receive and "
		       "at a return — OK\n");
	return ok;
}

static int
arm_thirty_nine_lost_bet_undone(void)
{
	mach_port_t	host = mach_host_self();
	int		ok = arm_thirty_nine_asked(host);

	(void) mach_port_deallocate(mach_task_self(), host);
	return ok;
}

/*
 * Arm forty (#777): a hand-off that no call comes back to.  Arm thirty-nine's
 * undo sits in mach_msg(), so two ways past it are asked here:
 *
 *  - no call at all: a send alone with MACH_SEND_HANDOFF, then user code.  Only
 *    a tick looks, and by the first the woken thread is out from behind this
 *    one.  This thread computes until it has run, above every other of the
 *    boot's.  One bet undone at a tick, by the kernel's count, settles it, and
 *    so do three that are pending still after three ticks' time of it (#1123);
 *  - a combined call, whose hot path switches to its own receiver past
 *    thread_invoke(), and must settle the hand-off before it does.  The server
 *    reads the count while it serves, with the caller not back yet, so that
 *    the undo at the caller's return cannot stand in for it.
 *
 * What is timed is this thread's own computing, without the time that went by
 * while it had no processor, so neither depends on the host.  Not asked where
 * the hand-off is off, or where -N's direct switch takes the wakeup (arm 39).
 */
#define	A40_WAKE	4000
#define	A40_RPC		4001
#define	A40_REPLY	4002
#define	A40_TRIES	20
#define	A40_WARM	20
#define	A40_ABOVE	5	/* priorities; a server has 3 */
#define	A40_LATE_MS	30	/* three ticks: the first was to look */
#define	A40_LATE	3	/* a host can hold one tick back */

static mach_port_t	arm_forty_port;		/* the woken thread's */
static mach_port_t	arm_forty_service;	/* the server's */
static mach_port_t	arm_forty_host;
static volatile unsigned arm_forty_got;
static volatile mach_port_t arm_forty_thread;
static volatile unsigned arm_forty_seen;	/* the server read this */
static int		arm_forty_tick_asked;	/* a tick was seen to undo one */

static int
arm_forty_counts(mach_port_t host, unsigned *at_return, unsigned *at_tick,
		 unsigned *left)
{
	host_rpc_handoff_info_data_t	hi;
	mach_msg_type_number_t		c = HOST_RPC_HANDOFF_INFO_COUNT;

	if (host_info(host, HOST_RPC_HANDOFF_INFO, (host_info_t) &hi, &c)
	    != KERN_SUCCESS || c != HOST_RPC_HANDOFF_INFO_COUNT)
		return 0;
	*at_return = hi.undone_return;
	*at_tick = hi.undone_tick;
	*left = hi.undone_left;
	return 1;
}

static void *
arm_forty_receiver(void *arg)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;

	(void) arg;
	arm_forty_thread = mach_thread_self();
	for (;;) {
		if (mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof m, arm_forty_port,
			     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)
		    != MACH_MSG_SUCCESS || m.h.msgh_id != A40_WAKE)
			return NULL;
		arm_forty_got++;
	}
}

static void *
arm_forty_server(void *arg)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;
	mach_msg_option_t	opt = MACH_RCV_MSG;
	mach_msg_size_t		size = 0;
	unsigned		ret, tick, left;

	(void) arg;
	for (;;) {
		if (mach_msg(&m.h, opt, size, sizeof m, arm_forty_service,
			     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)
		    != MACH_MSG_SUCCESS || m.h.msgh_id != A40_RPC)
			return NULL;
		if (arm_forty_counts(arm_forty_host, &ret, &tick, &left))
			arm_forty_seen = ret + tick;
		m.h.msgh_bits = MACH_MSGH_BITS(
		    MACH_MSGH_BITS_REMOTE(m.h.msgh_bits), 0);
		m.h.msgh_size = sizeof m.h;
		m.h.msgh_local_port = MACH_PORT_NULL;
		m.h.msgh_id = A40_REPLY;
		size = sizeof m.h;
		opt = MACH_SEND_MSG | MACH_RCV_MSG;
	}
}

/* Exactly the options the hot path takes: no timeout, nothing else. */
static mach_msg_return_t
arm_forty_rpc(mach_port_t reply)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;

	m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
				       MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.h.msgh_size = sizeof m.h;
	m.h.msgh_remote_port = arm_forty_service;
	m.h.msgh_local_port = reply;
	m.h.msgh_reserved = 0;
	m.h.msgh_id = A40_RPC;
	return mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof m.h, sizeof m,
			reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

static int
arm_forty_ran(unsigned before)
{
	struct act_window	w;

	act_window_start(&w, 1);
	while (arm_forty_got == before && !act_window_over(&w, ARM39_WAIT_MS))
		act_window_wait(&w);
	return arm_forty_got != before;
}

/*
 * This thread computes until the woken one has run, for `limit' TSC ticks at
 * the most, and says how many it did.  Two reads of the TSC further apart than
 * `gap' have something else between them -- an interrupt, another thread's
 * turn, a host that stopped this machine -- and that is not this thread's.
 */
static unsigned long long
arm_forty_compute(unsigned before, unsigned long long gap,
		  unsigned long long limit)
{
	unsigned long long	now, last = arm_thirty_nine_tsc(), mine = 0;

	while (arm_forty_got == before && mine < limit) {
		now = arm_thirty_nine_tsc();
		if (now - last < gap)
			mine += now - last;
		last = now;
	}
	return mine;
}

/* The processor set's control port: a better priority is its to give (#786). */
static mach_port_t
arm_forty_set(mach_port_t host)
{
	mach_port_t	got[5] = { MACH_PORT_NULL };	/* and the rest */
	mach_port_t	name = MACH_PORT_NULL, set = MACH_PORT_NULL;
	unsigned	i;

	if (bootstrap_ports(bootstrap_port, &got[0], &got[1], &got[2], &got[3],
			    &got[4]) != KERN_SUCCESS ||
	    processor_set_default(host, &name) != KERN_SUCCESS ||
	    host_processor_set_priv(got[0], name, &set) != KERN_SUCCESS)
		set = MACH_PORT_NULL;
	if (name != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), name);
	for (i = 0; i < 5; i++)
		if (got[i] != MACH_PORT_NULL)
			(void) mach_port_deallocate(mach_task_self(), got[i]);
	return set;
}

/* This thread's priority and the best it may ask for, both moved by `by'. */
static kern_return_t
arm_forty_shift(mach_port_t set, int by)
{
	struct policy_timeshare_info	is;
	policy_timeshare_base_data_t	base;
	policy_timeshare_limit_data_t	limit;
	mach_msg_type_number_t		n = POLICY_TIMESHARE_INFO_COUNT;
	mach_port_t			self = mach_thread_self();
	kern_return_t			kr;

	kr = thread_info(self, THREAD_SCHED_TIMESHARE_INFO, (thread_info_t) &is,
			 &n);
	if (kr == KERN_SUCCESS) {
		base.base_priority = is.base_priority + by;
		limit.max_priority = is.max_priority + by;
		kr = thread_set_policy(self, set, POLICY_TIMESHARE,
				       (integer_t *) &base,
				       POLICY_TIMESHARE_BASE_COUNT,
				       (integer_t *) &limit,
				       POLICY_TIMESHARE_LIMIT_COUNT);
	}
	(void) mach_port_deallocate(mach_task_self(), self);
	return kr;
}

/*
 * It stops at the first bet that a tick undid.  1 when one did, or when none
 * was there for a tick to find, 0 where the kernel is wrong.
 *
 * #1123: IT CALLED THE KERNEL WRONG WHERE NO TRY OF TWENTY WAS UNDONE BY A
 * TICK, and a bet won has nothing to undo and is counted nowhere: the processor
 * goes straight to the woken thread.  With one processor another timer could do
 * that a moment before every tick, once this thread had computed itself below,
 * and all twenty were won: a merge test said WRONG so of a kernel that had done
 * right.  What the tick is for is that the woken thread does not wait behind
 * this one, and that is what is asked now, above every other thread of the
 * boot's: they took the processor from it at nearly every send on a busy
 * machine, and settled the bet before a tick could look.
 */
static int
arm_forty_no_call(mach_port_t host)
{
	unsigned		try, i, before, r0, t0, l0, r1, t1, l1, left = 0;
	unsigned		late = 0;
	unsigned long long	start, took, mine, most = 0;
	unsigned long long	ms = arm_tsc_a_ms(host);

	for (try = 0; try < A40_TRIES; try++) {
		for (i = 0; i < try % 4; i++)	/* as arm 39 */
			(void) arm_forty_counts(host, &r0, &t0, &l0);
		if (!arm_thread_waiting(&arm_forty_thread)) {
			printf("act_test: [40] the woken thread never came to "
			       "wait — WRONG\n");
			return 0;
		}
		if (!arm_forty_counts(host, &r0, &t0, &l0))
			return 0;
		before = arm_forty_got;
		start = arm_thirty_nine_tsc();
		(void) arm_thirty_nine_send(arm_forty_port, MACH_SEND_HANDOFF,
					    A40_WAKE);
		mine = arm_forty_compute(before, ms / 10, A40_LATE_MS * ms);
		took = arm_thirty_nine_tsc() - start;
		/*
		 * Before this thread waits, which settles the bet in its way.
		 * This call does too, as it begins: a bet pending still is a
		 * promise broken, and what the call brings back counts it.
		 */
		if (!arm_forty_counts(host, &r1, &t1, &l1))
			return 0;
		if (!arm_forty_ran(before)) {
			printf("act_test: [40] the thread woken by a send alone "
			       "never ran — WRONG\n");
			return 0;
		}
		if (t1 != t0) {
			printf("act_test: [40] a tick undid the bet of a send "
			       "alone, try %u; the thread ran %llu TSC ticks "
			       "after it, behind %llu.%llu ms of this one's "
			       "computing\n", try + 1, took, mine / ms,
			       mine * 10 / ms % 10);
			arm_forty_tick_asked = 1;
			return 1;
		}
		if (r1 != r0 && mine >= A40_LATE_MS * ms)
			late++;
		if (late == A40_LATE) {
			printf("act_test: [40] a send alone, then only user "
			       "code, by try %u %u times over: the woken "
			       "thread waited behind %u ms of this one's "
			       "computing, and no tick undid the bet — "
			       "WRONG\n", try + 1, late, A40_LATE_MS);
			return 0;
		}
		if (l1 != l0)
			left++;
		else if (mine > most)
			most = mine;
	}
	/*
	 * A thread that leaves its processor settles the bet in the switch,
	 * before any tick can look: undone when it leaves for another thread,
	 * and won when for the woken one.
	 */
	printf("act_test: [40] %u sends alone, and in %u of them this thread "
	       "left for another before a tick looked, in %u for the woken "
	       "one, which waited behind %llu.%llu ms of its computing at the "
	       "most — NOT ASKED\n", A40_TRIES, left, A40_TRIES - left,
	       most / ms, most * 10 / ms % 10);
	return 1;
}

static int
arm_forty_no_call_above(mach_port_t host)
{
	mach_port_t	set = arm_forty_set(host);
	kern_return_t	kr = KERN_FAILURE;
	int		ok = 0;

	if (set != MACH_PORT_NULL)
		kr = arm_forty_shift(set, -A40_ABOVE);
	if (kr == KERN_SUCCESS) {
		ok = arm_forty_no_call(host);
		kr = arm_forty_shift(set, A40_ABOVE);
	}
	if (kr != KERN_SUCCESS)
		printf("act_test: [40] this thread could not be put above the "
		       "others, or back among them: 0x%x — WRONG\n", kr);
	if (set != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), set);
	return ok && kr == KERN_SUCCESS;
}

static int
arm_forty_combined(mach_port_t host, mach_port_t reply)
{
	unsigned	i, try, before, r0, t0, l0, seen;

	for (i = 0; i < A40_WARM; i++)
		if (arm_forty_rpc(reply) != MACH_MSG_SUCCESS) {
			printf("act_test: [40] a call to the server failed — "
			       "WRONG\n");
			return 0;
		}
	for (try = 0; try < A40_TRIES; try++) {
		for (i = 0; i < try % 4; i++)	/* as arm 39 */
			(void) arm_forty_counts(host, &r0, &t0, &l0);
		if (!arm_thread_waiting(&arm_forty_thread)) {
			printf("act_test: [40] the woken thread never came to "
			       "wait — WRONG\n");
			return 0;
		}
		if (!arm_forty_counts(host, &r0, &t0, &l0))
			return 0;
		before = arm_forty_got;
		arm_forty_seen = r0 + t0;
		(void) arm_thirty_nine_send(arm_forty_port, MACH_SEND_HANDOFF,
					    A40_WAKE);
		if (arm_forty_rpc(reply) != MACH_MSG_SUCCESS) {
			printf("act_test: [40] a call to the server failed — "
			       "WRONG\n");
			return 0;
		}
		seen = arm_forty_seen;
		if (!arm_forty_ran(before)) {
			printf("act_test: [40] the thread woken before a combined "
			       "call never ran — WRONG\n");
			return 0;
		}
		if (seen != r0 + t0) {
			printf("act_test: [40] a combined call settled the "
			       "hand-off before its server ran, try %u\n",
			       try + 1);
			return 1;
		}
	}
	printf("act_test: [40] %u combined calls went to their server with a "
	       "hand-off still pending — WRONG\n", A40_TRIES);
	return 0;
}

static int
arm_forty_asked(mach_port_t host)
{
	pthread_t	receiver, server;
	mach_port_t	reply;
	unsigned	reach, r0, t0;
	int		ok;

	if (!arm_thirty_nine_counts(host, &reach, &r0, &t0)) {
		printf("act_test: [40] host_info refused the hand-off's counts "
		       "— WRONG\n");
		return 0;
	}
	if (reach == 0) {
		printf("act_test: [40] no hand-off on this kernel — NOT ASKED\n");
		return -1;
	}
	if (arm_direct_switch(host)) {
		printf("act_test: [40] a direct switch takes the wakeup, with no "
		       "bet to lose — NOT ASKED\n");
		return -1;
	}
	arm_forty_host = host;
	arm_forty_thread = MACH_PORT_NULL;
	arm_forty_port = arm_own_port(40);
	arm_forty_service = arm_own_port(40);
	reply = arm_own_port(40);
	if (arm_forty_port == MACH_PORT_NULL ||
	    arm_forty_service == MACH_PORT_NULL || reply == MACH_PORT_NULL)
		return 0;
	if (pthread_create(&receiver, NULL, arm_forty_receiver, NULL) != 0 ||
	    pthread_create(&server, NULL, arm_forty_server, NULL) != 0) {
		printf("act_test: [40] pthread_create failed — WRONG\n");
		return 0;
	}
	ok = arm_forty_no_call_above(host) && arm_forty_combined(host, reply);
	(void) arm_thirty_nine_send(arm_forty_port, 0, A40_REPLY);
	(void) arm_thirty_nine_send(arm_forty_service, 0, A40_REPLY);
	(void) pthread_join(receiver, NULL);
	(void) pthread_join(server, NULL);
	(void) mach_port_deallocate(mach_task_self(), arm_forty_thread);
	(void) mach_port_destroy(mach_task_self(), reply);
	(void) mach_port_destroy(mach_task_self(), arm_forty_service);
	(void) mach_port_destroy(mach_task_self(), arm_forty_port);
	if (ok && arm_forty_tick_asked)
		printf("act_test: [40] a hand-off no call comes back to is undone "
		       "at a tick, and before a combined call's switch — OK\n");
	else if (ok)
		printf("act_test: [40] a hand-off is undone before a combined "
		       "call's switch, and the tick was not asked — OK\n");
	return ok;
}

static int
arm_forty_nothing_after_the_hand_off(void)
{
	mach_port_t	host = mach_host_self();
	int		ok = arm_forty_asked(host);

	(void) mach_port_deallocate(mach_task_self(), host);
	return ok;
}

/*
 * Arm forty-one (#867): a disposition in a message's body is the sender's own
 * byte.  ipc_object_copyin_type() panics on one it does not know, as it should
 * for the kernel's own messages, so the first pass over the body has to refuse
 * it before anything is taken.  Every value around the six known ones, in a
 * port descriptor, with a name and without, and in an out-of-line port array,
 * with names and empty.  With the check out the first of these stops the
 * kernel.  And disposition 0, which is legal with no right behind it and
 * refused with one.
 */
static const unsigned char a41_bad[] = { 1, 15, 22, 23, 127, 128, 255 };

struct a41_msg {
	mach_msg_header_t		h;
	mach_msg_body_t			b;
	mach_msg_port_descriptor_t	first;
	mach_msg_port_descriptor_t	port;
	mach_msg_ool_ports_descriptor_t	ports;
};

static void
a41_start(struct a41_msg *m, mach_port_t dest, unsigned descriptors)
{
	unsigned	i;

	for (i = 0; i < sizeof *m; i++)
		((unsigned char *) m)[i] = 0;
	m->h.msgh_bits = MACH_MSGH_BITS_COMPLEX
			 | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m->h.msgh_size = sizeof m->h + sizeof m->b;
	m->h.msgh_remote_port = dest;
	m->h.msgh_local_port = MACH_PORT_NULL;
	m->h.msgh_id = 41;
	m->b.msgh_descriptor_count = descriptors;
}

static mach_msg_return_t
a41_send(struct a41_msg *m)
{
	return mach_msg(&m->h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, m->h.msgh_size,
			0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

/* A port descriptor as the message's only one. */
static mach_msg_return_t
a41_port(mach_port_t dest, mach_port_t name, unsigned disposition)
{
	struct a41_msg	m;

	a41_start(&m, dest, 1);
	m.first.name = name;
	m.first.disposition = disposition;
	m.first.type = MACH_MSG_PORT_DESCRIPTOR;
	m.h.msgh_size += sizeof m.first;
	return a41_send(&m);
}

/* An out-of-line port array as the message's only one, of count names. */
static mach_msg_return_t
a41_ports(mach_port_t dest, mach_port_t *names, unsigned count,
	  unsigned disposition)
{
	struct {
		mach_msg_header_t		h;
		mach_msg_body_t			b;
		mach_msg_ool_ports_descriptor_t	ports;
	} m;
	unsigned	i;

	for (i = 0; i < sizeof m; i++)
		((unsigned char *) &m)[i] = 0;
	m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX
			| MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.h.msgh_size = sizeof m;
	m.h.msgh_remote_port = dest;
	m.h.msgh_id = 41;
	m.b.msgh_descriptor_count = 1;
	m.ports.address = names;
	m.ports.count = count;
	m.ports.copy = MACH_MSG_PHYSICAL_COPY;
	m.ports.disposition = disposition;
	m.ports.type = MACH_MSG_OOL_PORTS_DESCRIPTOR;
	return mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0,
			MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

static int
arm_forty_one_body_disposition(void)
{
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[256];
	} r;
	struct a41_msg		m;
	mach_port_t		dest, p, one[1];
	mach_port_urefs_t	refs = 0;
	mach_msg_return_t	mr;
	unsigned		i, refused = 0, cases = 0;
	int			ok = 1;

	dest = arm_own_port(41);
	p = arm_own_port(41);
	if (dest == MACH_PORT_NULL || p == MACH_PORT_NULL) {
		printf("act_test: [41] the ports could not be made — WRONG\n");
		return 0;
	}
	one[0] = p;
	for (i = 0; i < sizeof a41_bad; i++) {
		unsigned	d = a41_bad[i];
		mach_msg_return_t a[4];
		unsigned	j;

		a[0] = a41_port(dest, p, d);
		a[1] = a41_port(dest, MACH_PORT_NULL, d);
		a[2] = a41_ports(dest, one, 1, d);
		a[3] = a41_ports(dest, one, 0, d);
		for (j = 0; j < 4; j++) {
			cases++;
			if (a[j] == MACH_SEND_INVALID_TYPE)
				refused++;
			else {
				printf("act_test: [41] disposition %u, case %u, "
				       "answered 0x%x — WRONG\n", d, j,
				       (int) a[j]);
				ok = 0;
			}
		}
	}

	/* A right named before the bad one is still there afterwards. */
	a41_start(&m, dest, 2);
	m.first.name = p;
	m.first.disposition = MACH_MSG_TYPE_MOVE_SEND;
	m.first.type = MACH_MSG_PORT_DESCRIPTOR;
	m.port.name = p;
	m.port.disposition = 23;
	m.port.type = MACH_MSG_PORT_DESCRIPTOR;
	m.h.msgh_size += sizeof m.first + sizeof m.port;
	mr = a41_send(&m);
	(void) mach_port_get_refs(mach_task_self(), p, MACH_PORT_RIGHT_SEND,
				  &refs);
	if (mr != MACH_SEND_INVALID_TYPE || refs != 1) {
		printf("act_test: [41] a message with a good right before a bad "
		       "one answered 0x%x, and left %u send right(s), not 1 — "
		       "WRONG\n", (int) mr, (unsigned) refs);
		ok = 0;
	}

	/* Disposition 0: refused with a right behind it, legal without. */
	mr = a41_port(dest, p, 0);
	if (mr != MACH_SEND_INVALID_RIGHT) {
		printf("act_test: [41] disposition 0 with a name answered 0x%x — "
		       "WRONG\n", (int) mr);
		ok = 0;
	}
	mr = a41_ports(dest, one, 1, 0);
	if (mr != MACH_SEND_INVALID_RIGHT) {
		printf("act_test: [41] disposition 0 in an array with a name "
		       "answered 0x%x — WRONG\n", (int) mr);
		ok = 0;
	}
	mr = a41_port(dest, MACH_PORT_NULL, 0);
	if (mr != MACH_MSG_SUCCESS) {
		printf("act_test: [41] disposition 0 with no name answered 0x%x "
		       "— WRONG\n", (int) mr);
		ok = 0;
	}
	(void) mach_msg(&r.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof r, dest,
			0, MACH_PORT_NULL);

	(void) mach_port_destroy(mach_task_self(), p);
	(void) mach_port_destroy(mach_task_self(), dest);
	if (ok)
		printf("act_test: [41] %u of %u bad dispositions refused, a right "
		       "named before one left where it was, and disposition 0 "
		       "as it should be — OK\n", refused, cases);
	return ok;
}

/*
 * Arm forty-two (#870): a simple message has no descriptors, whatever its
 * payload looks like.  This one's first word says one, and what follows is an
 * out-of-line descriptor, and the receive names a scatter list of a port array:
 * read as a gather list it does not match.  The count is one, and the message
 * holds that one descriptor, so that a kernel without the check stays inside
 * the message while it says the wrong thing.
 */
static int
arm_forty_two_simple_message_scattered(void)
{
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[128];
	} buf, m;
	mach_msg_descriptor_t	d;
	mach_msg_size_t		scatter_size;
	mach_msg_return_t	mr;
	mach_port_t		port;
	unsigned		i, count = 1, same = 0;
	const unsigned		pay = sizeof (mach_msg_header_t);
	const unsigned		dsc = pay + sizeof (mach_msg_body_t);
	unsigned char		*from;

	port = arm_own_port(42);
	if (port == MACH_PORT_NULL)
		return 0;
	scatter_size = dsc + sizeof d;

	for (i = 0; i < sizeof m.bytes; i++)
		m.bytes[i] = buf.bytes[i] = 0;
	for (i = 0; i < sizeof d; i++)
		((unsigned char *) &d)[i] = 0;

	/* The sender's payload: a count, then what would be a descriptor. */
	m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.h.msgh_size = scatter_size;
	m.h.msgh_remote_port = port;
	m.h.msgh_id = 42;
	for (i = 0; i < sizeof count; i++)
		m.bytes[pay + i] = ((unsigned char *) &count)[i];
	d.type.type = MACH_MSG_OOL_DESCRIPTOR;
	from = (unsigned char *) &d;
	for (i = 0; i < sizeof d; i++)
		m.bytes[dsc + i] = from[i];

	/* The receiver's scatter list: one descriptor of another type. */
	for (i = 0; i < sizeof count; i++)
		buf.bytes[pay + i] = ((unsigned char *) &count)[i];
	d.type.type = MACH_MSG_OOL_PORTS_DESCRIPTOR;
	for (i = 0; i < sizeof d; i++)
		buf.bytes[dsc + i] = from[i];

	mr = mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, scatter_size, 0,
		      MACH_PORT_NULL, 0, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS) {
		printf("act_test: [42] the send answered 0x%x — WRONG\n", (int) mr);
		(void) mach_port_destroy(mach_task_self(), port);
		return 0;
	}
	mr = mach_msg_overwrite(&buf.h, MACH_RCV_MSG | MACH_RCV_OVERWRITE |
				MACH_RCV_TIMEOUT, 0, sizeof buf, port, 0,
				MACH_PORT_NULL, &buf.h, scatter_size);
	(void) mach_port_destroy(mach_task_self(), port);

	if (mr != MACH_MSG_SUCCESS) {
		printf("act_test: [42] a simple message whose payload does not "
		       "match the scatter list answered 0x%x — WRONG (#870)\n",
		       (int) mr);
		return 0;
	}
	for (i = 0; i < sizeof d; i++)
		same += buf.bytes[dsc + i] == m.bytes[dsc + i];
	if (buf.h.msgh_id != 42 || buf.h.msgh_size < scatter_size ||
	    same != sizeof d) {
		printf("act_test: [42] the message came back as id %d, %u bytes, "
		       "%u of %u payload bytes as sent — WRONG (#870)\n",
		       (int) buf.h.msgh_id, (unsigned) buf.h.msgh_size, same,
		       (unsigned) sizeof d);
		return 0;
	}
	printf("act_test: [42] a simple message passed a scatter list its "
	       "payload does not match, whole — OK (#870)\n");
	return 1;
}

/*
 * Arm forty-three (#871): a receive that blocks and ends with no message gives
 * back what it held.  Three ways out of it did not, and nothing failed: a port
 * stayed allocated for good, one for every nanosleep().  So the zone is what is
 * read.  Rounds of a fresh port, a receive that blocks until its timeout, and
 * the port destroyed; the same with a scatter list, whose size picks a kalloc
 * zone little else uses; and the same with the port destroyed under a thread
 * blocked on it.  Other tasks allocate as this runs, so a count that grew is
 * asked again before it is believed.  Not asked where host_zone_info is not
 * compiled in.
 */
/*
 * More than the magazines can hide.  zi_count moves when a magazine is refilled
 * or drained, and an element taken from one moves nothing: a magazine is 15 deep
 * and there is one for each processor (kern/zalloc.c), so that 16 lost ports read
 * as 0 in most boots.
 */
#define	A43_ROUNDS	128
#define	A43_TRIES	3
#define	A43_GRACE_MS	1000	/* a grace period, many times over (#1026) */
#define	A43_SPACE_MS	2500	/* between two tries, by the clock (#1025) */
#define	A43_LIST	3000	/* kalloc.4096 */
#define	A43_POLLS	2000	/* depressed: a millisecond at most */
#define	A43_ASLEEP_MS	20000	/* and then asleep, by the clock (#1009) */

static volatile mach_port_t	a43_thread, a43_port;
static volatile unsigned	a43_ended;
static volatile int		a43_stop;
static int			a43_first;	/* the first look at the zone */
static long			a43_waited;	/* and ms from it to the last */

static int
a43_same(const char *a, const char *b)
{
	while (*a != '\0' && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static int
a43_zone(mach_port_t host, const char *name, int *count)
{
	zone_name_t		*names = 0;
	zone_info_t		*info = 0;
	mach_msg_type_number_t	n = 0, m = 0, i;
	int			found = 0;

	if (host_zone_info(host, &names, &n, &info, &m) != KERN_SUCCESS)
		return 0;
	for (i = 0; i < n && i < m; i++)
		if (a43_same(names[i].zn_name, name)) {
			*count = info[i].zi_count;
			found = 1;
		}
	(void) vm_deallocate(mach_task_self(), (vm_address_t) names,
			     n * sizeof *names);
	(void) vm_deallocate(mach_task_self(), (vm_address_t) info,
			     m * sizeof *info);
	return found;
}

static void *
a43_blocked(void *arg)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;

	(void) arg;
	a43_thread = mach_thread_self();
	while (!a43_stop) {
		mach_port_t	p = a43_port;

		if (p == MACH_PORT_NULL) {
			(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS,
					     1);
			continue;
		}
		(void) mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof m, p,
				MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		a43_port = MACH_PORT_NULL;
		a43_ended++;
	}
	return NULL;
}

/* How far `zone' moved over one round of `what'; 0 where it cannot be read. */
static int
a43_round(mach_port_t host, const char *zone, int what, int *grew)
{
	static unsigned char	list[sizeof (mach_msg_header_t) + A43_LIST];
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;
	int		before, after;
	unsigned	i, j;
	struct act_window w;

	if (!a43_zone(host, zone, &before))
		return 0;
	for (i = 0; i < A43_ROUNDS; i++) {
		mach_port_t port = arm_own_port(43);

		if (port == MACH_PORT_NULL)
			return 0;
		if (what == 0)
			(void) mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
					sizeof m, port, 1, MACH_PORT_NULL);
		else if (what == 1)
			(void) mach_msg_overwrite((mach_msg_header_t *) list,
						  MACH_RCV_MSG | MACH_RCV_OVERWRITE |
						  MACH_RCV_TIMEOUT, 0, sizeof list,
						  port, 1, MACH_PORT_NULL,
						  (mach_msg_header_t *) list,
						  sizeof list);
		else {
			unsigned	ended = a43_ended;

			a43_port = port;
			(void) arm_thread_waiting(&a43_thread);
			(void) mach_port_destroy(mach_task_self(), port);
			/*
			 * Polls and then time.  2000 depressed switches are a
			 * millisecond at most, and a thread takes 1.3 ms at the
			 * median to run after a wakeup on EPYC under KVM.  Past
			 * them this went on to the next round; the thread, back
			 * at last from this one, wrote MACH_PORT_NULL over the
			 * next round's port and went back to polling, and
			 * arm_thread_waiting() waited for a receive nobody was
			 * making, 40 s since it sleeps.  A boot of entry 37 went
			 * from 15 s to 265 s, and campaign 42225212497 ran out
			 * of its 330 minutes, with no line to say why.  And an
			 * end that never comes is a thing to say.
			 */
			/*
			 * #1009: the sleeping half by the clock.  It was
			 * 2000 waits of a tick, twenty seconds, and since
			 * 963ca2cc each lasts two.
			 */
			for (j = 0; j < A43_POLLS && a43_ended == ended; j++)
				(void) thread_switch(MACH_PORT_NULL,
						     SWITCH_OPTION_DEPRESS, 1);
			act_window_start(&w, 1);
			while (a43_ended == ended &&
			       !act_window_over(&w, A43_ASLEEP_MS)) {
				act_window_wait(&w);
				j++;
			}
			if (a43_ended == ended) {
				printf("act_test: [43] a receive whose port was "
				       "destroyed under it had not ended after "
				       "%u waits, %ld ms of them asleep — WRONG\n",
				       j, act_window_ms(&w));
				return 0;
			}
			continue;
		}
		(void) mach_port_destroy(mach_task_self(), port);
	}
	/*
	 * #1026: looked at until it has come back, for A43_GRACE_MS at most.  A
	 * dead port's memory goes back to its zone after a grace period (#940),
	 * of 20 to 30 ms, and a round can be over before that.  It takes 140 ms
	 * where arm_thread_waiting()'s first look finds the thread on its way,
	 * and waits a millisecond, and 30 where the clock is so long to read,
	 * on the HPET under KVM, that it finds it waiting.  The round's own
	 * ports were in the count then, and this said that they were lost, in
	 * one boot of three of entry 80 on OMEGA.  One that is lost stays gone
	 * however long.
	 */
	if (!a43_zone(host, zone, &after))
		return 0;
	a43_first = after - before;
	act_window_start(&w, 10);
	while (after - before >= A43_ROUNDS / 2 &&
	       !act_window_over(&w, A43_GRACE_MS)) {
		act_window_wait(&w);
		if (!a43_zone(host, zone, &after))
			return 0;
	}
	a43_waited = act_window_ms(&w);
	*grew = after - before;
	return 1;
}

/*
 * #1025: the tries A43_SPACE_MS apart by the clock, as the rounds once spaced
 * them.  A receive of "1 ms" lasted 10 to 20 while timeouts were counted in
 * ticks, a round about 2.5 s, and three tries spanned about 7.5 s: another
 * task's ports, taken and given back, came and went inside them.  The receives
 * now last 1 ms and a round 140, and three tries fit inside one such burst --
 * pthread_test's trap sweep makes and ends 200 tasks and 200 threads, and their
 * ports, about 800, came back 1 to 3 s later on OMEGA.  On the union of #1025
 * [43] said WRONG in 10 boots of its merge test and A/B, 0 on the epic; where a
 * later round read the zone, it had fallen back, and a round on the epic that
 * began inside such a burst read it fall by 840.  A port this test leaks stays
 * gone however far apart the tries are.
 */
static void
a43_space(void)
{
	struct act_window	w;

	act_window_start(&w, 100);
	while (!act_window_over(&w, A43_SPACE_MS))
		act_window_wait(&w);
}

static int
a43_asked(mach_port_t host, const char *zone, int what, const char *how)
{
	int		grew = 0;
	unsigned	try;

	for (try = 0; try < A43_TRIES; try++) {
		if (try > 0)
			a43_space();
		if (!a43_round(host, zone, what, &grew)) {
			printf("act_test: [43] %s could not be read — WRONG\n",
			       zone);
			return 0;
		}
		if (grew < A43_ROUNDS / 2) {
			if (a43_first >= A43_ROUNDS / 2)
				printf("act_test: [43] %d receive(s) %s moved "
				       "%s by %d, %ld ms after a first look "
				       "that read %d\n", A43_ROUNDS, how, zone,
				       grew, a43_waited, a43_first);
			else
				printf("act_test: [43] %d receive(s) %s moved "
				       "%s by %d\n", A43_ROUNDS, how, zone,
				       grew);
			return 1;
		}
	}
	printf("act_test: [43] %d receive(s) %s grew %s by %d, %u time(s) out of "
	       "%u, %u ms apart, and %ld ms after each — WRONG (#871)\n",
	       A43_ROUNDS, how, zone, grew, A43_TRIES, A43_TRIES, A43_SPACE_MS,
	       a43_waited);
	return 0;
}

static int
arm_forty_three_receive_gives_back(void)
{
	mach_port_t	host = mach_host_self();
	pthread_t	blocked;
	int		count, ok = 1;

	if (!a43_zone(host, "ipc ports", &count)) {
		printf("act_test: [43] host_zone_info does not answer here — NOT "
		       "ASKED\n");
		(void) mach_port_deallocate(mach_task_self(), host);
		return 1;
	}
	a43_thread = MACH_PORT_NULL;
	a43_port = MACH_PORT_NULL;
	a43_stop = 0;
	if (pthread_create(&blocked, NULL, a43_blocked, NULL) != 0) {
		printf("act_test: [43] pthread_create failed — WRONG\n");
		(void) mach_port_deallocate(mach_task_self(), host);
		return 0;
	}
	if (!a43_asked(host, "ipc ports", 0, "timed out"))
		ok = 0;
	if (!a43_asked(host, "kalloc.4096", 1, "timed out with a scatter list"))
		ok = 0;
	if (!a43_asked(host, "ipc ports", 2, "ended by their port's death"))
		ok = 0;
	a43_stop = 1;
	(void) pthread_join(blocked, NULL);
	(void) mach_port_deallocate(mach_task_self(), a43_thread);
	(void) mach_port_deallocate(mach_task_self(), host);
	if (ok)
		printf("act_test: [43] a blocked receive that ends with no message "
		       "gives back its port and its scatter list — OK\n");
	return ok;
}

/*
 * Arm forty-four (#880): a name with index 0 is refused by every route that
 * lets a task choose one.  No lookup can reach such a name: index 0 of a table
 * is the free list's head.  The arm stops at the first answer that is not the
 * refusal, because a right moved to such a name can stop the kernel at the next
 * receive, and the answer is what is being judged.
 */
static int
a44_refused(const char *route, mach_port_t name, kern_return_t kr)
{
	if (kr == KERN_INVALID_VALUE)
		return 1;
	printf("act_test: [44] %s for name 0x%x, of index 0, answered 0x%x, not "
	       "KERN_INVALID_VALUE — WRONG (#880)\n", route, (unsigned) name,
	       (int) kr);
	return 0;
}

static int
arm_forty_four_index_zero_name(void)
{
	mach_port_t	names[2], port, valid;
	mach_port_t	task = mach_task_self();
	kern_return_t	kr;
	unsigned	i;

	names[0] = 1;					/* the lowest */
	names[1] = (1U << MACH_PORT_GEN_BITS) - 1;	/* the highest */
	port = arm_own_port(44);
	if (port == MACH_PORT_NULL)
		return 0;
	for (i = 0; i < 2; i++) {
		if (!a44_refused("mach_port_allocate_name()", names[i],
				 mach_port_allocate_name(task,
							 MACH_PORT_RIGHT_RECEIVE,
							 names[i])))
			return 0;
		if (!a44_refused("mach_port_insert_right()", names[i],
				 mach_port_insert_right(task, names[i], port,
							MACH_MSG_TYPE_MAKE_SEND)))
			return 0;
		if (!a44_refused("mach_port_rename()", names[i],
				 mach_port_rename(task, port, names[i])))
			return 0;
	}

	/* The lowest index that can be reached is still a name to ask for. */
	valid = 1U << MACH_PORT_GEN_BITS;
	kr = mach_port_allocate_name(task, MACH_PORT_RIGHT_RECEIVE, valid);
	if (kr == KERN_SUCCESS)
		(void) mach_port_destroy(task, valid);
	else if (kr != KERN_NAME_EXISTS) {
		printf("act_test: [44] the lowest index that can be reached, name "
		       "0x%x, answered 0x%x — WRONG (#880)\n", (unsigned) valid,
		       (int) kr);
		return 0;
	}
	(void) mach_port_destroy(task, port);
	printf("act_test: [44] names 0x%x and 0x%x refused by all three routes, "
	       "and index 1 still a name to ask for — OK\n", (unsigned) names[0],
	       (unsigned) names[1]);
	return 1;
}

/*
 * Arm forty-five (#881): a message taken off a port wakes a sender parked on
 * it, by the hot path too.  A port with a limit of one, a server parked by the
 * hot path, and a thread that sends two messages: the first is handed to the
 * server and fills the count, the second parks until the server runs.  With no
 * wakeup it stays parked on a port with room.
 *
 * So the server must not run in between, and left to itself it does, at one
 * processor as at more: this arm said NOT ASKED in every boot but over a widen
 * that held the server in the kernel (#1123).  Suspending it would not do: a
 * suspended thread takes its message and stops on its way out.  So it is given
 * the worst priority that a timesharing thread can have, and every processor
 * has a thread that never sleeps, until the sender is seen parked.
 *
 * The second send has no timeout, and that is the point of it.  A timeout would
 * end the wait, and ipc_mqueue_send() goes round once more when it does, finds
 * the room, delivers and answers success: a lost wakeup would cost half a second
 * and show in no answer.  So this thread is what times it, and the port's death
 * is what lets it go.
 *
 * Two rounds, because the two questions get in each other's way.  In the second,
 * while the sender is parked, a kernel RPC with this port as its reply port: the
 * queue is empty and a sender is parked, which the hot path once asserted could
 * not be.  That reply makes no room, and a sender still parked after it is let go
 * by destroying the port.  But a server that has come back to the port by then
 * takes that reply as it would any message, the slow way, and that wakes the
 * sender, which then says nothing of the hot path's wakeup.  So the first round
 * makes no such call.
 *
 * The second makes eight such calls.  One for which there is no buffer in its
 * processor's cache goes the slow way, and never comes to the hot path's reply:
 * when there was one call in all, and it did, the arm said OK with #881's
 * assert put back (#1123).  And each answer is looked at: a server that was
 * still on its way to its receive as the first message came was not handed it,
 * it lies in the queue, and the call answers with it.  Such a round has asked
 * nothing, and is made again.
 *
 * So is one in which the server ran all the same.  It seldom does, and mostly
 * for a moment: it takes the first message in the kernel, which makes room, and
 * the sender, going on, has the processor back before the server has left it.
 * The second message is in then, and the sender waits for room at its third: so
 * a sender is parked where its second send has not come back, and one that is
 * seen to wait is not enough.  Where that comes as the calls are made, the
 * sender has gone on by the end of them, whether or not a call was answered
 * with one of its messages.  A kernel whose replies let a sender go has it so
 * in every round that has one parked, and five such rounds are WRONG where no
 * sender stayed: of five in a row one may have seen none parked, and with five
 * to be made in all the arm was NOT ASKED of that kernel.
 *
 * A limit of 0, which mach_port.defs rules out, is refused.
 */
#define	A45_RPC		4500
#define	A45_ONE		4501
#define	A45_TWO		4502
#define	A45_FIN		4503
#define	A45_NO_SUCH_ID	999999	/* the kernel answers it with MIG_BAD_ID */
#define	A45_RPCS	8	/* of them, to a port with a sender parked */
#define	A45_ROUNDS	10	/* of each question, until one has asked it */
#define	A45_ALL_GO	5	/* rounds that let a sender go, and it is so */
#define	A45_MISSED	(-1)	/* one that has not: no sender seen parked, */
#define	A45_QUEUED	(-2)	/* the first message was not handed over, or */
#define	A45_LET_GO	(-3)	/* the sender went on as the replies came */
#define	A45_NOT_BACK	(-1)	/* of the second send, until it has answered */
#define	A45_TIMEOUT	500
#define	A45_WORST	29	/* and usage makes no thread's worse */
#define	A45_HOLDERS	64	/* as many processors as the kernel has */
#define	A45_PARKED_MS	20000	/* how long it may stay parked (#1009: by the clock) */

static mach_port_t	a45_port;
static volatile mach_port_t a45_server_thread, a45_sender_thread;
static volatile mach_msg_return_t a45_second;
static volatile int	a45_second_next, a45_done;
static volatile int	a45_held;	/* the processors are not free */
static unsigned		a45_holders;	/* the threads of the last round */

/* One for each processor. */
static void *
a45_holder(void *arg)
{
	(void) arg;
	while (a45_held)
		__asm__ volatile("pause");
	return NULL;
}

/* The server's base priority from now on; what it was goes in *was. */
static kern_return_t
a45_server_base(int base, int *was)
{
	policy_timeshare_info_data_t	now;
	policy_timeshare_base_data_t	new;
	mach_msg_type_number_t		n = POLICY_TIMESHARE_INFO_COUNT;
	kern_return_t			kr;

	kr = thread_info(a45_server_thread, THREAD_SCHED_TIMESHARE_INFO,
			 (thread_info_t) &now, &n);
	if (kr != KERN_SUCCESS)
		return kr;
	*was = now.base_priority;
	new.base_priority = base;
	return thread_policy(a45_server_thread, POLICY_TIMESHARE,
			     (integer_t *) &new, POLICY_TIMESHARE_BASE_COUNT,
			     FALSE);
}

static void *
a45_server(void *arg)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;
	mach_msg_option_t	opt = MACH_RCV_MSG;
	mach_msg_size_t		size = 0;

	(void) arg;
	a45_server_thread = mach_thread_self();
	for (;;) {
		if (mach_msg(&m.h, opt, size, sizeof m, a45_port,
			     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)
		    != MACH_MSG_SUCCESS || m.h.msgh_id == A45_TWO)
			return NULL;
		if (m.h.msgh_id == A45_RPC) {
			m.h.msgh_bits = MACH_MSGH_BITS(
			    MACH_MSGH_BITS_REMOTE(m.h.msgh_bits), 0);
			m.h.msgh_size = sizeof m.h;
			m.h.msgh_local_port = MACH_PORT_NULL;
			m.h.msgh_id = A45_RPC + 100;
			size = sizeof m.h;
			opt = MACH_SEND_MSG | MACH_RCV_MSG;
		} else {
			size = 0;
			opt = MACH_RCV_MSG;
		}
	}
}

static mach_msg_return_t
a45_send(int id, mach_msg_option_t option, mach_msg_timeout_t timeout)
{
	mach_msg_header_t	h;

	h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	h.msgh_size = sizeof h;
	h.msgh_remote_port = a45_port;
	h.msgh_local_port = MACH_PORT_NULL;
	h.msgh_reserved = 0;
	h.msgh_id = id;
	return mach_msg(&h, MACH_SEND_MSG | option, sizeof h, 0, MACH_PORT_NULL,
			timeout, MACH_PORT_NULL);
}

static void *
a45_sender(void *arg)
{
	(void) arg;
	a45_sender_thread = mach_thread_self();
	(void) a45_send(A45_ONE, MACH_SEND_TIMEOUT, 0);
	a45_second_next = 1;
	a45_second = a45_send(A45_TWO, 0, 0);
	(void) a45_send(A45_FIN, MACH_SEND_TIMEOUT, A45_TIMEOUT);
	a45_done = 1;
	return NULL;
}

/* The answer to a combined call to `dest', received on `rcv', and its id. */
static mach_msg_return_t
a45_rpc(mach_port_t dest, mach_port_t rcv, int id, int *answered)
{
	union {
		mach_msg_header_t	h;
		char			bytes[128];
	} m;
	mach_msg_return_t	mr;

	m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
				       MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.h.msgh_size = sizeof m.h;
	m.h.msgh_remote_port = dest;
	m.h.msgh_local_port = rcv;
	m.h.msgh_reserved = 0;
	m.h.msgh_id = id;
	mr = mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof m.h, sizeof m,
		      rcv, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	*answered = m.h.msgh_id;
	return mr;
}

/*
 * Whether the sender waits for room at its second send.  That it has not come
 * back is read last: it waited there, then, when it was seen to wait.
 */
static int
a45_sender_parked(void)
{
	struct thread_basic_info	info;
	mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;

	return a45_second_next &&
	       thread_info(a45_sender_thread, THREAD_BASIC_INFO,
			   (thread_info_t) &info, &n) == KERN_SUCCESS &&
	       info.run_state == TH_STATE_WAITING &&
	       a45_second == A45_NOT_BACK;
}

/*
 * Answers 1 for a sender seen parked that went on, 0 for one that did not, and
 * for a round that has not asked, the `nth' of its question, one of the A45_
 * above.  `with_rpc' says which question it is.
 */
static int
a45_round(int with_rpc, int nth)
{
	mach_port_t		task = mach_task_self(), reply;
	mach_port_limits_t	l;
	mach_msg_return_t	mr = MACH_MSG_SUCCESS;
	pthread_t		server, sender, holder[A45_HOLDERS];
	kern_return_t		kr;
	unsigned		i, holders = 0, all = processors();
	int			parked = 0, gone = 0, ok = 1, base, unused;
	int			id, unasked = 0;
	struct act_window	held_w;

	a45_port = arm_own_port(45);
	reply = arm_own_port(45);
	if (a45_port == MACH_PORT_NULL || reply == MACH_PORT_NULL)
		return 0;

	l.mpl_qlimit = 0;
	kr = mach_port_set_attributes(task, a45_port, MACH_PORT_LIMITS_INFO,
				      (mach_port_info_t) &l,
				      MACH_PORT_LIMITS_INFO_COUNT);
	if (kr != KERN_INVALID_VALUE) {
		printf("act_test: [45] a limit of 0 answered 0x%x — WRONG\n",
		       (int) kr);
		return 0;
	}
	l.mpl_qlimit = 1;
	kr = mach_port_set_attributes(task, a45_port, MACH_PORT_LIMITS_INFO,
				      (mach_port_info_t) &l,
				      MACH_PORT_LIMITS_INFO_COUNT);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [45] a limit of 1 answered 0x%x — WRONG\n",
		       (int) kr);
		return 0;
	}

	a45_server_thread = a45_sender_thread = MACH_PORT_NULL;
	a45_second = A45_NOT_BACK;
	a45_second_next = a45_done = 0;
	if (pthread_create(&server, NULL, a45_server, NULL) != 0) {
		printf("act_test: [45] pthread_create failed — WRONG\n");
		return 0;
	}
	/* Until the server sits in a combined call, parked by the hot path. */
	for (i = 0; i < 3 && mr == MACH_MSG_SUCCESS; i++)
		mr = a45_rpc(a45_port, reply, A45_RPC, &id);
	if (mr != MACH_MSG_SUCCESS || !arm_thread_waiting(&a45_server_thread)) {
		printf("act_test: [45] the server did not come to wait: 0x%x — "
		       "WRONG\n", (int) mr);
		return 0;
	}

	/* From here the server does not run: see above. */
	kr = a45_server_base(A45_WORST, &base);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [45] the server's priority was refused: 0x%x "
		       "— WRONG\n", (int) kr);
		return 0;
	}
	a45_held = 1;
	while (holders < all && holders < A45_HOLDERS &&
	       pthread_create(&holder[holders], NULL, a45_holder, NULL) == 0)
		holders++;

	if (pthread_create(&sender, NULL, a45_sender, NULL) != 0) {
		a45_held = 0;
		printf("act_test: [45] pthread_create failed — WRONG\n");
		return 0;
	}
	for (i = 0; i < 4000 && !a45_done && !parked; i++) {
		parked = a45_sender_parked();
		if (!parked)	/* a tick: 4000 of them, 40 s (#1025) */
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_WAIT, 10);
	}
	if (with_rpc && parked) {
		/* Replies to this port, with the sender parked on it. */
		for (i = 0; i < A45_RPCS && ok && !unasked; i++) {
			mr = a45_rpc(task, a45_port, A45_NO_SUCH_ID, &id);
			if (mr == MACH_MSG_SUCCESS && id == A45_ONE)
				unasked = A45_QUEUED;
			else if (mr == MACH_MSG_SUCCESS &&
				 (id == A45_TWO || id == A45_FIN))
				unasked = A45_LET_GO;
			else if (mr != MACH_MSG_SUCCESS ||
				 id != A45_NO_SUCH_ID + 100) {
				printf("act_test: [45] a kernel RPC with this "
				       "reply port answered 0x%x, id %d — "
				       "WRONG (#881)\n", (int) mr, id);
				ok = 0;
			}
		}
		if (a45_sender_parked()) {
			(void) mach_port_destroy(task, a45_port);
			gone = 1;
		} else if (ok && !unasked)
			unasked = A45_LET_GO;
	}
	/* The server's turn, with the priority that it had. */
	a45_held = 0;
	(void) a45_server_base(base, &unused);

	/*
	 * #1009: the time by the clock, not 2000 waits of a tick, which since
	 * 963ca2cc last two.
	 */
	act_window_start(&held_w, 1);
	while (!a45_done && !act_window_over(&held_w, A45_PARKED_MS))
		act_window_wait(&held_w);

	if (!a45_done) {
		printf("act_test: [45] after %ld ms the sender stayed parked on "
		       "a port with room — WRONG (#881)\n", act_window_ms(&held_w));
		ok = 0;
		(void) mach_port_destroy(task, a45_port);
		gone = 1;
	} else if (a45_second != MACH_MSG_SUCCESS) {
		printf("act_test: [45] the second send answered 0x%x — WRONG "
		       "(#881)\n", (int) a45_second);
		ok = 0;
	}
	(void) pthread_join(sender, NULL);
	if (!gone)
		(void) mach_port_destroy(task, a45_port);
	(void) mach_port_destroy(task, reply);
	(void) pthread_join(server, NULL);
	for (i = 0; i < holders; i++)
		(void) pthread_join(holder[i], NULL);
	(void) mach_port_deallocate(task, a45_sender_thread);
	(void) mach_port_deallocate(task, a45_server_thread);
	a45_holders = holders;
	if (!ok)
		return 0;
	if (unasked)
		return unasked;
	if (!parked)
		return A45_MISSED;
	if (gone)
		printf("act_test: [45] a sender stayed parked through %d "
		       "kernel replies on its port, and the port's death let "
		       "it go, in round %d — OK\n", A45_RPCS, nth);
	else
		printf("act_test: [45] a sender parked by a message the hot path "
		       "held went on when it was taken, in round %d%s — OK\n",
		       nth, with_rpc ? " around a kernel RPC" : "");
	return 1;
}

/* One of the two questions, in rounds until one has asked it. */
static int
a45_ask(int with_rpc)
{
	int	missed = 0, queued = 0, let_go = 0, i, r;

	for (i = 1; i <= A45_ROUNDS && let_go < A45_ALL_GO; i++) {
		r = a45_round(with_rpc, i);
		if (r == 0 || r == 1)
			return r;
		missed += r == A45_MISSED;
		queued += r == A45_QUEUED;
		let_go += r == A45_LET_GO;
	}
	if (let_go == A45_ALL_GO) {
		printf("act_test: [45] in %d rounds a sender parked on a full "
		       "port went on as the kernel's replies came to it, and "
		       "in none did one stay — WRONG (#881)\n", let_go);
		return 0;
	}
	printf("act_test: [45] the sender%s, with %u threads on %u processors "
	       "to keep the server from running: in %d rounds not seen parked "
	       "%d, the first message in the queue %d, let go meanwhile %d — "
	       "NOT ASKED\n", with_rpc ? ", around a kernel RPC" : "",
	       a45_holders, processors(), A45_ROUNDS, missed, queued, let_go);
	return -1;
}

static int
arm_forty_five_parked_sender(void)
{
	int	alone, around;

	alone = a45_ask(0);
	if (alone == 0)
		return 0;
	around = a45_ask(1);
	if (around == 0)
		return 0;
	return (alone > 0 || around > 0) ? 1 : -1;
}

/*
 * Arm forty-six (#887): the flavor of an exception action.  It used to be
 * stored as given, and a state exception indexed a table with it.
 *
 * The four routines are asked for flavors below, inside and above the table,
 * with each behavior that carries state, and every answer is printed as read.
 * EXCEPTION_DEFAULT and a null port are asked too, since neither ever uses the
 * flavor and callers pass 0, THREAD_STATE_NONE and worse.  No exception is
 * raised here: with the refusal gone these answers change and nothing faults.
 */
#define	A46_MASK	EXC_MASK_SOFTWARE
#define	A46_ROUTINES	4

static const char *const a46_routine[A46_ROUTINES] = {
	"thread_set", "task_set", "thread_swap", "task_swap"
};
static const int	a46_outside[] = {
	-1, 0, THREAD_STATE_NONE, THREAD_STATE_NONE + 1, 99,
	0x7fffffff, -0x7fffffff - 1
};
static const int	a46_inside[] = {
	x86_64_THREAD_STATE, x86_64_FLOAT_STATE, x86_64_EXCEPTION_STATE
};

#define	A46_N(a)	(sizeof (a) / sizeof ((a)[0]))

static kern_return_t
a46_ask(unsigned routine, mach_port_t thread, mach_port_t port,
	exception_behavior_t behavior, thread_state_flavor_t flavor)
{
	exception_mask_t	masks[EXC_TYPES_COUNT];
	mach_port_t		ports[EXC_TYPES_COUNT];
	exception_behavior_t	behaviors[EXC_TYPES_COUNT];
	thread_state_flavor_t	flavors[EXC_TYPES_COUNT];
	mach_msg_type_number_t	n = EXC_TYPES_COUNT, i;
	kern_return_t		kr;

	switch (routine) {
	case 0:
		return thread_set_exception_ports(thread, A46_MASK, port,
						  behavior, flavor);
	case 1:
		return task_set_exception_ports(mach_task_self(), A46_MASK,
						port, behavior, flavor);
	case 2:
		kr = thread_swap_exception_ports(thread, A46_MASK, port,
						 behavior, flavor, masks, &n,
						 ports, behaviors, flavors);
		break;
	default:
		kr = task_swap_exception_ports(mach_task_self(), A46_MASK,
					       port, behavior, flavor, masks,
					       &n, ports, behaviors, flavors);
		break;
	}
	if (kr == KERN_SUCCESS)
		for (i = 0; i < n; i++)
			if (MACH_PORT_VALID(ports[i]))
				(void) mach_port_deallocate(mach_task_self(),
							    ports[i]);
	return kr;
}

/* One routine and one behavior: the numbers on one line, as they were read. */
static unsigned
a46_one_behavior(unsigned routine, mach_port_t thread, mach_port_t port,
		 exception_behavior_t behavior, const char *name)
{
	kern_return_t	kr;
	unsigned	i, bad = 0;

	printf("act_test: [46] %s, %s, outside:", a46_routine[routine], name);
	for (i = 0; i < A46_N(a46_outside); i++) {
		kr = a46_ask(routine, thread, port, behavior, a46_outside[i]);
		printf(" %d=0x%x", a46_outside[i], kr);
		bad += kr != KERN_INVALID_ARGUMENT;
	}
	printf(", inside:");
	for (i = 0; i < A46_N(a46_inside); i++) {
		kr = a46_ask(routine, thread, port, behavior, a46_inside[i]);
		printf(" %d=0x%x", a46_inside[i], kr);
		bad += kr != KERN_SUCCESS;
	}
	printf("\n");
	return bad;
}

/* What never uses the flavor takes any flavor. */
static unsigned
a46_flavor_unused(unsigned routine, mach_port_t thread, mach_port_t port)
{
	kern_return_t	kr;
	unsigned	i, bad = 0;

	for (i = 0; i < A46_N(a46_outside); i++) {
		kr = a46_ask(routine, thread, port, EXCEPTION_DEFAULT,
			     a46_outside[i]);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [46] %s, EXCEPTION_DEFAULT with "
			       "flavor %d answered 0x%x\n",
			       a46_routine[routine], a46_outside[i], kr);
			bad++;
		}
		kr = a46_ask(routine, thread, MACH_PORT_NULL, EXCEPTION_STATE,
			     a46_outside[i]);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [46] %s, a null port with flavor %d "
			       "answered 0x%x\n",
			       a46_routine[routine], a46_outside[i], kr);
			bad++;
		}
	}
	return bad;
}

static int
arm_forty_six_exception_flavor(void)
{
	mach_port_t	port, thread = mach_thread_self();
	unsigned	r, bad = 0;

	port = arm_own_port(46);
	if (port == MACH_PORT_NULL)
		return 0;

	for (r = 0; r < A46_ROUTINES; r++) {
		bad += a46_one_behavior(r, thread, port, EXCEPTION_STATE,
					"EXCEPTION_STATE");
		bad += a46_one_behavior(r, thread, port,
					EXCEPTION_STATE_IDENTITY,
					"EXCEPTION_STATE_IDENTITY");
		bad += a46_flavor_unused(r, thread, port);
	}

	(void) thread_set_exception_ports(thread, A46_MASK, MACH_PORT_NULL,
					  EXCEPTION_DEFAULT, THREAD_STATE_NONE);
	(void) task_set_exception_ports(mach_task_self(), A46_MASK,
					MACH_PORT_NULL, EXCEPTION_DEFAULT,
					THREAD_STATE_NONE);
	(void) mach_port_deallocate(mach_task_self(), thread);
	(void) mach_port_destroy(mach_task_self(), port);

	if (bad != 0) {
		printf("act_test: [46] %u answer(s) of the four routines are "
		       "not what the flavor asks for, a flavor outside the "
		       "table can reach an exception — WRONG (#887)\n", bad);
		return 0;
	}
	printf("act_test: [46] the four routines refuse a flavor with no state "
	       "for a behavior that sends one, and take any flavor where none "
	       "is used — OK\n");
	return 1;
}

/*
 * Arm forty-seven (#887): an exception whose state cannot be read gives back
 * the send right it took for the message.
 *
 * Only the message consumes that right.  When there is no state there is no
 * message, and each such exception used to leave one right behind, so that the
 * port's no-senders notification could never fire.  A thread registers flavor
 * 0 and faults, the exception goes on to the task's port, where the thread is
 * ended, and then every right this arm knows of goes.
 *
 * A healthy kernel refuses the flavor, so here the arm has nothing to ask:
 * ablations/887-flavor-not-refused.patch is what lets it run, and
 * 887-state-failure-keeps-the-right.patch, which goes further, what makes it
 * say WRONG.
 */
static mach_port_t		a47_port;
static mach_port_t		a47_thread;
static volatile kern_return_t	a47_set_kr = -1;
static volatile int		a47_set_done;

static void *
a47_victim(void *arg)
{
	(void) arg;
	a47_thread = mach_thread_self();
	a47_set_kr = thread_set_exception_ports(a47_thread,
						EXC_MASK_BAD_ACCESS, a47_port,
						EXCEPTION_STATE, 0);
	a47_set_done = 1;
	if (a47_set_kr == KERN_SUCCESS)
		(void) *(volatile unsigned long *) A32_PROBE;
	return NULL;
}

static int
arm_forty_seven_failed_state_gives_back(void)
{
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[1024];
	} req, ans;
	mach_port_t		kport, old;
	mach_msg_return_t	mr;
	kern_return_t		kr;
	pthread_t		victim;
	int			ok = 1;

	a47_port = arm_own_port(47);
	kport = arm_own_port(47);
	if (a47_port == MACH_PORT_NULL || kport == MACH_PORT_NULL)
		return 0;
	kr = task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS,
				      kport, EXCEPTION_DEFAULT,
				      THREAD_STATE_NONE);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [47] task_set_exception_ports answered 0x%x "
		       "— WRONG\n", kr);
		return 0;
	}

	arm_forty_seven_armed = 1;
	if (pthread_create(&victim, NULL, a47_victim, NULL) != 0) {
		printf("act_test: [47] pthread_create failed — WRONG\n");
		ok = 0;
	}
	while (ok && !a47_set_done)
		(void) thread_switch(MACH_PORT_NULL,
				     SWITCH_OPTION_DEPRESS, 1);

	if (ok && a47_set_kr == KERN_SUCCESS) {
		mr = mach_msg(&req.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			      sizeof req, kport, 5000, MACH_PORT_NULL);
		if (mr == MACH_MSG_SUCCESS) {
			(void) exc_server(&req.h, &ans.h);
			(void) mach_msg(&ans.h,
					MACH_SEND_MSG | MACH_SEND_TIMEOUT,
					ans.h.msgh_size, 0, MACH_PORT_NULL, 0,
					MACH_PORT_NULL);
		}
		if (mr != MACH_MSG_SUCCESS || !arm_forty_seven_task_seen) {
			printf("act_test: [47] the fault did not reach the "
			       "task's port: 0x%x, seen %d — WRONG\n",
			       (int) mr, arm_forty_seven_task_seen);
			ok = 0;
		}
	}
	arm_forty_seven_armed = 0;
	(void) task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS,
					MACH_PORT_NULL, EXCEPTION_DEFAULT,
					THREAD_STATE_NONE);
	(void) mach_port_destroy(mach_task_self(), kport);
	if (a47_thread != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), a47_thread);

	if (ok && a47_set_kr != KERN_SUCCESS) {
		printf("act_test: [47] flavor 0 was refused, 0x%x, so no "
		       "exception can fail to read its state — NOT ASKED\n",
		       a47_set_kr);
		(void) mach_port_destroy(mach_task_self(), a47_port);
		return -1;
	}
	if (!ok) {
		(void) mach_port_destroy(mach_task_self(), a47_port);
		return 0;
	}

	/*
	 * The thread is gone, and its exception port with it, once it has
	 * been reaped: the one right left is this arm's, and when that goes
	 * the notification comes.  Until the thread is reaped the kernel holds
	 * a right of its own, so the wait is a long one and only its end says
	 * anything.
	 */
	kr = mach_port_request_notification(mach_task_self(), a47_port,
					    MACH_NOTIFY_NO_SENDERS, 0, a47_port,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE, &old);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [47] the request answered 0x%x — WRONG\n",
		       kr);
		(void) mach_port_destroy(mach_task_self(), a47_port);
		return 0;
	}
	(void) mach_port_deallocate(mach_task_self(), a47_port);
	mr = mach_msg(&req.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof req,
		      a47_port, 5000, MACH_PORT_NULL);
	(void) mach_port_destroy(mach_task_self(), a47_port);
	if (mr != MACH_MSG_SUCCESS || req.h.msgh_id != MACH_NOTIFY_NO_SENDERS) {
		printf("act_test: [47] no no-senders notification in 5 s, 0x%x: "
		       "the failed exception kept a send right nobody can "
		       "give back — WRONG (#887)\n", (int) mr);
		return 0;
	}
	printf("act_test: [47] an exception that could not read its state gave "
	       "its send right back: the notification came — OK\n");
	return 1;
}

/*
 * Arm sixty (#892): a handler that asks for a thread's state is shown that
 * state, whatever its port is made of.
 *
 * Until #1053 the kernel had two ways of raising an exception with a state.  To
 * a port with a subsystem whose receiver it took for a server in its own address
 * space it sent the thread's saved trap frame as it lay, where an
 * x86_64_THREAD_STATE was asked for, and it would have had the answer written
 * into that frame.  Any task can give a port a subsystem; all that was left was
 * the look at the receiver, a union read after the port's lock was gone.
 *
 * Here a thread faults with two such ports behind it, its own and its task's,
 * both registered for EXCEPTION_STATE.  Each has to be shown rip and rsp as the
 * thread had them at the load that faulted, a60_load in preserved.S.  Its own
 * answers with a failure, so that nothing of the answer reaches the thread and
 * the task's is asked, which has the thread ended before it answers the same.
 */
#define	A60_STATE_ID	2402	/* exception_raise_state, exc.defs */

extern void	a60_fault(vm_offset_t where, unsigned long *rsp);
extern char	a60_load[];

static mach_port_t		a60_port;
static mach_port_t		a60_thread;
static volatile kern_return_t	a60_set_kr = -1;
static unsigned long		a60_rsp;

static void *
a60_victim(void *arg)
{
	(void) arg;
	a60_thread = mach_thread_self();
	a60_set_kr = thread_set_exception_ports(a60_thread,
						EXC_MASK_BAD_ACCESS, a60_port,
						EXCEPTION_STATE,
						x86_64_THREAD_STATE);
	if (a60_set_kr == KERN_SUCCESS)
		a60_fault(A32_PROBE, &a60_rsp);
	return NULL;
}

/* A port on the subsystem, with a send right to register. */
static mach_port_t
a60_port_on(mach_port_t subsys)
{
	mach_port_t	port = MACH_PORT_NULL;
	kern_return_t	kr;

	kr = mach_port_allocate_subsystem(mach_task_self(), subsys, &port);
	if (kr == KERN_SUCCESS)
		kr = mach_port_insert_right(mach_task_self(), port, port,
					    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS)
		printf("act_test: [60] a port on the subsystem answered 0x%x — "
		       "WRONG\n", kr);
	return kr == KERN_SUCCESS ? port : MACH_PORT_NULL;
}

/* One of the two ports is asked: is it shown the state the thread had? */
static int
a60_shown_the_state(mach_port_t port, const char *whose, int last)
{
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[1024];
	} req, ans;
	const struct x86_64_thread_state *s = &arm_sixty_shown.state;
	mach_msg_return_t	mr;

	mr = mach_msg(&req.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof req,
		      port, 5000, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS || req.h.msgh_id != A60_STATE_ID) {
		printf("act_test: [60] the %s's port got 0x%x, id %d, not "
		       "exception_raise_state (the set answered 0x%x) — WRONG "
		       "(#892)\n", whose, (int) mr,
		       mr == MACH_MSG_SUCCESS ? req.h.msgh_id : -1,
		       (int) a60_set_kr);
		return 0;
	}
	arm_sixty_shown.count = 0;
	(void) exc_server(&req.h, &ans.h);
	if (last)
		(void) thread_terminate(a60_thread);
	(void) mach_msg(&ans.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
			ans.h.msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);

	if (arm_sixty_shown.flavor != x86_64_THREAD_STATE
	    || arm_sixty_shown.count != x86_64_THREAD_STATE_COUNT
	    || s->rip != (unsigned long) a60_load || s->rsp != a60_rsp) {
		printf("act_test: [60] the %s's port was shown flavor %d, %u "
		       "words, rip 0x%lx and rsp 0x%lx, where the thread "
		       "faulted at 0x%lx with 0x%lx — WRONG (#892)\n", whose,
		       arm_sixty_shown.flavor, arm_sixty_shown.count,
		       (unsigned long) s->rip, (unsigned long) s->rsp,
		       (unsigned long) a60_load, a60_rsp);
		return 0;
	}
	return 1;
}

static int
arm_sixty_handler_shown_the_state(void)
{
	struct rpc_subsystem	desc;
	mach_port_t		subsys = MACH_PORT_NULL, tport = MACH_PORT_NULL;
	kern_return_t		kr;
	pthread_t		victim;
	unsigned		i;
	int			ok = 1;

	for (i = 0; i < sizeof desc; i++)
		((volatile char *) &desc)[i] = 0;
	desc.base_addr = (vm_address_t) &desc;
	kr = mach_subsystem_create(mach_task_self(), (user_subsystem_t) &desc,
				   (mach_msg_type_number_t) sizeof desc,
				   &subsys);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [60] mach_subsystem_create answered 0x%x — "
		       "WRONG\n", kr);
		return 0;
	}
	a60_port = a60_port_on(subsys);
	if (a60_port != MACH_PORT_NULL)
		tport = a60_port_on(subsys);
	if (tport == MACH_PORT_NULL)
		ok = 0;
	if (ok) {
		kr = task_set_exception_ports(mach_task_self(),
					      EXC_MASK_BAD_ACCESS, tport,
					      EXCEPTION_STATE,
					      x86_64_THREAD_STATE);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [60] task_set_exception_ports "
			       "answered 0x%x — WRONG\n", kr);
			ok = 0;
		}
	}
	arm_sixty_armed = 1;
	if (ok && pthread_create(&victim, NULL, a60_victim, NULL) != 0) {
		printf("act_test: [60] pthread_create failed — WRONG\n");
		ok = 0;
	}

	if (ok) {
		ok = a60_shown_the_state(a60_port, "thread", 0);
		ok = a60_shown_the_state(tport, "task", 1) && ok;
	}

	arm_sixty_armed = 0;
	(void) task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS,
					MACH_PORT_NULL, EXCEPTION_DEFAULT,
					THREAD_STATE_NONE);
	if (a60_thread != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), a60_thread);
	if (a60_port != MACH_PORT_NULL)
		(void) mach_port_destroy(mach_task_self(), a60_port);
	if (tport != MACH_PORT_NULL)
		(void) mach_port_destroy(mach_task_self(), tport);
	(void) mach_port_deallocate(mach_task_self(), subsys);

	if (ok)
		printf("act_test: [60] a thread's port and its task's, both on "
		       "a subsystem, were shown where it faulted, rip 0x%lx and "
		       "rsp 0x%lx — OK (#892)\n", (unsigned long) a60_load,
		       a60_rsp);
	return ok;
}

/*
 * ── Arm sixty-seven: a thread in a system call has the registers that it is
 * given, and is read as having those that it has (#1198) ──
 *
 * thread_set_state() of a thread asleep in a receive answered KERN_SUCCESS, and
 * thread_get_state() read the registers back: and the thread came out of its
 * call with three of them, rip, rflags and rsp, which are all that SYSRET takes
 * from its frame.  And of those the call destroys, thread_get_state() answered
 * what the thread's last trap had left there.
 *
 * So a thread makes the same call four times, by a SYSCALL of its own
 * (preserved.S), and has every register looked at when it is back:
 *
 *   1. it sleeps in it, is given fifteen registers and its %rsp, and then the
 *	message: it comes back with all of them but rax, the call's answer;
 *   2. it sleeps in it, is suspended and aborted, and is given them on its way
 *	out, where rax has the answer and can be given too, as Mach's manual has
 *	a signal delivered (suspend, abort, set the state, resume);
 *   3. it sleeps in it and nobody gives it any, and
 *   4. it does not sleep: the call destroys what the contract says, clears it,
 *	and preserves the rest, and the calls before have left nothing behind.
 */
#define	A67_CALLS	4
#define	A67_NUMBER	(SYSCALL_MACH_BASE + 32)	/* a67_call()'s own */

extern void			a67_call(void);
extern char			a67_back[];
extern volatile unsigned long	a67_args[9];
extern volatile unsigned long	a67_got[16];
extern volatile unsigned long	a67_page, a67_rsp;

static struct {
	mach_port_t		port;
	volatile mach_port_t	thread;
	volatile int		call;		/* the one it is in */
	volatile int		back;		/* how many it is back from */
	vm_offset_t		pages;
	struct roomy_msg	msg;
	unsigned long		got[A67_CALLS][16];
}	a67;

/* struct x86_64_thread_state's first sixteen, as a67_got[] has them. */
static const char *const a67_name[16] = {
	"rax", "rbx", "rcx", "rdx", "rdi", "rsi", "rbp", "rsp",
	"r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"
};
#define	A67_RAX		0
#define	A67_RSP		7

static void *
a67_caller(void *arg)
{
	int	i, j;

	a67.thread = mach_thread_self();
	for (i = 0; i < A67_CALLS; i++) {
		a67_args[0] = (unsigned long) &a67.msg.h;
		a67_args[1] = i == A67_CALLS - 1
		    ? MACH_RCV_MSG | MACH_RCV_TIMEOUT : MACH_RCV_MSG;
		a67_args[3] = sizeof a67.msg;
		a67_args[4] = a67.port;
		/* rbx and r13 are read with options only; r12 is where to. */
		a67_args[6] = arm26_patterns[0];
		a67_args[7] = (unsigned long) &a67.msg.h;
		a67_args[8] = arm26_patterns[3];
		a67_page = a67.pages + i * vm_page_size;	/* a new one */
		a67.call = i + 1;
		a67_call();
		for (j = 0; j < 16; j++)
			a67.got[i][j] = a67_got[j];
		a67.back = i + 1;
	}
	return arg;
}

/* The caller asleep in its call number `call', as it is read there. */
static int
a67_asleep(int call, struct x86_64_thread_state *s)
{
	mach_msg_type_number_t	n;
	struct act_window	w;

	act_window_start(&w, 1);
	for (;;) {
		n = x86_64_THREAD_STATE_COUNT;
		if (a67.call == call && arm_thread_waiting(&a67.thread) &&
		    thread_get_state(a67.thread, x86_64_THREAD_STATE,
				     (thread_state_t) s, &n) == KERN_SUCCESS &&
		    s->rip == (unsigned long) a67_back)
			return 1;
		if (act_window_over(&w, ARM_WAITING_MS)) {
			printf("act_test: [67] the thread did not go to sleep "
			       "in its call %d — WRONG\n", call);
			return 0;
		}
		act_window_wait(&w);
	}
}

/* One of the sixteen against what it should be; how many are not, so far. */
static int
a67_same(const char *when, int reg, unsigned long is, unsigned long should)
{
	if (is == should)
		return 0;
	printf("act_test: [67] %s, %s is 0x%lx and not 0x%lx — WRONG (#1198)\n",
	       when, a67_name[reg], is, should);
	return 1;
}

/*
 * What a call leaves in the sixteen, for one that nobody has given any: `rax'
 * is for whoever asks to say, the call's number or its answer.
 */
static int
a67_as_the_contract(const char *when, const unsigned long *r, unsigned long rax,
		    unsigned long rflags)
{
	const unsigned long	should[16] = {
		rax, a67_args[6], (unsigned long) a67_back, 0,
		0, 0, arm26_patterns[1], a67_rsp,
		0, 0, 0, rflags,
		a67_args[7], a67_args[8], arm26_patterns[4], arm26_patterns[5]
	};
	int	j, bad = 0;

	for (j = 0; j < 16; j++)
		bad += a67_same(when, j, r[j], should[j]);
	return bad;
}

/*
 * The caller is given sixteen registers that nobody has, and read again: they
 * are there.  Its rip, its flags and its bases are left as they were.
 */
static int
a67_give(const char *when, struct x86_64_thread_state *s, unsigned long mark)
{
	struct x86_64_thread_state	is;
	unsigned long			*r = (unsigned long *) s;
	mach_msg_type_number_t		n = x86_64_THREAD_STATE_COUNT;
	kern_return_t			kr, krg;
	int				j, bad = 0;

	for (j = 0; j < 16; j++)
		if (j != A67_RSP)
			r[j] = mark + (j + 1) * 0x010101010101UL;
	r[A67_RSP] -= 512;
	kr = thread_set_state(a67.thread, x86_64_THREAD_STATE,
			      (thread_state_t) s, x86_64_THREAD_STATE_COUNT);
	krg = thread_get_state(a67.thread, x86_64_THREAD_STATE,
			       (thread_state_t) &is, &n);
	if (kr != KERN_SUCCESS || krg != KERN_SUCCESS) {
		printf("act_test: [67] %s, thread_set_state() answered 0x%x "
		       "and thread_get_state() 0x%x — WRONG\n", when, kr, krg);
		return 1;
	}
	for (j = 0; j < 16; j++)
		bad += a67_same(when, j, ((unsigned long *) &is)[j], r[j]);
	return bad;
}

/* It has come back from `calls' of them, given its time. */
static int
a67_came_back(int calls)
{
	struct act_window	w;

	act_window_start(&w, RING_NAP_MS);
	while (a67.back < calls && !act_window_spent(&w, RING_BACK_MS))
		(void) act_window_nap(&w);
	if (a67.back < calls)
		printf("act_test: [67] the thread did not come back from its "
		       "call %d — WRONG\n", calls);
	return a67.back >= calls;
}

static void
a67_send(void)
{
	mach_msg_header_t	m;

	memset(&m, 0, sizeof m);
	m.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.msgh_size = sizeof m;
	m.msgh_remote_port = a67.port;
	(void) mach_msg(&m, MACH_SEND_MSG, sizeof m, 0, MACH_PORT_NULL,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

static int
arm_sixty_seven_registers_given_in_a_call(void)
{
	struct x86_64_thread_state	asleep, given[2];
	struct x86_64_exception_state	why;
	const unsigned long		*r;
	mach_msg_type_number_t		n;
	struct act_window		w;
	pthread_t			t;
	kern_return_t			kr;
	int				j, bad = 0;

	memset((void *) &a67, 0, sizeof a67);
	kr = vm_allocate(mach_task_self(), &a67.pages,
			 A67_CALLS * vm_page_size, TRUE);
	if (kr != KERN_SUCCESS || arm_ten_port(&a67.port, 1) != KERN_SUCCESS ||
	    pthread_create(&t, NULL, a67_caller, NULL) != 0) {
		printf("act_test: [67] no pages, port or thread — WRONG\n");
		return 0;
	}

	/* 1. Asleep in the call, and then the message. */
	if (!a67_asleep(1, &asleep))
		return 0;
	bad += a67_as_the_contract("read asleep in a call",
				   (unsigned long *) &asleep, A67_NUMBER,
				   asleep.rflags);
	n = x86_64_EXCEPTION_STATE_COUNT;
	kr = thread_get_state(a67.thread, x86_64_EXCEPTION_STATE,
			      (thread_state_t) &why, &n);
	if (kr != KERN_SUCCESS || why.trapno != x86_64_TRAP_NONE ||
	    why.err != 0 || why.faultvaddr != 0) {
		printf("act_test: [67] asleep in a call, thread_get_state() "
		       "answered 0x%x, that trap %lu brought it there, with "
		       "error 0x%lx at 0x%lx — WRONG (#1198)\n", kr,
		       (unsigned long) why.trapno, (unsigned long) why.err,
		       (unsigned long) why.faultvaddr);
		bad++;
	}
	given[0] = asleep;
	bad += a67_give("given asleep in a call", &given[0],
			0x6701000000000000UL);
	a67_send();
	if (!a67_came_back(1))
		return 0;
	given[0].rax = MACH_MSG_SUCCESS;	/* the call's to say */
	r = (const unsigned long *) &given[0];
	for (j = 0; j < 16; j++)
		bad += a67_same("back from the call it was given them in", j,
				a67.got[0][j], r[j]);

	/* 2. On its way out, with the call's answer. */
	if (!a67_asleep(2, &asleep))
		return 0;
	bad += a67_as_the_contract("read asleep in the call after",
				   (unsigned long *) &asleep, A67_NUMBER,
				   asleep.rflags);
	(void) thread_suspend(a67.thread);
	(void) thread_abort(a67.thread);
	act_window_start(&w, RING_NAP_MS);
	do {	/* until it is on its way out, where the answer is */
		(void) act_window_nap(&w);
		n = x86_64_THREAD_STATE_COUNT;
		kr = thread_get_state(a67.thread, x86_64_THREAD_STATE,
				      (thread_state_t) &asleep, &n);
	} while (kr == KERN_SUCCESS && asleep.rax == A67_NUMBER &&
		 !act_window_spent(&w, RING_BACK_MS));
	bad += a67_as_the_contract("read on its way out of an aborted call",
				   (unsigned long *) &asleep,
				   MACH_RCV_INTERRUPTED, asleep.rflags);
	given[1] = asleep;
	bad += a67_give("given on its way out of a call", &given[1],
			0x6702000000000000UL);
	(void) thread_resume(a67.thread);
	if (!a67_came_back(2))
		return 0;
	r = (const unsigned long *) &given[1];
	for (j = 0; j < 16; j++)
		bad += a67_same("back from the call it was given them on its "
				"way out of", j, a67.got[1][j], r[j]);

	/* 3. and 4. Left alone: as every call is. */
	if (!a67_asleep(3, &asleep))
		return 0;
	a67_send();
	if (!a67_came_back(A67_CALLS))
		return 0;
	bad += a67_as_the_contract("back from a call that slept, and was left "
				   "alone", a67.got[2], MACH_MSG_SUCCESS,
				   asleep.rflags);
	bad += a67_as_the_contract("back from a call that did not sleep",
				   a67.got[3], MACH_RCV_TIMED_OUT,
				   a67.got[3][11]);

	(void) pthread_join(t, NULL);
	(void) mach_port_deallocate(mach_task_self(), a67.thread);
	(void) mach_port_destroy(mach_task_self(), a67.port);
	(void) vm_deallocate(mach_task_self(), a67.pages,
			     A67_CALLS * vm_page_size);
	if (bad != 0)
		return 0;
	printf("act_test: [67] a thread given its registers asleep in a call, "
	       "and on its way out of one, came back with them (r15 0x%lx, and "
	       "0x%lx with rax 0x%lx), and in a call is read as having what it "
	       "comes back with (#1198)\n", a67.got[0][15], a67.got[1][15],
	       a67.got[1][A67_RAX]);
	return 1;
}

/*
 * ── Arm sixty-eight: the address of a fault is the thread's own (#1198) ──
 *
 * x86_64_EXCEPTION_STATE is the one place with room for the whole address of a
 * page fault: the codes of an exception carry 32 bits.  The kernel read it from
 * CR2 when it was asked, which is the processor's, and has the last fault that
 * processor took, of anybody.  Here a thread faults above 4 GiB and waits for
 * its handler, which asks why it stopped over and over, with a fault of its own
 * before each time, and with a thread for each processor that does nothing but
 * fault.
 */
#define	A68_WHERE	(A32_PROBE + 0x12345678UL)	/* nobody's */
#define	A68_ROUNDS	32
#define	A68_NOISE	8	/* threads, at the most */
#define	A68_PAGES	64	/* a turn of theirs */

static struct {
	mach_port_t		port;
	volatile mach_port_t	thread;
	volatile kern_return_t	set_kr;
	volatile int		stop;
	volatile unsigned	faults;
}	a68;

static void *
a68_victim(void *arg)
{
	a68.thread = mach_thread_self();
	a68.set_kr = thread_set_exception_ports(a68.thread, EXC_MASK_BAD_ACCESS,
						a68.port, EXCEPTION_DEFAULT,
						THREAD_STATE_NONE);
	if (a68.set_kr == KERN_SUCCESS)
		(void) *(volatile unsigned long *) A68_WHERE;
	return arg;
}

/* Touch `pages' pages that nobody has; how many it touched. */
static unsigned
a68_fault(unsigned pages)
{
	vm_offset_t	where;
	unsigned	i;

	if (vm_allocate(mach_task_self(), &where, pages * vm_page_size, TRUE)
	    != KERN_SUCCESS)
		return 0;
	for (i = 0; i < pages; i++)
		*(volatile char *) (where + i * vm_page_size) = 1;
	(void) vm_deallocate(mach_task_self(), where, pages * vm_page_size);
	return pages;
}

static void *
a68_noise(void *arg)
{
	while (!a68.stop)
		(void) __sync_fetch_and_add(&a68.faults, a68_fault(A68_PAGES));
	return arg;
}

static int
arm_sixty_eight_the_address_of_its_own_fault(void)
{
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[1024];
	}	req;
	struct x86_64_exception_state	why;
	mach_msg_type_number_t		n;
	pthread_t			victim, noise[A68_NOISE];
	unsigned			cpus = processors(), made = 0, i;
	unsigned			own = 0, wrong = 0;
	unsigned long			other = 0;
	mach_msg_return_t		mr;
	kern_return_t			kr, bad_kr = KERN_SUCCESS;

	memset((void *) &a68, 0, sizeof a68);
	a68.set_kr = -1;
	if (arm_ten_port(&a68.port, 1) != KERN_SUCCESS ||
	    pthread_create(&victim, NULL, a68_victim, NULL) != 0) {
		printf("act_test: [68] no port or no thread — WRONG\n");
		return 0;
	}
	mr = mach_msg(&req.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof req,
		      a68.port, ARM_WAITING_MS, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS) {
		printf("act_test: [68] the thread's fault did not come to its "
		       "handler: 0x%x (the set answered 0x%x) — WRONG\n", mr,
		       a68.set_kr);
		return 0;
	}
	while (made < cpus && made < A68_NOISE &&
	       pthread_create(&noise[made], NULL, a68_noise, NULL) == 0)
		made++;
	for (i = 0; i < A68_ROUNDS; i++) {
		(void) nap(1);		/* the others', at one processor */
		own += a68_fault(1);
		n = x86_64_EXCEPTION_STATE_COUNT;
		kr = thread_get_state(a68.thread, x86_64_EXCEPTION_STATE,
				      (thread_state_t) &why, &n);
		if (kr != KERN_SUCCESS)
			bad_kr = kr;
		else if (why.trapno != 14 || why.faultvaddr != A68_WHERE) {
			other = why.faultvaddr;
			wrong++;
		}
	}
	a68.stop = 1;
	for (i = 0; i < made; i++)
		(void) pthread_join(noise[i], NULL);

	/* It is not let go on: the address is still nobody's. */
	(void) thread_terminate(a68.thread);
	(void) mach_port_deallocate(mach_task_self(), a68.thread);
	mach_msg_destroy(&req.h);
	(void) mach_port_destroy(mach_task_self(), a68.port);

	if (wrong != 0 || bad_kr != KERN_SUCCESS || own != A68_ROUNDS ||
	    made == 0) {
		printf("act_test: [68] a thread that faulted at 0x%lx was "
		       "asked why %u times, after %u faults of the asker's "
		       "and %u of %u other threads': %u answers were of "
		       "another fault, the last at 0x%lx (0x%x) — WRONG "
		       "(#1198)\n", (unsigned long) A68_WHERE, A68_ROUNDS,
		       own, a68.faults, made, wrong, other, bad_kr);
		return 0;
	}
	printf("act_test: [68] a thread that faulted at 0x%lx was asked why %u "
	       "times, after %u faults of the asker's and %u of %u other "
	       "threads', and answered with it each time (#1198)\n",
	       (unsigned long) A68_WHERE, A68_ROUNDS, own, a68.faults, made);
	return 1;
}

/*
 * ── Arm sixty-nine: a notice asked for and refused (#1199) ──
 *
 * mach_port_request_notification() takes a send-once right for the notice, and
 * when the request is refused the right goes as any send-once right does that is
 * not used: its port is told so, by MACH_NOTIFY_SEND_ONCE.  The trap gave it
 * back as a send right.  A port with a sender was left without one, and with a
 * send-once right nobody had; a port with none stopped a development kernel.  So
 * each request is made with a sender on the notice's port first, which the old
 * trap answers with wrong counts, and with none after.
 *
 * Nor was it looked at which right was given for the notice.  The trap took any,
 * and so did the message, whose stub looks at the type of a right that its
 * server is not told of, and did not at one that its client had to name.  So a
 * send right and a receive right are given too, and are left where they were.
 */
struct a69_way {
	const char		*what;
	mach_port_t		name;
	mach_msg_id_t		id;
	mach_port_mscount_t	sync;
	kern_return_t		answer;
};

static int
a69_status(mach_port_t port, mach_port_status_t *st)
{
	mach_msg_type_number_t	n = MACH_PORT_RECEIVE_STATUS_COUNT;

	return mach_port_get_attributes(mach_task_self(), port,
					MACH_PORT_RECEIVE_STATUS,
					(mach_port_info_t) st, &n)
	       == KERN_SUCCESS;
}

/* The request by its message, which libmach sends only where the trap cannot. */
#define	A69_REQUEST_ID	3214	/* mach_port_request_notification()'s */

static kern_return_t
a69_by_message(mach_port_t name, mach_msg_id_t id, mach_port_mscount_t sync,
	       mach_port_t notify, mach_msg_type_name_t type)
{
	static mach_port_t	reply;
	union {
		struct {
			mach_msg_header_t		h;
			mach_msg_body_t			b;
			mach_msg_port_descriptor_t	notify;
			NDR_record_t			ndr;
			mach_port_t			name;
			mach_msg_id_t			id;
			mach_port_mscount_t		sync;
		}	in;
		struct {
			mach_msg_header_t		h;
			NDR_record_t			ndr;
			kern_return_t			ret;
		}	refused;
		unsigned char			bytes[256];
	}	m;
	mach_msg_return_t	mr;

	if (reply == MACH_PORT_NULL)
		reply = mach_reply_port();
	memset((void *) &m, 0, sizeof m);
	m.in.h.msgh_bits = MACH_MSGH_BITS_COMPLEX |
			   MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					  MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.in.h.msgh_remote_port = mach_task_self();
	m.in.h.msgh_local_port = reply;
	m.in.h.msgh_id = A69_REQUEST_ID;
	m.in.b.msgh_descriptor_count = 1;
	m.in.notify.name = notify;
	m.in.notify.disposition = type;
	m.in.notify.type = MACH_MSG_PORT_DESCRIPTOR;
	m.in.ndr = NDR_record;
	m.in.name = name;
	m.in.id = id;
	m.in.sync = sync;
	/* As far as its last field, as MIG counts it: not the padding after. */
	mr = mach_msg(&m.in.h, MACH_SEND_MSG | MACH_RCV_MSG,
		      (char *) (&m.in.sync + 1) - (char *) &m, sizeof m, reply,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS)
		return mr;
	/* One that is taken answers with the right there was, and no code. */
	return m.in.h.msgh_bits & MACH_MSGH_BITS_COMPLEX ? KERN_SUCCESS :
							   m.refused.ret;
}

/* A port to be told on, with a sender or with none. */
static mach_port_t
a69_port(int arm, int held)
{
	mach_port_t	port = MACH_PORT_NULL;

	if (held)
		return arm_own_port(arm);
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &port) != KERN_SUCCESS)
		return MACH_PORT_NULL;
	return port;
}

/* One request, refused as `w' says, and its port as it was, told once. */
static int
a69_refused(const struct a69_way *w, int by_message, int held)
{
	union {
		mach_msg_header_t	h;
		unsigned char		bytes[256];
	}	m;
	mach_port_status_t	at, after;
	mach_port_t		notify, prev = MACH_PORT_NULL;
	mach_msg_return_t	mr;
	kern_return_t		kr;
	int			read;

	notify = a69_port(69, held);
	if (notify == MACH_PORT_NULL) {
		printf("act_test: [69] no port to be told on — WRONG\n");
		return 0;
	}
	memset((void *) &m, 0, sizeof m);
	memset((void *) &at, 0, sizeof at);
	memset((void *) &after, 0, sizeof after);
	kr = by_message ?
		a69_by_message(w->name, w->id, w->sync, notify,
			       MACH_MSG_TYPE_MAKE_SEND_ONCE) :
		syscall_mach_port_request_notification(mach_task_self(),
				w->name, w->id, w->sync, notify,
				MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
	read = a69_status(notify, &at);
	mr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m,
		      notify, 0, MACH_PORT_NULL);
	read = a69_status(notify, &after) && read;
	if (!read || kr != w->answer || at.mps_msgcount != 1 ||
	    mr != MACH_MSG_SUCCESS || m.h.msgh_id != MACH_NOTIFY_SEND_ONCE ||
	    after.mps_sorights != 0 || !after.mps_srights != !held) {
		/* Its rights stay as they are: a count is wrong by now. */
		printf("act_test: [69] %s, by %s, answered 0x%x: %u told, 0x%x "
		       "with id %d, then %u send-once rights and %s where %s "
		       "— WRONG (#1199)\n", w->what,
		       by_message ? "message" : "trap", kr, at.mps_msgcount,
		       mr, m.h.msgh_id, after.mps_sorights,
		       after.mps_srights ? "a sender" : "none",
		       held ? "one is held" : "nobody is");
		return 0;
	}
	(void) mach_port_destroy(mach_task_self(), notify);
	return 1;
}

/* One right that is no send-once right, not taken and left where it was. */
static int
a69_no_notice(const char *what, mach_msg_type_name_t type, int by_message,
	      mach_port_t name)
{
	mach_port_status_t	st;
	mach_port_type_t	has = 0;
	mach_port_t		notify, prev = MACH_PORT_NULL;
	kern_return_t		kr, answer;

	notify = arm_own_port(69);
	if (notify == MACH_PORT_NULL)
		return 0;
	answer = by_message ? MIG_TYPE_ERROR : KERN_INVALID_VALUE;
	kr = by_message ?
		a69_by_message(name, MACH_NOTIFY_DEAD_NAME, 0, notify, type) :
		syscall_mach_port_request_notification(mach_task_self(), name,
				MACH_NOTIFY_DEAD_NAME, 0, notify, type, &prev);
	memset((void *) &st, 0, sizeof st);
	if (kr != answer ||
	    mach_port_type(mach_task_self(), notify, &has) != KERN_SUCCESS ||
	    (has & MACH_PORT_TYPE_SEND_RECEIVE) != MACH_PORT_TYPE_SEND_RECEIVE ||
	    !a69_status(notify, &st) || !st.mps_srights ||
	    st.mps_sorights != 0 || st.mps_msgcount != 0) {
		printf("act_test: [69] %s for a notice, by %s, answered 0x%x: "
		       "the port is left as 0x%x, %u send-once rights, %u "
		       "messages — WRONG (#1199)\n", what,
		       by_message ? "message" : "trap", kr, has,
		       st.mps_sorights, st.mps_msgcount);
		return 0;
	}
	(void) mach_port_destroy(mach_task_self(), notify);
	return 1;
}

static int
arm_sixty_nine_a_notice_refused(void)
{
	mach_port_t	me = mach_task_self(), own, dead, gone;
	unsigned	asked = 0, i;
	int		held, by_message;

	own = arm_own_port(69);
	dead = arm_own_port(69);
	gone = arm_own_port(69);
	if (own == MACH_PORT_NULL || dead == MACH_PORT_NULL ||
	    gone == MACH_PORT_NULL ||
	    mach_port_mod_refs(me, dead, MACH_PORT_RIGHT_RECEIVE, -1)
	    != KERN_SUCCESS || mach_port_destroy(me, gone) != KERN_SUCCESS) {
		printf("act_test: [69] no names to ask about — WRONG\n");
		return 0;
	}
	{
		const struct a69_way	ways[] = {
			{ "a port dead by then, with no sync", dead,
			  MACH_NOTIFY_DEAD_NAME, 0, KERN_INVALID_ARGUMENT },
			{ "a name that is not there", gone,
			  MACH_NOTIFY_DEAD_NAME, 1, KERN_INVALID_NAME },
			{ "an id that is no notice's", own,
			  1, 0, KERN_INVALID_VALUE },
			{ "a port's destruction, with a sync", own,
			  MACH_NOTIFY_PORT_DESTROYED, 1, KERN_INVALID_VALUE },
			{ "no senders, of a send right", me,
			  MACH_NOTIFY_NO_SENDERS, 0, KERN_INVALID_RIGHT },
		};

		for (held = 1; held >= 0; held--)
			for (by_message = 0; by_message < 2; by_message++)
				for (i = 0; i < sizeof ways / sizeof ways[0];
				     i++, asked++)
					if (!a69_refused(&ways[i], by_message,
							 held))
						return 0;
	}
	if (!a69_no_notice("a send right", MACH_MSG_TYPE_COPY_SEND, 0, own) ||
	    !a69_no_notice("a send right made there", MACH_MSG_TYPE_MAKE_SEND,
			   0, own) ||
	    !a69_no_notice("a receive right", MACH_MSG_TYPE_MOVE_RECEIVE, 0,
			   own) ||
	    !a69_no_notice("a send right", MACH_MSG_TYPE_COPY_SEND, 1, own))
		return 0;
	(void) mach_port_deallocate(me, dead);
	(void) mach_port_destroy(me, own);
	printf("act_test: [69] %u requests for a notice refused, by the trap "
	       "and by the message, on a port with a sender and with none: "
	       "each told the port once and left its rights alone, and no "
	       "other right was taken for a notice (#1199)\n", asked);
	return 1;
}

/*
 * ── Arm seventy: a pager's call that fails, and its reply (#1199) ──
 *
 * memory_object_data_supply() and memory_object_change_attributes() take a port
 * to say on that they are done, and whoever calls them gives the right to it
 * back when they fail.  A supply refused for its arguments gave it back never,
 * by the trap.  Attributes refused were said to be changed, and a supply that
 * failed halfway said so, each with an error after: the right used by the reply
 * was given back again.  Here a pager of this program's own makes each call fail
 * the ways it can, by the trap and by the message, and reads its port after.
 *
 * The supply with no last page comes to its end past the first list of pages,
 * when the rest of them are looked for, and by the message it gives its memory
 * away: the kernel read the copy that was not made.
 */
/*
 * Where a supply's memory is: 🔴 a place of its own, far above what the kernel
 * gives to who asks for memory anywhere, for somebody always asks.  A thread
 * that has ended and that nobody has joined asks for the task's threads every
 * two seconds, and their names come in a page of this program's
 * (_pthread_only_thread_left()); the thread that maps the object goes on when
 * the object's attributes have come.  The hole of a supply with no last page
 * was among theirs, and the names were that page: the supply succeeded, and
 * took them from under the thread that read them, and the program died.  And
 * where a supply's memory had been, they were taken for memory that it had
 * kept.  Five boots of the 7904 of a merge test ended so.
 */
#define	A70_MEMORY	((vm_offset_t) 0x0000600000000000ULL)
#define	A70_MANY	24	/* pages: a list of a copy's has 20 */
#define	A70_SIZE	(4 * (A70_MANY + 1))	/* the object's, in pages */
#define	A70_INIT	2200	/* memory_object_init()'s, in memory_object.defs */
#define	A70_TERMINATED	2201
#define	A70_SUPPLIED	2207
#define	A70_CHANGED	2213

union a70_message {
	mach_msg_header_t	h;
	struct {	/* the supply's; the others are shorter */
		mach_msg_header_t		h;
		mach_msg_body_t			b;
		mach_msg_port_descriptor_t	control;
		NDR_record_t			ndr;
		vm_offset_t			offset;
		vm_size_t			length;
		kern_return_t			result;
		vm_offset_t			error_offset;
	}	in;
	unsigned char		bytes[512];
};

enum a70_step {
	A70_BAD_ATTRIBUTES, A70_ATTRIBUTES, A70_BAD_LOCK, A70_PAGE,
	A70_PAGE_AGAIN, A70_NO_LAST_PAGE, A70_STEPS
};

static const struct {
	const char	*what;
	kern_return_t	answer;		/* the trap's; the message has none */
	mach_msg_id_t	reply;		/* 0, if there is to be none */
	kern_return_t	result;		/* what a supply's reply says */
}	a70_steps[A70_STEPS] = {
	[A70_BAD_ATTRIBUTES] =	{ "attributes nobody has",
				  KERN_INVALID_ARGUMENT, 0, 0 },
	[A70_ATTRIBUTES] =	{ "attributes",
				  KERN_SUCCESS, A70_CHANGED, 0 },
	[A70_BAD_LOCK] =	{ "a page with a lock that is none",
				  KERN_INVALID_ARGUMENT, 0, 0 },
	[A70_PAGE] =		{ "a page",
				  KERN_SUCCESS, A70_SUPPLIED, KERN_SUCCESS },
	[A70_PAGE_AGAIN] =	{ "the same page again",
				  KERN_SUCCESS, A70_SUPPLIED,
				  KERN_MEMORY_PRESENT },
	[A70_NO_LAST_PAGE] =	{ "pages, the last not there",
				  KERN_SUCCESS, A70_SUPPLIED,
				  KERN_INVALID_ADDRESS },
};

static kern_return_t
a70_attributes(mach_port_t control, int strategy, int cached, int by_message,
	       mach_port_t reply)
{
	memory_object_attr_info_data_t	to;

	memset((void *) &to, 0, sizeof to);
	to.copy_strategy = strategy;
	to.cluster_size = vm_page_size;
	to.may_cache_object = cached;
	return by_message ?
		memory_object_change_attributes(control,
				MEMORY_OBJECT_ATTRIBUTE_INFO,
				(memory_object_info_t) &to,
				MEMORY_OBJECT_ATTR_INFO_COUNT, reply) :
		syscall_memory_object_change_attributes(control,
				MEMORY_OBJECT_ATTRIBUTE_INFO,
				(memory_object_info_t) &to,
				MEMORY_OBJECT_ATTR_INFO_COUNT, reply);
}

/* The call of `step', `turn' the pages of its own; 0 if it could not be made. */
static int
a70_call(enum a70_step step, unsigned turn, int by_message,
	 mach_port_t control, mach_port_t reply, kern_return_t *krp)
{
	vm_size_t	page = vm_page_size;
	vm_offset_t	data = A70_MEMORY, at = turn * page;
	unsigned	pages = 1;
	vm_prot_t	lock = VM_PROT_NONE;

	if (step == A70_BAD_ATTRIBUTES || step == A70_ATTRIBUTES) {
		*krp = a70_attributes(control, step == A70_ATTRIBUTES ?
				      MEMORY_OBJECT_COPY_DELAY : 99, FALSE,
				      by_message, reply);
		return 1;
	}
	if (step == A70_BAD_LOCK)
		lock = VM_PROT_ALL + 1;
	if (step == A70_NO_LAST_PAGE) {
		pages = A70_MANY;
		at = (4 + turn * A70_MANY) * page;
	}
	if (vm_allocate(mach_task_self(), &data, pages * page, FALSE)
	    != KERN_SUCCESS)
		return 0;
	memset((void *) data, 70, pages * page);
	if (pages > 1 && vm_deallocate(mach_task_self(),
				       data + (pages - 1) * page, page)
	    != KERN_SUCCESS)
		return 0;
	*krp = by_message ?
		memory_object_data_supply(control, at, data, pages * page,
					  TRUE, lock, FALSE, reply) :
		syscall_memory_object_data_supply(control, at, data,
						  pages * page, TRUE, lock,
						  FALSE, reply);
	if (*krp != KERN_SUCCESS) {
		(void) vm_deallocate(mach_task_self(), data, pages * page);
		return 1;
	}
	/* Taken, its memory is not here any more: all of it can be had again. */
	if (vm_allocate(mach_task_self(), &data, pages * page, FALSE)
	    != KERN_SUCCESS)
		return 0;
	(void) vm_deallocate(mach_task_self(), data, pages * page);
	return 1;
}

/* One step, its reply if it has one, and the port's rights as they were. */
static int
a70_step(enum a70_step step, unsigned turn, int by_message, int held,
	 mach_port_t control)
{
	union a70_message	m;
	mach_port_status_t	st;
	mach_port_t		reply;
	mach_msg_return_t	mr;
	kern_return_t		kr = KERN_FAILURE, answer;
	unsigned		replies = 0;
	mach_msg_id_t		id = 0;
	kern_return_t		result = 0;
	int			read;

	reply = a69_port(70, held);
	if (reply == MACH_PORT_NULL)
		return 0;
	if (!a70_call(step, turn, by_message, control, reply, &kr)) {
		printf("act_test: [70] %s, by %s: its memory could not be made, "
		       "or was kept (0x%x) — WRONG (#1199)\n",
		       a70_steps[step].what, by_message ? "message" : "trap",
		       kr);
		return 0;
	}
	for (;;) {
		memset((void *) &m, 0, sizeof m);
		mr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			      sizeof m, reply, 0, MACH_PORT_NULL);
		if (mr != MACH_MSG_SUCCESS)
			break;
		replies++;
		id = m.h.msgh_id;
		if (id == A70_SUPPLIED)
			result = m.in.result;
		mach_msg_destroy(&m.h);
	}
	/* A message to the kernel is answered for by the reply alone. */
	answer = by_message ? KERN_SUCCESS : a70_steps[step].answer;
	memset((void *) &st, 0, sizeof st);
	read = a69_status(reply, &st);
	if (!read || kr != answer || replies != (a70_steps[step].reply != 0) ||
	    id != a70_steps[step].reply || result != a70_steps[step].result ||
	    st.mps_sorights != 0 || !st.mps_srights != !held) {
		printf("act_test: [70] %s, by %s, answered 0x%x: %u replies, "
		       "the last %d with 0x%x, and %s of the port where %s — "
		       "WRONG (#1199)\n", a70_steps[step].what,
		       by_message ? "message" : "trap", kr, replies, id,
		       result, !read ? "no status" :
		       st.mps_srights ? "a sender" : "none",
		       held ? "one is held" : "nobody is");
		return 0;
	}
	(void) mach_port_destroy(mach_task_self(), reply);
	return 1;
}

/* vm_map() comes back when the pager has said its object's attributes. */
struct a70_mapping {
	mach_port_t	pager;
	vm_offset_t	where;
	kern_return_t	kr;
};

static void *
a70_mapper(void *v)
{
	struct a70_mapping	*p = v;

	p->kr = vm_map(mach_task_self(), &p->where, A70_SIZE * vm_page_size, 0,
		       TRUE, p->pager, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
		       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
	return 0;
}

static int
a70_mapped(pthread_t mapper, const struct a70_mapping *map)
{
	(void) pthread_join(mapper, 0);
	if (map->kr == KERN_SUCCESS)
		return 1;
	printf("act_test: [70] vm_map() of its own object answered 0x%x — "
	       "WRONG\n", map->kr);
	return 0;
}

static int
arm_seventy_a_pagers_call_fails(void)
{
	union a70_message	m;
	struct a70_mapping	map;
	pthread_t		mapper;
	mach_port_t		pager, control, reply;
	mach_msg_return_t	mr;
	mach_msg_id_t		first = 0;
	kern_return_t		kr;
	unsigned		turn = 0, calls = 0;
	int			held, by_message, step;

	pager = arm_own_port(70);
	reply = arm_own_port(70);
	if (pager == MACH_PORT_NULL || reply == MACH_PORT_NULL)
		return 0;
	map.pager = pager;
	map.where = 0;
	map.kr = KERN_FAILURE;
	if (pthread_create(&mapper, 0, a70_mapper, &map) != 0) {
		printf("act_test: [70] no thread to map the object — WRONG\n");
		return 0;
	}
	memset((void *) &m, 0, sizeof m);
	mr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, pager,
		      ARM_WAITING_MS, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS || m.h.msgh_id != A70_INIT ||
	    !MACH_PORT_VALID(m.in.control.name)) {
		printf("act_test: [70] an object of this program's own: its "
		       "pager was told 0x%x with id %d — WRONG\n", mr,
		       m.h.msgh_id);
		return 0;
	}
	control = m.in.control.name;

	for (held = 1; held >= 0; held--)
		for (by_message = 0; by_message < 2; by_message++, turn++)
			for (step = 0; step < A70_STEPS; step++, calls++)
				if (!a70_step((enum a70_step) step, turn,
					      by_message, held, control))
					return 0;
	if (!a70_mapped(mapper, &map))
		return 0;

	/*
	 * And the object goes as its attributes are changed: it is mapped
	 * nowhere, kept only because it may be, and then may not.  Its end is
	 * said to the pager, and the reply, after it, names no object.
	 */
	kr = a70_attributes(control, MEMORY_OBJECT_COPY_DELAY, TRUE, 0,
			    MACH_PORT_NULL);
	(void) vm_deallocate(mach_task_self(), map.where,
			     A70_SIZE * vm_page_size);
	if (kr == KERN_SUCCESS)
		kr = a70_attributes(control, MEMORY_OBJECT_COPY_DELAY, FALSE,
				    0, reply);
	memset((void *) &m, 0, sizeof m);
	mr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, pager,
		      0, MACH_PORT_NULL);
	first = m.h.msgh_id;
	mach_msg_destroy(&m.h);
	memset((void *) &m, 0, sizeof m);
	if (mr == MACH_MSG_SUCCESS)
		mr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			      sizeof m, reply, 0, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS || mr != MACH_MSG_SUCCESS ||
	    first != A70_TERMINATED || m.h.msgh_id != A70_CHANGED ||
	    m.in.control.name != MACH_PORT_NULL) {
		printf("act_test: [70] an object let go as it may not be kept: "
		       "0x%x, 0x%x, its pager told %d and the reply %d with "
		       "control 0x%x — WRONG (#1199)\n", kr, mr, first,
		       m.h.msgh_id, m.in.control.name);
		return 0;
	}
	(void) mach_port_deallocate(mach_task_self(), control);
	(void) mach_port_destroy(mach_task_self(), pager);
	(void) mach_port_destroy(mach_task_self(), reply);
	printf("act_test: [70] %u calls of a pager's, by the trap and by the "
	       "message, half of them to fail: each with the reply it should "
	       "have and its port's rights as they were, and a last one whose "
	       "object went with it (#1199)\n", calls);
	return 1;
}

/*
 * Arm fifty (#851): the holes in two structures any task can ask for about
 * itself.  They are filled field by field, and the holes used to bring back what
 * was on the kernel's stack.  The buffer starts as anything but zero, so a zero
 * there was written.
 */
static unsigned
a50_hole(const unsigned char *p, size_t from, size_t to, const char *what)
{
	size_t		i;
	unsigned	bad = 0;

	for (i = from; i < to; i++)
		if (p[i] != 0) {
			printf("act_test: [50] byte %u of %s, a hole, came back "
			       "as 0x%x\n", (unsigned) i, what, p[i]);
			bad++;
		}
	return bad;
}

#define	A50_END(type, field)						\
	(__builtin_offsetof(type, field) + sizeof (((type *) 0)->field))

static int
arm_fifty_holes_come_back_zero(void)
{
	static union {
		struct task_basic_info		t;
		vm_region_basic_info_data_t	r;
		unsigned char			b[256];
	} u;
	vm_address_t		addr = (vm_address_t) &u;
	vm_size_t		size = 0;
	mach_port_t		object = MACH_PORT_NULL;
	mach_msg_type_number_t	n;
	kern_return_t		kr;
	unsigned		i, bad = 0;

	for (i = 0; i < sizeof u; i++)
		u.b[i] = 0xa5;
	n = TASK_BASIC_INFO_COUNT;
	kr = task_info(mach_task_self(), TASK_BASIC_INFO,
		       (task_info_t) &u.t, &n);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [50] task_info answered 0x%x — WRONG\n", kr);
		return 0;
	}
	bad += a50_hole(u.b, A50_END(struct task_basic_info, suspend_count),
			__builtin_offsetof(struct task_basic_info, virtual_size),
			"task_basic_info");
	bad += a50_hole(u.b, A50_END(struct task_basic_info, policy),
			sizeof (struct task_basic_info), "task_basic_info");

	for (i = 0; i < sizeof u; i++)
		u.b[i] = 0xa5;
	n = VM_REGION_BASIC_INFO_COUNT;
	kr = vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO,
		       (vm_region_info_t) &u.r, &n, &object);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [50] vm_region answered 0x%x — WRONG\n", kr);
		return 0;
	}
	bad += a50_hole(u.b, A50_END(vm_region_basic_info_data_t, reserved),
			__builtin_offsetof(vm_region_basic_info_data_t, offset),
			"vm_region_basic_info");
	bad += a50_hole(u.b, A50_END(vm_region_basic_info_data_t,
				     user_wired_count),
			sizeof (vm_region_basic_info_data_t),
			"vm_region_basic_info");

	if (bad != 0) {
		printf("act_test: [50] %u byte(s) of holes came back from the "
		       "kernel not zero — WRONG (#851)\n", bad);
		return 0;
	}
	printf("act_test: [50] the holes in task_basic_info and "
	       "vm_region_basic_info came back zero — OK (#851)\n");
	return 1;
}

/*
 * Arm forty-eight (#889): thread_switch() with a hint, against the two paths
 * that take a thread's mutex and then its port's.  One thread asks for its
 * own port in a loop, and is the hint.  Then another thread makes thread after
 * thread and ends each, and each is the hint while it lives.  Both orders of
 * those two locks together sleep for ever, so what is asked is only that all of
 * it ends, and it is this thread, in neither of them, that says so.  At one
 * processor a tick between the two locks is enough, which is why the others
 * yield: a hint hands over the rest of the quantum.
 *
 * Every thread is made before anything starts, because this one could not make
 * another once it has stopped.  The stop does not stay with the two: libpthreads
 * calls task_threads() every two seconds for a thread waiting to be joined, that
 * takes the task's lock and then each thread's, and it sleeps behind them
 * holding the first.  thread_create() then asks for that lock for ever, in
 * ref_task_port_locked().
 *
 * 🔴 AND THE STOP REACHES THIS TASK'S IPC SPACE (#1148).  A task that reads
 * this one's names takes the space's lock and then each port's.  cap_test's
 * sweep of every task, the_task_receiving_on() (#926), does that from its arms
 * [44], [45] and [47]: it sleeps on the hint's port, holding the space.  Every
 * call of this thread's that names a port of its own then sleeps behind it.
 * The clock is such a call, a trap that translates its port's name here, and
 * so is printf(), a message to the console's port.  On #1025's union act_test
 * came to this arm before cap_test was done with its sweeps, and the line
 * that says the race stopped never came: 889-switch-hint-port-first was caught
 * in 1 boot of 8.
 *
 * So from the start of the race to its verdict this thread names no port of
 * its own:
 * - its time is the TSC's, at the rate the host gave before the race;
 * - its waits are thread_switch() with no hint;
 * - the line that says the race stopped is mach_print()'s, a trap that names
 *   no port.
 */
#define	A48_MS_SELF	2000
#define	A48_KILLS	32
#define	A48_MS_LIMIT	60000

static volatile mach_port_t	a48_hint;
static volatile int		a48_go, a48_kill_go, a48_stop;
static volatile int		a48_self_done, a48_switch_done, a48_kill_done;
static volatile unsigned	a48_selfs, a48_switches, a48_kills;

static void
a48_wait_for(volatile int *flag)
{
	while (!*flag)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
}

static void *
a48_self_loop(void *arg)
{
	mach_port_t	t;

	(void) arg;
	a48_hint = mach_thread_self();
	a48_wait_for(&a48_go);
	while (!a48_stop) {
		t = mach_thread_self();
		(void) mach_port_deallocate(mach_task_self(), t);
		a48_selfs++;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
	}
	a48_self_done = 1;
	return NULL;
}

static void *
a48_switch_loop(void *arg)
{
	(void) arg;
	a48_wait_for(&a48_go);
	while (!a48_stop) {
		(void) thread_switch(a48_hint, SWITCH_OPTION_NONE, 0);
		a48_switches++;
	}
	a48_switch_done = 1;
	return NULL;
}

static void
a48_spin(void)
{
	for (;;)
		__asm__ volatile ("pause");
}

static void *
a48_kill_loop(void *arg)
{
	struct x86_64_thread_state	state;
	thread_act_t			t;
	vm_address_t			stack = 0;
	mach_port_t			self = a48_hint;
	unsigned			i, round;

	(void) arg;
	a48_wait_for(&a48_kill_go);
	if (vm_allocate(mach_task_self(), &stack, vm_page_size, TRUE)
	    != KERN_SUCCESS)
		return NULL;
	for (i = 0; i < sizeof state; i++)
		((volatile char *) &state)[i] = 0;
	state.rip = (unsigned long) a48_spin;
	state.rsp = stack + vm_page_size - 24;
	state.rflags = 0x202;
	for (round = 0; round < A48_KILLS; round++) {
		if (thread_create(mach_task_self(), &t) != KERN_SUCCESS)
			break;
		if (thread_set_state(t, x86_64_THREAD_STATE,
				     (thread_state_t) &state,
				     x86_64_THREAD_STATE_COUNT) != KERN_SUCCESS ||
		    thread_resume(t) != KERN_SUCCESS) {
			(void) thread_terminate(t);
			(void) mach_port_deallocate(mach_task_self(), t);
			break;
		}
		a48_hint = t;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
		(void) thread_terminate(t);
		a48_hint = self;
		(void) mach_port_deallocate(mach_task_self(), t);
		a48_kills++;
	}
	(void) vm_deallocate(mach_task_self(), stack, vm_page_size);
	a48_kill_done = 1;
	return NULL;
}

/*
 * By the TSC, ms of it, or until done (#1148).  It was by the clock (#1009),
 * whose reading sleeps behind a stop that holds this task's space.  The rate is
 * the host's (HOST_TIME_INFO, #1024), asked before the race.
 *
 * A host that gives none has the waits counted, ms / 10 of them, each asked
 * for 10 ms, as before #1009.  A reading behind the one the wait began with, a
 * processor whose counter is behind another's, counts as no time gone.
 */
static uint64_t	a48_tsc_hz;

static void
a48_wait(volatile int *done, unsigned ms)
{
	uint64_t	t0, want;
	int64_t		gone;
	unsigned	i;

	if (a48_tsc_hz == 0) {
		for (i = 0; i < ms / 10 && (done == NULL || !*done); i++)
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_WAIT, 10);
		return;
	}
	want = a48_tsc_hz / 1000 * ms;
	t0 = __builtin_ia32_rdtsc();
	while (done == NULL || !*done) {
		gone = (int64_t) (__builtin_ia32_rdtsc() - t0);
		if (gone > 0 && (uint64_t) gone >= want)
			return;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
	}
}

static int
arm_forty_eight_hint_and_lock_order(void)
{
	pthread_t		self, sw, kill;
	host_time_info_data_t	ti;
	mach_msg_type_number_t	n = HOST_TIME_INFO_COUNT;
	mach_port_t		host = mach_host_self();
	static char		line[MACH_PRINT_MAX];

	/* #1148: the TSC's rate, asked before anything races. */
	if (host_info(host, HOST_TIME_INFO, (host_info_t) &ti, &n) ==
	    KERN_SUCCESS && n >= HOST_TIME_INFO_COUNT)
		a48_tsc_hz = (uint64_t) ti.tsc_hz_high << 32 | ti.tsc_hz_low;
	(void) mach_port_deallocate(mach_task_self(), host);
	if (pthread_create(&self, NULL, a48_self_loop, NULL) != 0) {
		printf("act_test: [48] pthread_create failed — WRONG\n");
		return 0;
	}
	while (a48_hint == MACH_PORT_NULL)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1);
	if (pthread_create(&sw, NULL, a48_switch_loop, NULL) != 0 ||
	    pthread_create(&kill, NULL, a48_kill_loop, NULL) != 0) {
		printf("act_test: [48] pthread_create failed — WRONG\n");
		a48_stop = a48_go = a48_kill_go = 1;
		return 0;
	}

	a48_go = 1;
	a48_wait(NULL, A48_MS_SELF);
	a48_kill_go = 1;
	a48_wait(&a48_kill_done, A48_MS_LIMIT);
	a48_stop = 1;
	a48_wait(&a48_switch_done, A48_MS_LIMIT / 4);
	a48_wait(&a48_self_done, A48_MS_LIMIT / 4);
	if (a48_tsc_hz == 0)
		mach_print("act_test: [48] the host gave no TSC rate: the waits "
			   "were counted, each asked for 10 ms (#1148)\n");

	if (!a48_kill_done || !a48_switch_done || !a48_self_done) {
		/* #1148: one line, whole, through no port of this task's. */
		(void) snprintf(line, sizeof line, "act_test: [48] hint against "
				"the lock order stopped: after %u hints, %u "
				"mach_thread_self() and %u of %d "
				"thread_terminate(), ended: killer %d, hint %d, "
				"self %d — WRONG (#889)\n", a48_switches,
				a48_selfs, a48_kills, A48_KILLS, a48_kill_done,
				a48_switch_done, a48_self_done);
		mach_print(line);
		return 0;
	}
	if (a48_kills != A48_KILLS || a48_switches == 0 || a48_selfs == 0) {
		printf("act_test: [48] %u hints, %u mach_thread_self() and %u of "
		       "%d thread_terminate(): the race was not run — WRONG\n",
		       a48_switches, a48_selfs, a48_kills, A48_KILLS);
		return 0;
	}
	printf("act_test: [48] %u hints against %u mach_thread_self() and %u "
	       "thread_terminate(), and all of it ended — OK (#889)\n",
	       a48_switches, a48_selfs, a48_kills);
	return 1;
}

/*
 * Arm forty-nine (#869): a port holds one reference on its subsystem, and gives
 * it back when it dies, once, however it dies.
 *
 * A port with a port-destroyed request does not die when it is destroyed: it
 * goes to its backup alive, and on the subsystem.  The release used to come
 * before that was known, so each such destroy released again, down to zero with
 * the creator's reference outstanding.  And the other ways to destroy a receive
 * right did not release at all.  The count is read at each step, and the
 * creator allocates on the subsystem after, through the trap, for cap_test's
 * reason in [10]: libmach's fallback would turn a refusal into a success on a
 * port with no subsystem.
 */
#define	A49_ROUNDS	3

static int
a49_count_is(mach_port_t subsys, unsigned want, const char *when)
{
	unsigned	have = 0;
	kern_return_t	kr;

	kr = urmach_subsystem_ref_count(subsys, &have);
	if (kr != KERN_SUCCESS || have != want) {
		printf("act_test: [49] %s: the count answered 0x%x, %u, where %u "
		       "was due — WRONG (#869)\n", when, kr, have, want);
		return 0;
	}
	return 1;
}

/* A port on the subsystem goes to its backup, comes back, and then dies. */
static int
a49_survives_a_destroy(mach_port_t subsys, unsigned base)
{
	struct {
		mach_msg_header_t		h;
		mach_msg_body_t			b;
		mach_msg_port_descriptor_t	d;
		unsigned char			rest[256];
	} n;
	mach_port_t		a = MACH_PORT_NULL, backup, old = MACH_PORT_NULL;
	mach_msg_return_t	mr;
	kern_return_t		kr;
	unsigned		i;
	int			ok = 1;

	backup = arm_own_port(49);
	if (backup == MACH_PORT_NULL)
		return 0;
	kr = mach_port_allocate_subsystem(mach_task_self(), subsys, &a);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [49] a port on the subsystem answered 0x%x — "
		       "WRONG\n", kr);
		(void) mach_port_destroy(mach_task_self(), backup);
		return 0;
	}

	for (i = 0; ok && i < A49_ROUNDS; i++) {
		kr = mach_port_request_notification(mach_task_self(), a,
						    MACH_NOTIFY_PORT_DESTROYED,
						    0, backup,
						    MACH_MSG_TYPE_MAKE_SEND_ONCE,
						    &old);
		if (kr != KERN_SUCCESS) {
			printf("act_test: [49] the request answered 0x%x — "
			       "WRONG\n", kr);
			ok = 0;
			break;
		}
		(void) mach_port_destroy(mach_task_self(), a);
		a = MACH_PORT_NULL;
		ok = a49_count_is(subsys, base + 1, "a port gone to its backup");
		mr = mach_msg(&n.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			      sizeof n, backup, 5000, MACH_PORT_NULL);
		if (mr != MACH_MSG_SUCCESS ||
		    n.h.msgh_id != MACH_NOTIFY_PORT_DESTROYED) {
			printf("act_test: [49] the backup got 0x%x, id %d — "
			       "WRONG\n", (int) mr, (int) n.h.msgh_id);
			ok = 0;
			break;
		}
		a = n.d.name;
	}
	if (a != MACH_PORT_NULL)
		(void) mach_port_destroy(mach_task_self(), a);
	(void) mach_port_destroy(mach_task_self(), backup);
	return ok;
}

/* The two ways that used not to release. */
static int
a49_other_deaths(mach_port_t subsys, unsigned base)
{
	struct {
		mach_msg_header_t		h;
		mach_msg_body_t			b;
		mach_msg_port_descriptor_t	d;
	} m;
	mach_port_t		a = MACH_PORT_NULL, q;
	mach_msg_return_t	mr;
	kern_return_t		kr;
	int			ok;

	kr = mach_port_allocate_subsystem(mach_task_self(), subsys, &a);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [49] a port on the subsystem answered 0x%x — "
		       "WRONG\n", kr);
		return 0;
	}
	(void) mach_port_mod_refs(mach_task_self(), a, MACH_PORT_RIGHT_RECEIVE,
				  -1);
	ok = a49_count_is(subsys, base, "after mach_port_mod_refs()");

	q = arm_own_port(49);
	if (q == MACH_PORT_NULL)
		return 0;
	kr = mach_port_allocate_subsystem(mach_task_self(), subsys, &a);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [49] a port on the subsystem answered 0x%x — "
		       "WRONG\n", kr);
		(void) mach_port_destroy(mach_task_self(), q);
		return 0;
	}
	m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX |
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.h.msgh_size = sizeof m;
	m.h.msgh_remote_port = q;
	m.h.msgh_local_port = MACH_PORT_NULL;
	m.h.msgh_id = 49;
	m.b.msgh_descriptor_count = 1;
	m.d.name = a;
	m.d.disposition = MACH_MSG_TYPE_MOVE_RECEIVE;
	m.d.type = MACH_MSG_PORT_DESCRIPTOR;
	mr = mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0,
		      MACH_PORT_NULL, 0, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS) {
		printf("act_test: [49] the send answered 0x%x — WRONG\n",
		       (int) mr);
		(void) mach_port_destroy(mach_task_self(), a);
		ok = 0;
	}
	(void) mach_port_destroy(mach_task_self(), q);
	return a49_count_is(subsys, base,
			    "after a destroyed message held the right") && ok;
}

static int
arm_forty_nine_subsystem_released_once(void)
{
	struct rpc_subsystem	desc;
	mach_port_t		subsys = MACH_PORT_NULL, probe = MACH_PORT_NULL;
	unsigned		i, base = 0;
	kern_return_t		kr;
	int			ok = 1;

	for (i = 0; i < sizeof desc; i++)
		((volatile char *) &desc)[i] = 0;
	desc.base_addr = (vm_address_t) &desc;
	kr = mach_subsystem_create(mach_task_self(), (user_subsystem_t) &desc,
				   (mach_msg_type_number_t) sizeof desc,
				   &subsys);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [49] mach_subsystem_create answered 0x%x — "
		       "WRONG\n", kr);
		return 0;
	}
	kr = urmach_subsystem_ref_count(subsys, &base);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [49] the count answered 0x%x — WRONG\n", kr);
		(void) mach_port_deallocate(mach_task_self(), subsys);
		return 0;
	}

	ok = a49_survives_a_destroy(subsys, base);

	/* The creator's reference has to be there, whatever the count says. */
	kr = syscall_mach_port_allocate_subsystem(mach_task_self(), subsys,
						  &probe);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [49] the creator can no longer allocate on "
		       "its subsystem: 0x%x — WRONG (#869)\n", kr);
		(void) mach_port_deallocate(mach_task_self(), subsys);
		return 0;
	}
	(void) mach_port_destroy(mach_task_self(), probe);
	if (!ok) {
		(void) mach_port_deallocate(mach_task_self(), subsys);
		return 0;
	}

	ok = a49_count_is(subsys, base, "after the port died") &&
	    a49_other_deaths(subsys, base);
	(void) mach_port_deallocate(mach_task_self(), subsys);
	if (ok)
		printf("act_test: [49] a port's subsystem reference stayed "
		       "through %d destroys with a backup, and came back at its "
		       "death by each route: the count is %u again — OK (#869)\n",
		       A49_ROUNDS, base);
	return ok;
}

/*
 * Arm fifty-one (#868): a right given up is gone.
 *
 * One thread, and a fast RPC: a combined send and receive with COPY_SEND and
 * MAKE_SEND_ONCE, the shape of mach_msg's hot path.  Nobody serves the
 * destination, so the answer is put on the reply port first, by this thread.
 * After a few of those the right is given up, by each route that does not move
 * is_generation, and the RPC is asked again.  It must be refused.
 *
 * The one in the middle needs a second thread: a right deallocated between the
 * lock-free resolve's reading the name and its locking the port, in the window
 * ablations/868-widen-resolve.patch holds open, is what the resolve asks about
 * again with the ports locked.
 */
#define	A51_ID		5151	/* the message the widen waits for */
#define	A51_ROUNDS	6
#define	A51_NEW_PORTS	16

union a51_msg {
	mach_msg_header_t	h;
	unsigned char		b[256];
};

static volatile unsigned	a51_go, a51_done;
static volatile mach_port_t	a51_target;

static void
a51_zero(union a51_msg *m)
{
	unsigned	i;

	for (i = 0; i < sizeof *m; i++)
		m->b[i] = 0;
}

/* The answer an RPC will find, put there in advance. */
static void
a51_answer(mach_port_t reply, mach_msg_type_name_t how)
{
	union a51_msg	m;

	a51_zero(&m);
	m.h.msgh_bits = MACH_MSGH_BITS(how, 0);
	m.h.msgh_size = sizeof m.h;
	m.h.msgh_remote_port = reply;
	m.h.msgh_id = 50;
	(void) mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m.h, 0,
			MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

static mach_msg_return_t
a51_rpc(mach_port_t dest, mach_port_t reply, int id)
{
	union a51_msg	m;

	a51_zero(&m);
	m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
				       MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.h.msgh_size = sizeof m.h;
	m.h.msgh_remote_port = dest;
	m.h.msgh_local_port = reply;
	m.h.msgh_id = id;
	return mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof m.h,
			sizeof m, reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

static void
a51_drain(mach_port_t port)
{
	union a51_msg	m;

	while (mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m,
			port, 0, MACH_PORT_NULL) == MACH_MSG_SUCCESS)
		mach_msg_destroy(&m.h);
}

/* A right into a message, which stays queued on `to'. */
static mach_msg_return_t
a51_move(mach_port_t to, mach_port_t what, mach_msg_type_name_t how)
{
	struct {
		mach_msg_header_t		h;
		mach_msg_body_t			b;
		mach_msg_port_descriptor_t	d;
	} m;

	m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX |
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.h.msgh_size = sizeof m;
	m.h.msgh_remote_port = to;
	m.h.msgh_local_port = MACH_PORT_NULL;
	m.h.msgh_id = 51;
	m.b.msgh_descriptor_count = 1;
	m.d.name = what;
	m.d.disposition = how;
	m.d.type = MACH_MSG_PORT_DESCRIPTOR;
	return mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0,
			MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

/* Both rights work: two RPCs before one of them is given up. */
static int
a51_warm(mach_port_t dest, mach_port_t reply)
{
	mach_msg_return_t	mr;
	unsigned		i;

	for (i = 0; i < 2; i++) {
		a51_answer(reply, MACH_MSG_TYPE_MAKE_SEND);
		mr = a51_rpc(dest, reply, 51);
		if (mr != MACH_MSG_SUCCESS) {
			printf("act_test: [51] an RPC with both rights answered "
			       "0x%x — WRONG\n", (int) mr);
			return 0;
		}
	}
	return 1;
}

/* The same RPC after the right is gone, with its answer waiting. */
static int
a51_refused(mach_port_t dest, mach_port_t reply, const char *route)
{
	mach_msg_return_t	mr;

	a51_answer(reply, MACH_MSG_TYPE_MAKE_SEND);
	mr = a51_rpc(dest, reply, 51);
	printf("act_test: [51] %s: the RPC answered 0x%x\n", route, (int) mr);
	a51_drain(reply);
	if (mr != MACH_SEND_INVALID_DEST) {
		printf("act_test: [51] %s: a right given up went on working — "
		       "WRONG (#868)\n", route);
		return 0;
	}
	return 1;
}

static void *
a51_dealloc_thread(void *arg)
{
	unsigned	round;

	(void) arg;
	for (round = 1; round <= A51_ROUNDS; round++) {
		while (a51_go != round)
			(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE,
					     0);
		(void) mach_port_deallocate(mach_task_self(), a51_target);
		a51_done = round;
	}
	return NULL;
}

/* The route that is not a matter of order: deallocated during the resolve. */
static int
a51_during_the_resolve(mach_port_t reply)
{
	pthread_t		other;
	mach_msg_return_t	mr;
	mach_port_t		dest;
	unsigned		round;
	int			ok = 1;

	if (pthread_create(&other, NULL, a51_dealloc_thread, NULL) != 0) {
		printf("act_test: [51] pthread_create failed — WRONG\n");
		return 0;
	}
	for (round = 1; round <= A51_ROUNDS; round++) {
		dest = arm_own_port(51);
		if (dest == MACH_PORT_NULL)
			return 0;
		a51_target = dest;
		a51_answer(reply, MACH_MSG_TYPE_MAKE_SEND);
		a51_go = round;
		(void) a51_rpc(dest, reply, A51_ID);
		while (a51_done != round)
			(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE,
					     0);
		a51_answer(reply, MACH_MSG_TYPE_MAKE_SEND);
		mr = a51_rpc(dest, reply, 51);
		a51_drain(reply);
		if (mr != MACH_SEND_INVALID_DEST) {
			printf("act_test: [51] round %u: a right deallocated "
			       "during the resolve went on working, 0x%x — "
			       "WRONG (#868)\n", round, (int) mr);
			ok = 0;
		}
		(void) mach_port_destroy(mach_task_self(), dest);
	}
	(void) pthread_join(other, NULL);
	return ok;
}

/* The name turns dead, the port's memory is a new port, and the name is used. */
static int
a51_dead_name(mach_port_t reply)
{
	mach_port_t		fresh[A51_NEW_PORTS];
	mach_port_t		p, q;
	mach_port_status_t	status;
	mach_msg_type_number_t	n;
	mach_port_type_t	type = 0;
	unsigned		i, stray = 0;
	int			ok;

	p = arm_own_port(51);
	q = arm_own_port(51);
	if (p == MACH_PORT_NULL || q == MACH_PORT_NULL)
		return 0;
	if (a51_move(q, p, MACH_MSG_TYPE_MOVE_RECEIVE) != MACH_MSG_SUCCESS ||
	    !a51_warm(p, reply)) {
		printf("act_test: [51] the dead name could not be set up — "
		       "WRONG\n");
		return 0;
	}
	(void) mach_port_destroy(mach_task_self(), q);
	(void) mach_port_type(mach_task_self(), p, &type);
	for (i = 0; i < A51_NEW_PORTS; i++)
		fresh[i] = arm_own_port(51);

	ok = a51_refused(p, reply, "a name turned dead, its port's memory in use");
	for (i = 0; i < A51_NEW_PORTS; i++) {
		n = MACH_PORT_RECEIVE_STATUS_COUNT;
		if (fresh[i] != MACH_PORT_NULL &&
		    mach_port_get_attributes(mach_task_self(), fresh[i],
					     MACH_PORT_RECEIVE_STATUS,
					     (mach_port_info_t) &status,
					     &n) == KERN_SUCCESS &&
		    status.mps_msgcount != 0)
			stray++;
		if (fresh[i] != MACH_PORT_NULL)
			(void) mach_port_destroy(mach_task_self(), fresh[i]);
	}
	(void) mach_port_deallocate(mach_task_self(), p);
	if (stray != 0) {
		printf("act_test: [51] a dead name sent to %u port(s) nobody "
		       "named — WRONG (#868)\n", stray);
		return 0;
	}
	return ok;
}

static int
arm_fifty_one_rights_that_left(void)
{
	mach_port_t		task = mach_task_self();
	mach_port_t		reply, q, d, r;
	union a51_msg		m;
	mach_msg_return_t	mr;
	int			ok = 1;

	reply = arm_own_port(51);
	q = arm_own_port(51);
	d = arm_own_port(51);
	if (reply == MACH_PORT_NULL || q == MACH_PORT_NULL ||
	    d == MACH_PORT_NULL)
		return 0;

	/* MOVE_SEND of the last uref leaves a receive right. */
	if (!a51_warm(d, reply) ||
	    a51_move(q, d, MACH_MSG_TYPE_MOVE_SEND) != MACH_MSG_SUCCESS ||
	    !a51_refused(d, reply, "MOVE_SEND of the last uref"))
		ok = 0;
	a51_drain(d);

	/* ipc_kmsg_copyin_header() frees the entry of a moved destination. */
	r = arm_own_port(51);
	if (r == MACH_PORT_NULL ||
	    a51_move(q, r, MACH_MSG_TYPE_MOVE_RECEIVE) != MACH_MSG_SUCCESS ||
	    !a51_warm(r, reply))
		ok = 0;
	else {
		a51_zero(&m);
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND, 0);
		m.h.msgh_size = sizeof m.h;
		m.h.msgh_remote_port = r;
		m.h.msgh_id = 51;
		mr = mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
			      sizeof m.h, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
		if (mr != MACH_MSG_SUCCESS ||
		    !a51_refused(r, reply, "a destination moved in a header"))
			ok = 0;
	}

	ok = a51_dead_name(reply) && ok;
	ok = a51_during_the_resolve(reply) && ok;

	/*
	 * MOVE_RECEIVE on a send+receive entry leaves a send right.  What is
	 * asked of here is the reply, so the name to answer is the one that is
	 * left: a kernel that believed the old mapping would find that message.
	 */
	r = arm_own_port(51);
	(void) mach_port_insert_right(task, d, d, MACH_MSG_TYPE_MAKE_SEND);
	if (r == MACH_PORT_NULL || !a51_warm(d, r) ||
	    a51_move(q, r, MACH_MSG_TYPE_MOVE_RECEIVE) != MACH_MSG_SUCCESS) {
		ok = 0;
	} else {
		a51_answer(r, MACH_MSG_TYPE_COPY_SEND);
		mr = a51_rpc(d, r, 51);
		printf("act_test: [51] MOVE_RECEIVE of the reply: the RPC "
		       "answered 0x%x\n", (int) mr);
		if (mr != MACH_SEND_INVALID_REPLY) {
			printf("act_test: [51] a reply port given up went on "
			       "working — WRONG (#868)\n");
			ok = 0;
		}
	}

	(void) mach_port_destroy(task, q);
	(void) mach_port_destroy(task, d);
	(void) mach_port_destroy(task, reply);
	if (r != MACH_PORT_NULL)
		(void) mach_port_deallocate(task, r);
	if (ok)
		printf("act_test: [51] a right given up by each route was "
		       "refused on the next RPC — OK (#868)\n");
	return ok;
}

/*
 * Arm fifty-two (#414): a thread's FS base goes with it.
 *
 * thread_set_state() stored the base and nothing loaded it, so a thread pointer
 * set that way had no effect, and every thread ran with whatever the processor
 * held.  So: more threads than processors, each with a base of its own set by
 * the trap and a word of its own there, reading it through %fs across yields
 * and sleeps.  A thread that finds another's word has been given the processor
 * without its base.  One processor shows that as well as four.
 *
 * Then the same for thread_set_state(): a base given to a stopped thread is
 * read back, and is what the thread finds when it goes on, which is how a new
 * pthread gets its thread pointer.  And what the trap must refuse: `wrmsr'
 * faults at ring 0 on a non-canonical address, and a kernel address is one no
 * thread may have (#440).
 *
 * A base here is an offset into a52_tls[], read as %fs:(the table), and not the
 * address of a word.  A processor no thread here has set a base on holds 0, and
 * a thread that lands there without its base would fault on %fs:0 and take the
 * task with it, on a kernel where every other arm is right.  This way a base of
 * 0 reads the table's first word, which is mapped and nobody's, and the arm says
 * so.  Base i reads word i.
 */
#define	A52_THREADS	8
#define	A52_ROUNDS	20000

static struct {
	unsigned long	word;
	unsigned long	pad[7];		/* a line each */
} a52_tls[A52_THREADS + 3];
static volatile int		a52_bad;
static volatile unsigned long	a52_read_word, a52_own_word;
static volatile mach_port_t	a52_stopped;
static volatile int		a52_go;
static volatile unsigned long	a52_after;

#define	A52_BASE(i)	((i) * sizeof a52_tls[0])

static inline unsigned long
a52_through_fs(void)
{
	unsigned long	v;

	__asm__ volatile("movq %%fs:(%1), %0" : "=r" (v)
			 : "r" (&a52_tls[0].word));
	return v;
}

static void *
a52_reader(void *arg)
{
	unsigned long	n = (unsigned long) arg;
	unsigned long	mine = a52_tls[n].word;
	unsigned long	v;
	unsigned	i;

	if (urmach_thread_set_fs_base(A52_BASE(n)) != KERN_SUCCESS) {
		a52_bad = 1;
		return NULL;
	}
	for (i = 0; i < A52_ROUNDS && !a52_bad; i++) {
		v = a52_through_fs();
		if (v != mine) {
			a52_read_word = v;
			a52_own_word = mine;
			a52_bad = 2;
			break;
		}
		if ((i & 15) == 0)
			(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE,
					     0);
		if ((i & 1023) == 0)
			(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
					     1);
	}
	return NULL;
}

static void *
a52_given(void *arg)
{
	(void) arg;
	if (urmach_thread_set_fs_base(A52_BASE(A52_THREADS + 1)) !=
	    KERN_SUCCESS) {
		a52_bad = 1;
		return NULL;
	}
	a52_stopped = mach_thread_self();
	while (!a52_go)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
	a52_after = a52_through_fs();
	return NULL;
}

static int
arm_fifty_two_fs_base_goes_with_the_thread(void)
{
	pthread_t			th[A52_THREADS], given;
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	mach_port_t			t;
	kern_return_t			k, nc;
	unsigned			i, started = 0;

	for (i = 0; i < A52_THREADS + 3; i++)
		a52_tls[i].word = 0x5a5a000000000000UL + i;
	for (i = 0; i < A52_THREADS; i++)
		if (pthread_create(&th[i], NULL, a52_reader,
				   (void *) (unsigned long) (i + 1)) == 0)
			started++;
		else
			break;
	for (i = 0; i < started; i++)
		(void) pthread_join(th[i], NULL);
	if (started != A52_THREADS) {
		printf("act_test: [52] pthread_create failed — WRONG\n");
		return 0;
	}
	if (a52_bad == 1) {
		printf("act_test: [52] the trap refused an address of this "
		       "task — WRONG\n");
		return 0;
	}
	if (a52_bad == 2) {
		printf("act_test: [52] a thread read 0x%lx through %%fs where "
		       "its own word is 0x%lx — WRONG\n", a52_read_word,
		       a52_own_word);
		return 0;
	}

	if (pthread_create(&given, NULL, a52_given, NULL) != 0) {
		printf("act_test: [52] pthread_create failed — WRONG\n");
		return 0;
	}
	for (i = 0; i < 4000 && a52_stopped == MACH_PORT_NULL; i++)	/* 40 s */
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
	t = a52_stopped;
	if (t == MACH_PORT_NULL || thread_suspend(t) != KERN_SUCCESS ||
	    thread_get_state(t, x86_64_THREAD_STATE, (thread_state_t) &state,
			     &count) != KERN_SUCCESS) {
		printf("act_test: [52] the thread could not be stopped and "
		       "read — WRONG\n");
		a52_go = 1;
		(void) pthread_join(given, NULL);
		return 0;
	}
	if (state.fs_base != A52_BASE(A52_THREADS + 1)) {
		printf("act_test: [52] thread_get_state read a base of 0x%lx "
		       "where the trap set 0x%lx — WRONG\n",
		       (unsigned long) state.fs_base,
		       (unsigned long) A52_BASE(A52_THREADS + 1));
		a52_go = 1;
		(void) thread_resume(t);
		(void) pthread_join(given, NULL);
		return 0;
	}
	state.fs_base = A52_BASE(A52_THREADS + 2);
	k = thread_set_state(t, x86_64_THREAD_STATE, (thread_state_t) &state,
			     x86_64_THREAD_STATE_COUNT);
	a52_go = 1;
	(void) thread_resume(t);
	(void) pthread_join(given, NULL);
	(void) mach_port_deallocate(mach_task_self(), t);
	if (k != KERN_SUCCESS || a52_after != a52_tls[A52_THREADS + 2].word) {
		printf("act_test: [52] a base given to a stopped thread: "
		       "thread_set_state answered 0x%x and the thread read "
		       "0x%lx, not 0x%lx — WRONG\n", (int) k, a52_after,
		       a52_tls[A52_THREADS + 2].word);
		return 0;
	}

	k = urmach_thread_set_fs_base((vm_offset_t) 0xffff800000000000UL);
	if (k != KERN_INVALID_ARGUMENT) {
		printf("act_test: [52] a base in the kernel half answered 0x%x "
		       "— WRONG\n", (int) k);
		return 0;
	}
	nc = urmach_thread_set_fs_base((vm_offset_t) 0x0000800000000000UL);
	if (nc != KERN_INVALID_ARGUMENT) {
		printf("act_test: [52] a non-canonical base answered 0x%x — "
		       "WRONG\n", (int) nc);
		return 0;
	}
	printf("act_test: [52] %u threads read their own word through %%fs "
	       "%u times each, across yields and sleeps; a base given to a "
	       "stopped thread was there when it went on; a kernel base and a "
	       "non-canonical one were refused with 0x%x and 0x%x (#414)\n",
	       A52_THREADS, A52_ROUNDS, (int) k, (int) nc);
	return 1;
}

/*
 * Arm fifty-three (#414): a task whose threads all fault at once.
 *
 * A child with nothing mapped and no exception port, and threads that fault on
 * their first instruction, at an address of this arm's own, resumed together.
 * Each death is a line of exception_no_server(), which the harness takes for a
 * failure at any other address.  One terminates the task and the
 * others find it being terminated and end themselves, and the first must not
 * trip over a thread on its way out: that stopped the kernel, from a task
 * with no privilege.
 *
 * 🔴 A PORT THAT STOPS ANSWERING IS NOT A TASK THAT HAS GONE.  task_terminate()
 * disables the port first, and the verdict here used to be that: it said each
 * child went while the thread terminating it slept on its own lock
 * (task_wait_locked()) and the reaper slept behind that, for good, so that no
 * thread of any task was freed again in that boot.  3345 threads alive after
 * 1024 rounds, and this arm passed.  So the tasks are counted, from the
 * zone: a task stays in it for as long as a thread of its own is stuck on the
 * way out, whether or not the reaper is stuck behind it.  Threads were counted
 * here first, with half of them allowed for, and that read 44 before and 76
 * after with a thread asleep for good in each of the 32 tasks, and passed:
 * where the reaper has gone first nothing stops behind them.  The rest of the
 * system forks too, so a few are allowed for, and the count is read until it
 * settles.  The window is narrow, so a boot asks a few and the merge test asks
 * many boots, and a widen holds it open on demand.
 */
#define	A53_TASKS	32
#define	A53_THREADS	4
#define	A53_WAIT_MS	5000
#define	A53_GONE_WAITS	500	/* the clock refused: the waits, as before */
#define	A53_GONE_MS	5000	/* #1009: the 500 waits of a tick, by the clock */
#define	A53_SLACK	4	/* tasks of the rest of the system */
#define	A53_LATE_MS	30000	/* #979: then by the clock, late or never */
#define	A53_LATE_NAP_MS	100

static int
a53_round(mach_port_t me)
{
	mach_port_t			child = MACH_PORT_NULL;
	mach_port_t			th[A53_THREADS];
	struct x86_64_thread_state	state;
	mach_port_type_t		type;
	kern_return_t			kr;
	unsigned			i, made = 0;
	int				gone = 0;
	struct act_window		w;

	kr = task_create(me, NULL, 0, FALSE, &child);
	if (kr == KERN_SUCCESS)
		kr = task_set_exception_ports(child, EXC_MASK_ALL,
					      MACH_PORT_NULL, EXCEPTION_DEFAULT,
					      0);
	for (i = 0; kr == KERN_SUCCESS && i < A53_THREADS; i++) {
		kr = thread_create(child, &th[i]);
		if (kr != KERN_SUCCESS)
			break;
		made++;
		__builtin_memset(&state, 0, sizeof state);
		state.rip = 0x5300000;	/* run-x86_64.sh knows this one */
		state.rsp = 0x5300000;
		kr = thread_set_state(th[i], x86_64_THREAD_STATE,
				      (thread_state_t) &state,
				      x86_64_THREAD_STATE_COUNT);
	}
	if (kr != KERN_SUCCESS) {
		printf("act_test: [53] the child could not be built: 0x%x — "
		       "WRONG\n", (int) kr);
		if (child != MACH_PORT_NULL) {
			(void) task_terminate(child);
			(void) mach_port_deallocate(me, child);
		}
		return 0;
	}
	for (i = 0; i < made; i++)
		(void) thread_resume(th[i]);
	/*
	 * #1009: A53_WAIT_MS by the clock.  It was 5000 waits of 1 ms, which
	 * lasted a tick each, 50 s, and since 963ca2cc two.
	 *
	 * #975: its port's death, read off this task's name for it.  It was
	 * task_info(), which waits for the task's lock: asked just before the
	 * port was disabled, it slept behind a thread asleep on that lock for
	 * good, and a boot of 414-reaper-left-behind stopped with nothing said.
	 */
	act_window_start(&w, 1);
	while (!act_window_over(&w, A53_WAIT_MS)) {
		if (mach_port_type(me, child, &type) == KERN_SUCCESS &&
		    (type & MACH_PORT_TYPE_DEAD_NAME) != 0) {
			gone = 1;
			break;
		}
		act_window_wait(&w);
	}
	for (i = 0; i < made; i++)
		(void) mach_port_deallocate(me, th[i]);
	/* Left as it is: task_terminate() would wait for the same lock. */
	if (!gone)
		printf("act_test: [53] a task whose threads all faulted was "
		       "still there after %ld ms — WRONG\n", act_window_ms(&w));
	(void) mach_port_deallocate(me, child);
	return gone;
}

/*
 * #979: the zone still high after the waits -- late, or never?  A reaper that
 * got no processor in time and a task that is never freed read the same at
 * that point: once in a nightly (entry 45, TCG at four processors) six were
 * still there, and nothing said which.  So the zone is asked on, every
 * A53_LATE_NAP_MS by the clock, up to A53_LATE_MS, and the line says how long
 * the tasks took to leave, or that they did not.  Either way it is WRONG: the
 * waits are the bound, and #979 decides from these numbers whether they are
 * the right one.  The line's first half is the one it always had, which
 * 414-reaper-left-behind reads.
 */
static void
a53_late_or_never(mach_port_t host, int before, int after, unsigned waited)
{
	struct timespec	t0, t1;
	char		tail[96];
	long		ms = 0, late = -1;
	int		now = after, read;

	read = getclock(TIMEOFDAY, &t0) == 0;
	while (read && ms < A53_LATE_MS) {
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				     A53_LATE_NAP_MS);
		if (!a43_zone(host, "tasks", &now) ||
		    getclock(TIMEOFDAY, &t1) != 0) {
			read = 0;
			break;
		}
		ms = (long) (t1.tv_sec - t0.tv_sec) * 1000 +
		     (t1.tv_nsec - t0.tv_nsec) / 1000000;
		if (now <= before + A53_SLACK) {
			late = ms;
			break;
		}
	}
	/* One printf for the line: the console keeps a call together (#757). */
	if (late >= 0)
		(void) snprintf(tail, sizeof tail, "the zone came back to %d %ld "
				"ms later by the clock: the reaper was late",
				now, late);
	else if (read)
		(void) snprintf(tail, sizeof tail, "the zone still read %d %ld ms "
				"later by the clock: they did not leave", now,
				ms);
	else
		(void) snprintf(tail, sizeof tail, "the zone or the clock stopped "
				"answering after %ld ms, at %d", ms, now);
	printf("act_test: [53] %u tasks of %u threads faulted together, and the "
	       "zone of tasks read %d before and %d after %u waits: they are "
	       "still there, and %s — WRONG\n", A53_TASKS, A53_THREADS, before,
	       after, waited, tail);
}

static int
arm_fifty_three_threads_fault_together(void)
{
	mach_port_t	me = mach_task_self();
	mach_port_t	host = mach_host_self();
	int		before = 0, after = 0, asked, clocked;
	unsigned	i, waited = 0;
	struct timespec	t0;
	long		d;

	asked = a43_zone(host, "tasks", &before);
	for (i = 0; i < A53_TASKS; i++)
		if (!a53_round(me)) {
			(void) mach_port_deallocate(me, host);
			return 0;
		}
	/*
	 * #1009: the tasks have A53_GONE_MS by the clock to leave.  It was 500
	 * waits of 1 ms, "ten milliseconds each, on a tick", and since 963ca2cc
	 * each lasts 20: 10 s.  A reaper late by less than the window would no
	 * longer be called late; 979-reaper-late's came back 15.6 s after a
	 * window of 10, on 21/11, so its catch held, but the window is the 5 s
	 * written.  The waits are still counted, for the line
	 * 414-reaper-left-behind reads.
	 */
	clocked = getclock(TIMEOFDAY, &t0) == 0;
	while (asked) {
		if (clocked) {
			d = act_ms_since(&t0);
			if (d < 0 || d >= A53_GONE_MS)
				break;
		} else if (waited >= A53_GONE_WAITS)
			break;
		waited++;
		asked = a43_zone(host, "tasks", &after);
		if (after <= before + A53_SLACK)
			break;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
	}
	if (!asked) {
		(void) mach_port_deallocate(me, host);
		printf("act_test: [53] the zone of tasks does not answer here "
		       "— NOT ASKED\n");
		return 1;
	}
	if (after > before + A53_SLACK) {
		a53_late_or_never(host, before, after, waited);
		(void) mach_port_deallocate(me, host);
		return 0;
	}
	(void) mach_port_deallocate(me, host);
	printf("act_test: [53] %u tasks of %u threads faulted together, no "
	       "exception port, and each went: the zone of tasks read %d "
	       "before and %d after (#414)\n", A53_TASKS, A53_THREADS, before,
	       after);
	return 1;
}

/*
 * Arm fifty-nine (#1144): a task whose threads fault together at their own
 * exception ports, terminated at its first exception.
 *
 * [53]'s children have no exception port, and their exceptions go to the
 * task's.  Here each thread of the child has its own, received here, with
 * EXCEPTION_DEFAULT, whose message carries the thread's port and the task's,
 * and this arm terminates the child at the first message.  thread_terminate()
 * takes a thread still on its way from its fault off the task's list where it
 * waits and lets it go on, and it can arrive after ipc_task_terminate() has
 * shut the task's IPC down: it took the task's port for its message from a
 * field ipc_task_terminate() had released, which a development kernel
 * asserted was not so.  It now raises nothing, and a message that names no
 * task is one it raised all the same.  The window is narrow, and
 * 1144-widen-held-past-the-teardown holds it open.
 */
#define	A59_TASKS	8
#define	A59_THREADS	4
#define	A59_FIRST_MS	5000	/* the first exception, at most */
#define	A59_AFTER_MS	300	/* the port is read until it is this quiet */
#define	A59_RAISE_ID	2401	/* exception_raise, exc.defs */

struct a59_raise {
	mach_msg_header_t		h;
	mach_msg_body_t			b;
	mach_msg_port_descriptor_t	thread, task;
};

/*
 * One message from the port, its rights given back.  The reply's, whose end
 * ends the raise that waits for it, goes to *reply where one is asked for, so
 * that the child can be terminated first, as a debugger ends a task before it
 * answers.  1, and *named set to whether it named a task; 0 for none within
 * ms; -1 for one that was not exception_raise.
 */
static int
a59_take(mach_port_t port, unsigned ms, int *named, mach_port_t *reply)
{
	union {
		mach_msg_header_t	h;
		struct a59_raise	r;
		unsigned char		bytes[1024];
	} m;
	mach_port_t		me = mach_task_self();
	mach_msg_return_t	mr;

	mr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, port,
		      ms, MACH_PORT_NULL);
	if (mr == MACH_RCV_TIMED_OUT)
		return 0;
	if (mr != MACH_MSG_SUCCESS)
		return -1;
	if (reply != NULL)
		*reply = m.h.msgh_remote_port;
	else if (MACH_PORT_VALID(m.h.msgh_remote_port))
		(void) mach_port_deallocate(me, m.h.msgh_remote_port);
	if (m.h.msgh_id != A59_RAISE_ID ||
	    !(m.h.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
	    m.r.b.msgh_descriptor_count < 2)
		return -1;
	if (MACH_PORT_VALID(m.r.thread.name))
		(void) mach_port_deallocate(me, m.r.thread.name);
	*named = m.r.task.name != MACH_PORT_NULL;
	if (MACH_PORT_VALID(m.r.task.name))
		(void) mach_port_deallocate(me, m.r.task.name);
	return 1;
}

/* The child's names given back, and the child ended if it was not. */
static void
a59_drop(mach_port_t child, mach_port_t *th, unsigned made)
{
	mach_port_t	me = mach_task_self();
	unsigned	i;

	for (i = 0; i < made; i++)
		(void) mach_port_deallocate(me, th[i]);
	if (child != MACH_PORT_NULL) {
		(void) task_terminate(child);
		(void) mach_port_deallocate(me, child);
	}
}

static int
arm_fifty_nine_threads_fault_at_their_own_ports(void)
{
	mach_port_t			me = mach_task_self();
	mach_port_t			port, child, reply, th[A59_THREADS];
	struct x86_64_thread_state	state;
	kern_return_t			kr;
	unsigned			round, i, made;
	unsigned			came = 0, nameless = 0;
	int				first, r, named;

	port = arm_own_port(59);
	if (port == MACH_PORT_NULL)
		return 0;
	for (round = 0; round < A59_TASKS; round++) {
		child = MACH_PORT_NULL;
		made = 0;
		kr = task_create(me, NULL, 0, FALSE, &child);
		if (kr == KERN_SUCCESS)
			kr = task_set_exception_ports(child, EXC_MASK_ALL,
						      MACH_PORT_NULL,
						      EXCEPTION_DEFAULT, 0);
		for (i = 0; kr == KERN_SUCCESS && i < A59_THREADS; i++) {
			kr = thread_create(child, &th[i]);
			if (kr != KERN_SUCCESS)
				break;
			made++;
			kr = thread_set_exception_ports(th[i],
							EXC_MASK_BAD_ACCESS, port,
							EXCEPTION_DEFAULT,
							THREAD_STATE_NONE);
			if (kr != KERN_SUCCESS)
				break;
			__builtin_memset(&state, 0, sizeof state);
			state.rip = 0x5300000;	/* run-x86_64.sh knows this one */
			state.rsp = 0x5300000;
			kr = thread_set_state(th[i], x86_64_THREAD_STATE,
					      (thread_state_t) &state,
					      x86_64_THREAD_STATE_COUNT);
		}
		if (kr != KERN_SUCCESS) {
			printf("act_test: [59] the child could not be built: "
			       "0x%x — WRONG\n", (int) kr);
			a59_drop(child, th, made);
			(void) mach_port_destroy(me, port);
			return 0;
		}
		for (i = 0; i < made; i++)
			(void) thread_resume(th[i]);

		reply = MACH_PORT_NULL;
		first = a59_take(port, A59_FIRST_MS, &named, &reply);
		r = first;
		if (first == 1) {
			came++;
			nameless += !named;
			(void) task_terminate(child);
			while ((r = a59_take(port, A59_AFTER_MS, &named,
					     NULL)) == 1) {
				came++;
				nameless += !named;
			}
		}
		if (MACH_PORT_VALID(reply))
			(void) mach_port_deallocate(me, reply);
		a59_drop(child, th, made);
		if (first != 1 || r < 0) {
			printf("act_test: [59] round %u: %s — WRONG\n", round,
			       first == 0 ? "no exception came in 5000 ms" :
			       "the port got a message that was not "
			       "exception_raise");
			(void) mach_port_destroy(me, port);
			return 0;
		}
	}
	(void) mach_port_destroy(me, port);
	if (nameless != 0) {
		printf("act_test: [59] %u of %u exceptions from %u tasks of %u "
		       "threads named no task: a thread raised one after its "
		       "task's IPC was shut down — WRONG (#1144)\n", nameless,
		       came, A59_TASKS, A59_THREADS);
		return 0;
	}
	printf("act_test: [59] %u tasks of %u threads faulted together at their "
	       "own exception ports, each terminated at its first exception: "
	       "%u exceptions came, each naming its task (#1144)\n", A59_TASKS,
	       A59_THREADS, came);
	return 1;
}

/*
 * ── How long each arm took (#941) ──
 *
 * By the clock, around each arm, said at the end in lines of their own, each
 * under the console's 256 bytes (#802) and printed whole (#644).  The harness
 * waits for this program in about 80 of the merge test's 94 lines, and
 * nothing said where the time went: [56] took a minute of every boot at one
 * processor, and only a campaign that ran out of its time showed it (#925).
 * An arm whose clock could not be read says so, instead of a time.
 */
#define	ARMS_MAX	96
#define	ARMS_A_LINE	10

static long	arm_ms[ARMS_MAX];
static int	arm_ran[ARMS_MAX];	/* 1 timed, 2 its clock unread */

static int
timed(int n, int (*arm)(void))
{
	struct timespec	t0, t1;
	int		r, read;

	read = getclock(TIMEOFDAY, &t0) == 0;
	r = arm();
	read = read && getclock(TIMEOFDAY, &t1) == 0;
	if (n > 0 && n < ARMS_MAX) {
		arm_ran[n] = read ? 1 : 2;
		arm_ms[n] = read ? (long) (t1.tv_sec - t0.tv_sec) * 1000 +
				   (long) (t1.tv_nsec - t0.tv_nsec) / 1000000 : 0;
	}
	return r;
}

/* The arms' times in the order of their numbers, ARMS_A_LINE to a line. */
static void
say_arm_times(void)
{
	char	line[200];
	int	n, len = 0, on_line = 0, unread = 0;
	long	total = 0;

	for (n = 1; n < ARMS_MAX; n++) {
		if (!arm_ran[n])
			continue;
		if (arm_ran[n] == 2) {
			len += snprintf(line + len, sizeof line - len, " [%d] ?", n);
			unread++;
		} else {
			len += snprintf(line + len, sizeof line - len, " [%d] %ld",
					n, arm_ms[n]);
			total += arm_ms[n];
		}
		if (++on_line == ARMS_A_LINE) {
			printf("act_test: arm times in ms (#941):%s\n", line);
			len = on_line = 0;
		}
	}
	if (on_line > 0)
		printf("act_test: arm times in ms (#941):%s\n", line);
	printf("act_test: the arms took %ld ms in all, %d with a clock that "
	       "could not be read (#941)\n", total, unread);
}

/*
 * ── Arm seventy-one: a thread that stops itself goes no further (#1017) ──
 *
 * thread_suspend() of the thread that calls it does not sleep: it counts the
 * stop, leaves the thread an AST to take, and has its answer.  What stops the
 * thread is its way back to ring 3, and by one that takes no AST it is in its
 * program again, with nobody having resumed it, until an interrupt finds it
 * there.  Arms two and three ask the same way back of a call that slept.
 *
 * The thread writes its turn before the call and after it.  Whoever resumes it
 * looks first, and with the stop counted the second is still of the turn before.
 * The count goes up inside the call and comes down here alone, after the look,
 * so either of the two can be late by any time at any point.
 */
#define	ARM71_TURNS	20
#define	ARM71_NAPS	2000

static struct {
	volatile mach_port_t	port;
	volatile int		before;
	volatile int		after;
	volatile kern_return_t	kr;
} arm71;

static void *
arm71_stops_itself(void *arg)
{
	kern_return_t	kr;
	int		turn;

	(void) arg;
	arm71.port = mach_thread_self();
	for (turn = 1; turn <= ARM71_TURNS; turn++) {
		arm71.before = turn;
		kr = thread_suspend(arm71.port);
		arm71.after = turn;
		if (kr != KERN_SUCCESS) {
			arm71.kr = kr;
			break;
		}
	}
	return NULL;
}

/* How many stops the thread has counted once it is at `turn', or -1. */
static int
arm71_stopped(int turn)
{
	struct thread_basic_info	info;
	mach_msg_type_number_t		n;
	int				naps;

	for (naps = 0; naps < ARM71_NAPS; naps++) {
		n = THREAD_BASIC_INFO_COUNT;
		if (arm71.before >= turn
		    && thread_info(arm71.port, THREAD_BASIC_INFO,
				   (thread_info_t) &info, &n) == KERN_SUCCESS
		    && info.suspend_count > 0)
			return info.suspend_count;
		if (arm71.kr != KERN_SUCCESS)
			return -1;
		nap(1);
	}
	return -1;
}

static int
arm_seventy_one_stops_itself(void)
{
	pthread_t	t;
	int		turn, stops, naps, ok = 1;

	if (pthread_create(&t, NULL, arm71_stops_itself, NULL) != 0) {
		printf("act_test: [71] pthread_create failed — WRONG\n");
		return 0;
	}
	for (turn = 1; ok && turn <= ARM71_TURNS; turn++) {
		stops = arm71_stopped(turn);
		if (stops < 0) {
			printf("act_test: [71] turn %d of %d: a thread that "
			       "suspends itself was not found suspended in %d "
			       "naps, or was refused (0x%x) — WRONG\n", turn,
			       ARM71_TURNS, ARM71_NAPS, arm71.kr);
			ok = 0;
		} else if (arm71.after >= turn || stops != 1) {
			printf("act_test: [71] turn %d of %d: a thread that "
			       "suspended itself was past the call, at turn %d, "
			       "with %d stops counted and nobody having resumed "
			       "it — WRONG (#1017)\n", turn, ARM71_TURNS,
			       arm71.after, stops);
			ok = 0;
		} else
			(void) thread_resume(arm71.port);
	}
	/* One that failed may have more stops counted, and more to count. */
	for (naps = 0; !ok && naps < ARM71_NAPS
	     && arm71.after < ARM71_TURNS && arm71.kr == KERN_SUCCESS; naps++) {
		(void) thread_resume(arm71.port);
		nap(1);
	}
	while (!ok && thread_resume(arm71.port) == KERN_SUCCESS)
		continue;
	(void) pthread_join(t, NULL);
	(void) mach_port_deallocate(mach_task_self(), arm71.port);
	if (ok)
		printf("act_test: [71] a thread that suspended itself, %d times, "
		       "was not past the call before it was resumed (#1017)\n",
		       ARM71_TURNS);
	return ok;
}

/*
 * ── Arm seventy-two: a task that nobody has started ends with the task that
 *    made it (#1205) ──
 *
 * A fork, a spawn and an exec make the new task first and let its thread go
 * last.  A maker that ended in between left it there for good: no thread of it
 * would ever run, and nobody else answered for it.  Once a thread of it has
 * been let go a task is on its own, whatever becomes of that thread.
 *
 * The maker is a child with this program's memory and a page shared with it,
 * and it calls traps only, as [14]'s threads do.  It makes a task of each kind
 * and tells their names, and this program puts each in its state, by a right
 * of its own.  Then the maker ends, by this program's hand or by itself, and
 * when its port says so the first three must be gone; the threads of the other
 * two run when they are let.
 */
#define	A72_EMPTY	0	/* it has no thread */
#define	A72_HELD	1	/* a thread that nobody has let go */
#define	A72_ENDED	2	/* the same, ended from here before its maker */
#define	A72_RAN		3	/* a thread that has run, and is suspended */
#define	A72_STOPPED	4	/* a thread let go in a task that is suspended:
				   it has run nothing yet */
#define	A72_KINDS	5
#define	A72_STAYS(k)	((k) >= A72_RAN)
#define	A72_STACK	(4 * 4096)
#define	A72_BACK_MS	10000	/* the most a wait here may take */

/*
 * And makers that do nothing else are ended as they make tasks, the first after
 * one of them and each next one after one more.  The processor set's tasks are
 * counted before and after.  Of A72_MAKERS of them each would leave one at
 * least, and the rest of the system makes and ends tasks too, so a few are
 * allowed for, as [53] does.
 */
#define	A72_MAKERS	24
#define	A72_MOST	100	/* a maker makes no more than these */
#define	A72_POLLS	10000	/* looks at one, before the first nap */
#define	A72_SLACK	4

static struct a72_page {
	volatile int		most;		/* tasks to make, */
	volatile int		made;		/* made so far, */
	volatile kern_return_t	kr;		/* what a refused one answered, */
	volatile mach_port_t	name[A72_KINDS]; /* the maker's names for them */
	volatile int		end;		/* the maker is to end itself */
	volatile unsigned	turns[A72_KINDS]; /* what a kind's thread ran */
}	*a72;			/* the page all of them share */

static const char *const	a72_kind[A72_KINDS] = {
	"one with no thread", "one whose thread nobody had let go",
	"one ended before its maker", "one whose thread had run and was "
	"suspended", "one that was suspended as its thread was let go"
};

/* The maker's thread. */
static void
a72_maker(mach_port_t unused)
{
	mach_port_t	me = (mach_task_self)();
	mach_port_t	task;
	kern_return_t	kr;
	int		i;

	(void) unused;
	for (i = 0; i < a72->most; i++) {
		kr = syscall_task_create(me, 0, 0, a72->most == A72_KINDS,
					 &task);
		if (kr != KERN_SUCCESS) {
			a72->kr = kr;
			break;
		}
		if (i < A72_KINDS)
			a72->name[i] = task;
		a72->made = i + 1;
	}
	for (;;) {
		if (a72->end)
			(void) syscall_task_terminate(me);
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
	}
}

/* The thread of a task that the maker made, once it is let go. */
static void
a72_turner(mach_port_t kind)
{
	for (;;) {
		a72->turns[kind]++;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
	}
}

/* A thread of `task' set to begin at a72_turner(), and not let go. */
static kern_return_t
a72_thread(mach_port_t task, int kind, mach_port_t *thp)
{
	struct x86_64_thread_state	state;
	mach_msg_type_number_t		count = x86_64_THREAD_STATE_COUNT;
	vm_address_t			stack = 0;
	kern_return_t			kr;

	kr = vm_allocate(task, &stack, A72_STACK, TRUE);
	if (kr == KERN_SUCCESS)
		kr = thread_create(task, thp);
	if (kr == KERN_SUCCESS)
		kr = thread_get_state(*thp, x86_64_THREAD_STATE,
				      (thread_state_t) &state, &count);
	if (kr != KERN_SUCCESS)
		return kr;
	state.rip = (uint64_t) (uintptr_t) a72_turner;
	state.rsp = (uint64_t) (stack + A72_STACK - 8);
	state.rdi = (uint64_t) kind;
	return thread_set_state(*thp, x86_64_THREAD_STATE,
				(thread_state_t) &state, count);
}

/* Has `kind's thread run since it had run `turns'?  In A72_BACK_MS at most. */
static int
a72_runs(int kind, unsigned turns)
{
	struct act_window	w;

	act_window_start(&w, 1);
	while (a72->turns[kind] == turns) {
		if (act_window_spent(&w, A72_BACK_MS))
			return 0;
		(void) act_window_nap(&w);
	}
	return 1;
}

static int
a72_gone(mach_port_t port)
{
	mach_port_type_t	type = 0;

	return mach_port_type(mach_task_self(), port, &type) == KERN_SUCCESS
	       && (type & MACH_PORT_TYPE_DEAD_NAME) != 0;
}

/* A child that makes `most' tasks. */
static kern_return_t
a72_start(int most, mach_port_t *childp)
{
	kern_return_t	kr;

	memset((void *) a72, 0, sizeof *a72);
	a72->most = most;
	*childp = MACH_PORT_NULL;
	kr = task_create(mach_task_self(), NULL, 0, TRUE, childp);
	if (kr == KERN_SUCCESS)
		kr = arm_fifty_seven_start(*childp, a72_maker, MACH_PORT_NULL);
	return kr;
}

/* Waits for the maker to have made `made', and is back as it makes the next. */
static int
a72_has_made(int made)
{
	struct act_window	w;
	int			polls;

	act_window_start(&w, 1);
	for (polls = 0; a72->made < made; polls++) {
		if (a72->kr != KERN_SUCCESS || act_window_spent(&w, A72_BACK_MS))
			return 0;
		if (polls < A72_POLLS)
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_NONE, 0);
		else
			(void) act_window_nap(&w);
	}
	return 1;
}

/* Each task in the state of its kind; `ran' is what A72_RAN's thread had run. */
static kern_return_t
a72_set_up(mach_port_t *task, mach_port_t *th, unsigned *ran)
{
	kern_return_t	kr = KERN_SUCCESS;
	int		k;

	for (k = A72_HELD; k < A72_KINDS && kr == KERN_SUCCESS; k++)
		kr = a72_thread(task[k], k, &th[k]);
	if (kr == KERN_SUCCESS)
		kr = task_terminate(task[A72_ENDED]);
	if (kr == KERN_SUCCESS)
		kr = task_suspend(task[A72_STOPPED]);
	if (kr == KERN_SUCCESS)
		kr = thread_resume(th[A72_STOPPED]);
	if (kr == KERN_SUCCESS)
		kr = thread_resume(th[A72_RAN]);
	if (kr == KERN_SUCCESS && !a72_runs(A72_RAN, 0))
		kr = KERN_OPERATION_TIMED_OUT;
	if (kr == KERN_SUCCESS)
		kr = thread_suspend(th[A72_RAN]);
	*ran = a72->turns[A72_RAN];
	return kr;
}

/* One maker and a task of each kind; 1 when what stays is what should. */
static int
a72_kinds(int by_itself)
{
	mach_port_t		me = mach_task_self();
	mach_port_t		maker, task[A72_KINDS], th[A72_KINDS];
	mach_msg_type_name_t	type;
	const char		*how = by_itself ? "ended itself" : "was ended";
	struct act_window	w;
	kern_return_t		kr;
	unsigned		ran = 0;
	int			k, there, ok = 1;

	memset(task, 0, sizeof task);
	memset(th, 0, sizeof th);
	kr = a72_start(A72_KINDS, &maker);
	if (kr == KERN_SUCCESS && !a72_has_made(A72_KINDS))
		kr = a72->kr != KERN_SUCCESS ? a72->kr
					     : KERN_OPERATION_TIMED_OUT;
	for (k = 0; k < A72_KINDS && kr == KERN_SUCCESS; k++)
		kr = mach_port_extract_right(maker, a72->name[k],
					     MACH_MSG_TYPE_COPY_SEND, &task[k],
					     &type);
	if (kr == KERN_SUCCESS)
		kr = a72_set_up(task, th, &ran);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [72] a child that makes %d tasks, and the "
		       "threads of these, could not be made ready (0x%x) — "
		       "WRONG\n", A72_KINDS, kr);
		ok = 0;
	}

	if (ok && by_itself) {
		a72->end = 1;
		act_window_start(&w, 1);
		while (!a72_gone(maker) && !act_window_spent(&w, A72_BACK_MS))
			(void) act_window_nap(&w);
	} else if (maker != MACH_PORT_NULL)
		(void) task_terminate(maker);
	if (ok && !a72_gone(maker)) {
		printf("act_test: [72] the maker %s, and its port is no dead "
		       "name — WRONG\n", how);
		ok = 0;
	}
	for (k = 0; ok && k < A72_KINDS; k++) {
		there = !a72_gone(task[k]);
		if (there == A72_STAYS(k))
			continue;
		printf("act_test: [72] the maker %s, and of the tasks it had "
		       "made %s %s — WRONG (#1205)\n", how, a72_kind[k],
		       there ? "is still there" : "went with it");
		ok = 0;
	}
	if (ok && (thread_resume(th[A72_RAN]) != KERN_SUCCESS ||
		   task_resume(task[A72_STOPPED]) != KERN_SUCCESS ||
		   !a72_runs(A72_RAN, ran) || !a72_runs(A72_STOPPED, 0))) {
		printf("act_test: [72] the maker %s, and a task of its that "
		       "stayed does not run: %u turns of its thread and %u, "
		       "%u before — WRONG (#1205)\n", how, a72->turns[A72_RAN],
		       a72->turns[A72_STOPPED], ran);
		ok = 0;
	}

	for (k = 0; k < A72_KINDS; k++) {
		if (task[k] != MACH_PORT_NULL) {
			if (!a72_gone(task[k]))
				(void) task_terminate(task[k]);
			(void) mach_port_deallocate(me, task[k]);
		}
		if (th[k] != MACH_PORT_NULL)
			(void) mach_port_deallocate(me, th[k]);
	}
	if (maker != MACH_PORT_NULL)
		(void) mach_port_deallocate(me, maker);
	return ok;
}

/* The tasks of the default processor set, or 0: there is one at least. */
static int
a72_tasks(mach_port_t pset)
{
	struct processor_set_load_info	li;
	mach_msg_type_number_t		n = PROCESSOR_SET_LOAD_INFO_COUNT;

	if (processor_set_statistics(pset, PROCESSOR_SET_LOAD_INFO,
				     (processor_set_info_t) &li, &n)
	    != KERN_SUCCESS)
		return 0;
	return li.task_count;
}

/*
 * The tasks there are, once they are no more than there were, or after
 * A72_BACK_MS: each has its memory to give back, and the reaper its threads.
 */
static int
a72_tasks_then(mach_port_t pset, int before)
{
	struct act_window	w;
	int			now;

	act_window_start(&w, 1);
	while ((now = a72_tasks(pset)) > before + A72_SLACK
	       && !act_window_spent(&w, A72_BACK_MS))
		(void) act_window_nap(&w);
	return now;
}

/* The makers that are ended as they make tasks, `*tasks' of them in all. */
static kern_return_t
a72_ended_at_it(int *tasks)
{
	mach_port_t	me = mach_task_self();
	mach_port_t	maker;
	kern_return_t	kr = KERN_SUCCESS;
	int		i;

	for (i = 0; i < A72_MAKERS && kr == KERN_SUCCESS; i++) {
		kr = a72_start(A72_MOST, &maker);
		if (kr == KERN_SUCCESS && !a72_has_made(i + 1))
			kr = a72->kr != KERN_SUCCESS ? a72->kr
						     : KERN_OPERATION_TIMED_OUT;
		if (maker != MACH_PORT_NULL) {
			(void) task_terminate(maker);
			(void) mach_port_deallocate(me, maker);
		}
		*tasks += a72->made;
	}
	return kr;
}

/* As many tasks of this program's, which goes on, ended as nobody had started
 * them: it is not to keep them until its own end. */
static kern_return_t
a72_ends_its_own(void)
{
	mach_port_t	me = mach_task_self();
	mach_port_t	task;
	kern_return_t	kr = KERN_SUCCESS;
	int		i;

	for (i = 0; i < A72_MAKERS && kr == KERN_SUCCESS; i++) {
		kr = task_create(me, NULL, 0, FALSE, &task);
		if (kr != KERN_SUCCESS)
			break;
		kr = task_terminate(task);
		(void) mach_port_deallocate(me, task);
	}
	return kr;
}

static int
arm_seventy_two_ends_with_its_maker(void)
{
	mach_port_t	me = mach_task_self();
	mach_port_t	pset = MACH_PORT_NULL;
	vm_address_t	page = 0;
	kern_return_t	kr;
	int		before = 0, after = 0, kept = 0, tasks = 0, ok;

	kr = vm_allocate(me, &page, vm_page_size, TRUE);
	if (kr == KERN_SUCCESS)
		kr = vm_inherit(me, page, vm_page_size, VM_INHERIT_SHARE);
	if (kr == KERN_SUCCESS)
		kr = default_pset(&pset);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [72] no page to share with a child, or no "
		       "processor set to count tasks in (0x%x) — WRONG\n", kr);
		return 0;
	}
	a72 = (struct a72_page *) page;

	ok = a72_kinds(0) & a72_kinds(1);
	before = a72_tasks(pset);
	kr = a72_ended_at_it(&tasks);
	after = a72_tasks_then(pset, before);
	if (kr == KERN_SUCCESS)
		kr = a72_ends_its_own();
	kept = a72_tasks_then(pset, after > before ? after : before);
	if (kr != KERN_SUCCESS || before == 0 || after == 0 || kept == 0) {
		printf("act_test: [72] the tasks to end could not be made "
		       "(0x%x), or counted: %d, %d and %d — WRONG\n", kr,
		       before, after, kept);
		ok = 0;
	} else if (after > before + A72_SLACK) {
		printf("act_test: [72] %d tasks were ended as they made "
		       "others, %d in all, and there are %d tasks where there "
		       "were %d — WRONG (#1205)\n", A72_MAKERS, tasks, after,
		       before);
		ok = 0;
	} else if (kept > after + A72_SLACK) {
		printf("act_test: [72] this program made and ended %d tasks "
		       "that nobody had started, and there are %d where there "
		       "were %d — WRONG (#1205)\n", A72_MAKERS, kept, after);
		ok = 0;
	}
	(void) mach_port_deallocate(me, pset);
	(void) vm_deallocate(me, page, vm_page_size);
	a72 = NULL;
	if (ok)
		printf("act_test: [72] what nobody had started of a task's ends "
		       "with it, by another's hand and by its own, and what "
		       "had a thread let go stays and runs; %d makers left "
		       "none of %d (#1205)\n", A72_MAKERS, tasks);
	return ok;
}

/*
 * ── Arm seventy-three: a call that names a port of another kind is refused
 *    (#1211) ──
 *
 * A call of the kernel's turns each port that it is given into what is behind
 * it, a task or a semaphore, and there is nothing behind one of another kind,
 * behind none and behind one whose object is gone.  Eighteen calls did not
 * see to it.  The thirteen of sync.defs said that their argument was not
 * valid, and then let go of the nothing that they had been given as of a
 * semaphore or a lock set, and the other five went on with it: each read or
 * wrote near address 0, and the machine stopped, for any program that called.
 * So it did when a ledger without a service was asked for its service, where
 * the answer is no port; one that has a service answers it.
 */
#define	A73_CALLS	18
#define	A73_LEDGER	16	/* its second ledger is an argument */

static kern_return_t
a73_call(int n, mach_port_t port, mach_port_t self, mach_port_t ledger,
	 const char **what)
{
	tvalspec_t	soon = { 0, 1000000 };
	mach_port_t	got;

	switch (n) {
	case 0:
		*what = "semaphore_destroy";
		return semaphore_destroy(mach_task_self(), port);
	case 1:
		*what = "lock_set_destroy";
		return lock_set_destroy(mach_task_self(), port);
	case 2:
		*what = "semaphore_signal";
		return semaphore_signal(port);
	case 3:
		*what = "semaphore_signal_all";
		return semaphore_signal_all(port);
	case 4:
		*what = "semaphore_signal_thread";
		return semaphore_signal_thread(port, self);
	case 5:
		*what = "semaphore_wait";
		return semaphore_wait(port);
	case 6:
		*what = "semaphore_timedwait";
		return semaphore_timedwait(port, soon);
	case 7:
		*what = "lock_acquire";
		return lock_acquire(port, 0);
	case 8:
		*what = "lock_release";
		return lock_release(port, 0);
	case 9:
		*what = "lock_try";
		return lock_try(port, 0);
	case 10:
		*what = "lock_make_stable";
		return lock_make_stable(port, 0);
	case 11:
		*what = "lock_handoff";
		return lock_handoff(port, 0);
	case 12:
		*what = "lock_handoff_accept";
		return lock_handoff_accept(port, 0);
	case 13:
		*what = "task_get_assignment";
		return task_get_assignment(port, &got);
	case 14:
		*what = "task_set_port_space";
		return task_set_port_space(port, 64);
	case 15:
		*what = "processor_get_assignment";
		return processor_get_assignment(port, &got);
	case A73_LEDGER:
		*what = "ledger_set_remote";
		return ledger_set_remote(ledger, port);
	default:
		*what = "io_done_queue_terminate";
		return io_done_queue_terminate(port);
	}
}

static int
arm_seventy_three_names_another_port(void)
{
	mach_port_t	ports[2] = { mach_host_self(), MACH_PORT_NULL };
	mach_port_t	self = mach_thread_self();
	mach_port_t	wired = MACH_PORT_NULL, paged = MACH_PORT_NULL;
	mach_port_t	none = MACH_PORT_DEAD, one = MACH_PORT_NULL;
	const char	*what = "task_get_special_port";
	kern_return_t	kr, answer = KERN_FAILURE;
	int		n, p = 0;

	kr = task_get_special_port(mach_task_self(), TASK_WIRED_LEDGER_PORT,
				   &wired);
	if (kr == KERN_SUCCESS)
		kr = task_get_special_port(mach_task_self(),
					   TASK_PAGED_LEDGER_PORT, &paged);
	if (kr == KERN_SUCCESS)
		kr = KERN_INVALID_ARGUMENT;
	/* Three have it as an argument, which can be no port at all; the
	 * others are sent to it. */
	for (n = 0; n < A73_CALLS && kr == KERN_INVALID_ARGUMENT; n++)
		for (p = 0; p < (n < 2 || n == A73_LEDGER ? 2 : 1); p++) {
			kr = a73_call(n, ports[p], self, wired, &what);
			if (kr != KERN_INVALID_ARGUMENT)
				break;
		}
	/* One ledger has no service, and the other gets the first. */
	if (kr == KERN_INVALID_ARGUMENT)
		answer = ledger_get_remote(wired, ports[0], &none);
	if (answer == KERN_SUCCESS)
		answer = ledger_set_remote(paged, wired);
	if (answer == KERN_SUCCESS)
		answer = ledger_get_remote(paged, ports[0], &one);
	(void) mach_port_deallocate(mach_task_self(), self);
	(void) mach_port_deallocate(mach_task_self(), ports[0]);
	if (one != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), one);
	if (wired != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), wired);
	if (paged != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), paged);
	if (kr != KERN_INVALID_ARGUMENT) {
		printf("act_test: [73] %s() of %s answered 0x%x — WRONG "
		       "(#1211)\n", what, p == 0 ? "the host's port"
						 : "no port", kr);
		return 0;
	}
	if (answer != KERN_SUCCESS || none != MACH_PORT_NULL || one != wired) {
		printf("act_test: [73] a ledger's service answered 0x%x, with "
		       "port 0x%x for none and 0x%x for 0x%x — WRONG (#1211)"
		       "\n", answer, none, one, wired);
		return 0;
	}
	printf("act_test: [73] %d calls refused a port of another kind than "
	       "theirs, and three of them no port (#1211)\n", A73_CALLS);
	return 1;
}

/*
 * ── Arm seventy-four: no I/O completion queue and no ledger is made
 *    (#1212) ──
 *
 * OSF's asynchronous device I/O has a queue that a program makes with the
 * host's name port, and its accounting of resources a ledger that one makes
 * of the two that every task has.  Nothing here uses either.  Ending one of
 * them left the kernel with a lock taken and interrupts off, a ledger made
 * with one ledger for both had its maker wait for a lock of its own, and any
 * program could do each.  So neither is made, and the two ledgers that there
 * are do not end.
 */
static int
arm_seventy_four_neither_is_made(void)
{
	mach_port_t	host = mach_host_self(), made[2];
	mach_port_t	wired = MACH_PORT_NULL, paged = MACH_PORT_NULL;
	kern_return_t	queue, ledger, ended;
	int		i, ok;

	made[0] = made[1] = MACH_PORT_NULL;
	(void) task_get_special_port(mach_task_self(), TASK_WIRED_LEDGER_PORT,
				     &wired);
	(void) task_get_special_port(mach_task_self(), TASK_PAGED_LEDGER_PORT,
				     &paged);
	queue = io_done_queue_create(host, &made[0]);
	ledger = ledger_create(wired, paged, &made[1], 0);
	ended = ledger_terminate(wired);
	ok = queue == KERN_NOT_SUPPORTED && ledger == KERN_NOT_SUPPORTED
	     && ended == KERN_INVALID_LEDGER;
	if (ok)
		printf("act_test: [74] no I/O completion queue is made and no "
		       "ledger, and the task's own does not end (#1212)\n");
	else
		printf("act_test: [74] a queue 0x%x, a ledger 0x%x and the end "
		       "of the task's own 0x%x — WRONG (#1212)\n", queue,
		       ledger, ended);
	for (i = 0; i < 2; i++)
		if (made[i] != MACH_PORT_NULL)
			(void) mach_port_deallocate(mach_task_self(), made[i]);
	if (wired != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), wired);
	if (paged != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), paged);
	(void) mach_port_deallocate(mach_task_self(), host);
	return ok;
}

/*
 * ── Arm seventy-five: no semaphore, no lock set and no subsystem is made for a
 *    task that has ended (#1210) ──
 *
 * Each belongs to the task that whoever makes it names, and goes when that task
 * ends: the end destroys, once, what is on the task's lists.  And one could be
 * put there after that, by a call that had found the task before it ended.  It
 * was never destroyed: it worked for whoever had been given it, and kept its
 * memory once nobody had.  A subsystem was refused to such a task, and then
 * taken off the task's list, where it had not been put.
 *
 * So this program makes them one after the other for a task that has no thread,
 * while a second thread ends the task.  The one that was being made as the end
 * came is refused; or it was made, and is gone with the task, so that nobody
 * can use it.  The end says that it begins before it does, and is joined before
 * the question: then it is over.
 *
 * One subsystem for each task, since what is made of them stays for good
 * (kern/subsystem.h): at once in every other round, and else as the end begins.
 *
 * ⚠️ In most boots the two do not meet, and the arm passes whichever way the
 * kernel does it.  1210-widen-a-semaphore-made-as-its-task-ends holds the
 * making, for a task of the name given here.
 */
#define	A75_ROUNDS	8		/* tasks for each kind */
#define	A75_NAME	"ended as it asks"

enum a75_kind { A75_SEMAPHORE, A75_LOCK_SET, A75_SUBSYSTEM, A75_KINDS };

static const char *const	a75_what[A75_KINDS] = {
	"a semaphore", "a lock set", "a subsystem"
};

struct a75_end {
	mach_port_t	task;
	int		ms;		/* until it is ended */
	volatile int	begins;
};

static void *
a75_ender(void *arg)
{
	struct a75_end	*e = arg;

	nap(e->ms);
	e->begins = 1;
	(void) task_terminate(e->task);
	return NULL;
}

/* One of a kind is made for `task'; and given up, where it can be, both ways. */
static kern_return_t
a75_make(int kind, mach_port_t task, mach_port_t *port)
{
	static struct rpc_subsystem	desc;	/* of no routine */

	*port = MACH_PORT_NULL;
	if (kind == A75_SEMAPHORE)
		return semaphore_create(task, port, SYNC_POLICY_FIFO, 0);
	if (kind == A75_LOCK_SET)
		return lock_set_create(task, port, 1, SYNC_POLICY_FIFO);
	desc.base_addr = (vm_address_t) &desc;
	return mach_subsystem_create(task, (user_subsystem_t) &desc,
				     (mach_msg_type_number_t) sizeof desc,
				     port);
}

static void
a75_give_up(int kind, mach_port_t task, mach_port_t port)
{
	if (kind == A75_SEMAPHORE)
		(void) semaphore_destroy(task, port);
	else
		(void) lock_set_destroy(task, port);
	(void) mach_port_deallocate(mach_task_self(), port);
}

/* Does it do what it is for? */
static kern_return_t
a75_use(int kind, mach_port_t port)
{
	return kind == A75_SEMAPHORE ? semaphore_signal(port)
				     : lock_try(port, 0);
}

/* One task, and what is made for it until it ends.  Zero when the last was
 * judged wrong, which is said here. */
static int
a75_one(int kind, int round, unsigned *gone, unsigned *refused)
{
	struct a75_end	e = { MACH_PORT_NULL, 1 + round % 4, 0 };
	mach_port_t	port = MACH_PORT_NULL;
	kern_return_t	kr, use;
	pthread_t	th;

	kr = task_create(mach_task_self(), NULL, 0, FALSE, &e.task);
	if (kr == KERN_SUCCESS)
		kr = urmach_task_set_name(e.task, (char *) A75_NAME,
					  sizeof A75_NAME);
	if (kr != KERN_SUCCESS || pthread_create(&th, NULL, a75_ender, &e)) {
		printf("act_test: [75] no task to end, or no thread to end it "
		       "with (0x%x) — WRONG\n", kr);
		return 0;
	}
	while (kind == A75_SUBSYSTEM && round % 2 != 0 && !e.begins)
		;
	while ((kr = a75_make(kind, e.task, &port)) == KERN_SUCCESS
	       && !e.begins && kind != A75_SUBSYSTEM)
		a75_give_up(kind, e.task, port);
	(void) pthread_join(th, NULL);
	(void) mach_port_deallocate(mach_task_self(), e.task);

	if (kr != KERN_SUCCESS) {
		(*refused)++;
		/* It had ended, or its port was no task's, or a dead name. */
		if (kr == KERN_TERMINATED || kr == KERN_INVALID_ARGUMENT
		    || kr == MACH_SEND_INVALID_DEST
		    || (kr == KERN_INVALID_TASK && kind == A75_SUBSYSTEM))
			return 1;
		printf("act_test: [75] %s was refused to a task that was "
		       "ending with 0x%x — WRONG (#1210)\n", a75_what[kind],
		       kr);
		return 0;
	}
	if (kind == A75_SUBSYSTEM) {
		(void) mach_port_deallocate(mach_task_self(), port);
		return 1;
	}
	(*gone)++;
	use = a75_use(kind, port);
	(void) mach_port_deallocate(mach_task_self(), port);
	if (use != KERN_SUCCESS)
		return 1;
	printf("act_test: [75] %s made for a task as it ended works still, "
	       "with the task gone — WRONG (#1210)\n", a75_what[kind]);
	return 0;
}

static int
arm_seventy_five_made_as_its_task_ends(void)
{
	unsigned	gone = 0, refused = 0;
	int		kind, round, ok = 1;

	for (kind = 0; kind < A75_KINDS; kind++)
		for (round = 0; round < A75_ROUNDS; round++)
			if (!a75_one(kind, round, &gone, &refused)) {
				ok = 0;
				break;
			}
	if (ok)
		printf("act_test: [75] semaphores, lock sets and subsystems "
		       "were made for %d tasks as they ended: the last was "
		       "refused to %u, and %u semaphores and lock sets went "
		       "with their task (#1210)\n", A75_KINDS * A75_ROUNDS,
		       refused, gone);
	return ok;
}

/*
 * ── Arm seventy-six: what ends is not asked for the rights that it has given
 *    back (#1217) ──
 *
 * A call that names a task or a thread has a reference to it and no more, and
 * that one can be ended as the call is on its way.  A task that was made from
 * one that ended took the bootstrap port, the exception ports and the
 * registered ones that its parent had given back; and the exception ports of a
 * thread that ends its own task were read, and changed, after it had given back
 * those.
 *
 * So a task is ended as others are made from it, until one is refused; and a
 * thread ends its task as its exception ports are asked for, set or swapped, or
 * the port that it is told is its own is (#1218), until that is refused.
 * Nobody else has a right to send to the port that it has, and none is left to
 * either port once it has ended.
 */
#define	A76_PARENTS	16	/* tasks ended as others are made from them */
#define	A76_THREADS	15	/* threads that end their task, asked */
#define	A76_LOOKS	4000	/* before the end, more at each round */
#define	A76_BACK_MS	10000	/* the most a wait here may take */
#define	A76_MASK	EXC_MASK_BREAKPOINT

#define	A76_GET		0
#define	A76_SET		1
#define	A76_SWAP	2
#define	A76_GET_OWN	3
#define	A76_SET_OWN	4
#define	A76_KINDS	5

static struct {
	mach_port_t		parent;	/* the task that others are made from */
	mach_port_t		boot;	/* the bootstrap port they get */
	volatile unsigned	asked;	/* tasks asked for, */
	unsigned		made;	/* made, */
	unsigned		wrong;	/* and made without it, or not whole */
	kern_return_t		kr;	/* what the refused one answered */
} a76;

/*
 * Does this answer say that the task or the thread has ended?  `late' is what
 * the kernel says when it had it already; the others are a port with nothing
 * behind it, one that is dead, and one that died with the request on its way.
 */
static int
a76_ended(kern_return_t kr, kern_return_t late)
{
	return kr == late || kr == KERN_INVALID_ARGUMENT
	       || kr == MACH_SEND_INVALID_DEST || kr == MIG_SERVER_DIED;
}

static void *
a76_maker(void *arg)
{
	mach_port_t	me = mach_task_self();
	mach_port_t	task, boot;

	(void) arg;
	for (;;) {
		a76.asked++;
		a76.kr = task_create(a76.parent, NULL, 0, FALSE, &task);
		if (a76.kr != KERN_SUCCESS)
			return NULL;
		boot = MACH_PORT_DEAD;
		if (task_get_special_port(task, TASK_BOOTSTRAP_PORT, &boot)
		    != KERN_SUCCESS || boot != a76.boot
		    || task_terminate(task) != KERN_SUCCESS)
			a76.wrong++;
		a76.made++;
		if (MACH_PORT_VALID(boot))
			(void) mach_port_deallocate(me, boot);
		(void) mach_port_deallocate(me, task);
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
	}
}

/* A task ended as others are made from it. */
static int
a76_parent(int round, unsigned *made, unsigned *refused)
{
	mach_port_t		me = mach_task_self();
	struct act_window	w;
	pthread_t		maker;
	kern_return_t		kr;
	int			polls;

	a76.asked = a76.made = a76.wrong = 0;
	kr = task_create(me, NULL, 0, FALSE, &a76.parent);
	if (kr != KERN_SUCCESS
	    || pthread_create(&maker, NULL, a76_maker, NULL) != 0) {
		printf("act_test: [76] no task to end, or no thread to make "
		       "others from it (0x%x) — WRONG\n", kr);
		return 0;
	}
	act_window_start(&w, 1);
	for (polls = 0; a76.asked == 0 && !act_window_spent(&w, A76_BACK_MS);
	     polls++)
		if (polls < A72_POLLS)
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_NONE, 0);
		else
			(void) act_window_nap(&w);
	for (polls = round * A76_LOOKS; polls > 0; polls--)
		(void) a76.asked;
	kr = task_terminate(a76.parent);
	(void) pthread_join(maker, NULL);
	(void) mach_port_deallocate(me, a76.parent);
	*made += a76.made;
	*refused += a76.kr == KERN_TERMINATED;
	if (kr == KERN_SUCCESS && a76.wrong == 0
	    && a76_ended(a76.kr, KERN_TERMINATED))
		return 1;
	printf("act_test: [76] a task was ended (0x%x) as others were made "
	       "from it: %u made, %u of them not as they should be, and the "
	       "next refused with 0x%x — WRONG (#1217)\n", kr, a76.made,
	       a76.wrong, a76.kr);
	return 0;
}

/* A port to have as an exception port, with no right to send to it. */
static kern_return_t
a76_ports(mach_port_t *port)
{
	kern_return_t	kr;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&port[0]);
	if (kr == KERN_SUCCESS)
		kr = mach_port_allocate(mach_task_self(),
					MACH_PORT_RIGHT_RECEIVE, &port[1]);
	return kr;
}

/*
 * One call on the exception ports of `th', or on its own port, which is `had'
 * and is to be `next'.  Neither has a right to send to it here once this
 * returns, and *wrong counts an answer with another port than the one it had.
 */
static kern_return_t
a76_ask(int kind, mach_port_t th, mach_port_t had, mach_port_t next,
	unsigned *wrong)
{
	exception_mask_t	masks[EXC_TYPES_COUNT];
	mach_port_t		ports[EXC_TYPES_COUNT];
	exception_behavior_t	behaviors[EXC_TYPES_COUNT];
	thread_state_flavor_t	flavors[EXC_TYPES_COUNT];
	mach_msg_type_number_t	n = EXC_TYPES_COUNT, i;
	mach_port_t		me = mach_task_self();
	int			puts = kind != A76_GET && kind != A76_GET_OWN;
	kern_return_t		kr;

	if (puts
	    && mach_port_insert_right(me, next, next, MACH_MSG_TYPE_MAKE_SEND)
	       != KERN_SUCCESS)
		(*wrong)++;
	switch (kind) {
	case A76_GET_OWN:
		n = 1;
		kr = thread_get_special_port(th, THREAD_KERNEL_PORT, ports);
		break;
	case A76_SET_OWN:
		kr = thread_set_special_port(th, THREAD_KERNEL_PORT, next);
		break;
	case A76_GET:
		kr = thread_get_exception_ports(th, A76_MASK, masks, &n, ports,
						behaviors, flavors);
		break;
	case A76_SET:
		kr = thread_set_exception_ports(th, A76_MASK, next,
						EXCEPTION_DEFAULT, 0);
		break;
	default:
		kr = thread_swap_exception_ports(th, A76_MASK, next,
						 EXCEPTION_DEFAULT, 0, masks,
						 &n, ports, behaviors, flavors);
		break;
	}
	if (puts)
		(void) mach_port_deallocate(me, next);
	if (kr != KERN_SUCCESS || kind == A76_SET || kind == A76_SET_OWN)
		return kr;
	if (n != 1 || ports[0] != had)
		(*wrong)++;
	for (i = 0; i < n; i++)
		if (MACH_PORT_VALID(ports[i]))
			(void) mach_port_deallocate(me, ports[i]);
	return kr;
}

/* A child whose thread ends it when it is told, and that thread's port. */
static kern_return_t
a76_child(mach_port_t *childp, mach_port_t *thp)
{
	thread_port_array_t	list;
	mach_msg_type_number_t	n = 0;
	kern_return_t		kr;

	kr = a72_start(0, childp);
	if (kr == KERN_SUCCESS)
		kr = task_threads(*childp, &list, &n);
	if (kr != KERN_SUCCESS)
		return kr;
	*thp = n == 1 ? list[0] : MACH_PORT_NULL;
	(void) vm_deallocate(mach_task_self(), (vm_address_t) list,
			     n * sizeof *list);
	return n == 1 ? KERN_SUCCESS : KERN_FAILURE;
}

/* A thread that ends its own task as its exception ports are asked for. */
static int
a76_thread(int round, unsigned *asked, unsigned *refused)
{
	static const char *const	what[A76_KINDS] = {
		"exception port was asked for", "exception port was set",
		"exception port was swapped", "own port was asked for",
		"own port was set"
	};
	mach_port_t		me = mach_task_self();
	mach_port_t		child = MACH_PORT_NULL, th = MACH_PORT_NULL;
	mach_port_t		port[2] = { MACH_PORT_NULL, MACH_PORT_NULL };
	mach_port_status_t	st[2];
	struct act_window	w;
	kern_return_t		kr;
	unsigned		calls = 0, wrong = 0;
	int			kind = round % A76_KINDS, has = 0, left, i;

	memset(st, 0, sizeof st);
	kr = a76_child(&child, &th);
	if (kr == KERN_SUCCESS)
		kr = a76_ports(port);
	if (kr == KERN_SUCCESS)
		kr = a76_ask(A76_SET, th, MACH_PORT_NULL, port[0], &wrong);
	if (kr == KERN_SUCCESS && kind >= A76_GET_OWN)
		kr = a76_ask(A76_SET_OWN, th, MACH_PORT_NULL, port[0], &wrong);
	if (kr != KERN_SUCCESS || wrong != 0) {
		printf("act_test: [76] no child to end itself, or no port for "
		       "its thread's exceptions (0x%x) — WRONG\n", kr);
		return 0;
	}

	a72->end = 1;
	act_window_start(&w, 1);
	do {
		kr = a76_ask(kind, th, port[has], port[!has], &wrong);
		if (kr == KERN_SUCCESS && kind != A76_GET
		    && kind != A76_GET_OWN)
			has = !has;
		calls++;
	} while (kr == KERN_SUCCESS
		 && (calls % 256 != 0 || !act_window_over(&w, A76_BACK_MS)));

	act_window_start(&w, 1);
	while (!a72_gone(child) && !act_window_spent(&w, A76_BACK_MS))
		(void) act_window_nap(&w);
	left = !a69_status(port[0], &st[0]) || !a69_status(port[1], &st[1])
	       || st[0].mps_srights || st[1].mps_srights;
	*asked += calls;
	*refused += kr == KERN_FAILURE;
	i = a72_gone(child) && !left && wrong == 0
	    && a76_ended(kr, KERN_FAILURE);
	if (!i)
		printf("act_test: [76] a thread ended its task as its %s: %u "
		       "times, %u of them wrong, and then 0x%x; the task %s, "
		       "and %s right to send to its ports is left — WRONG "
		       "(#1217)\n", what[kind], calls,
		       wrong, kr, a72_gone(child) ? "is gone" : "is there",
		       left ? "a" : "no");
	(void) mach_port_deallocate(me, th);
	(void) mach_port_deallocate(me, child);
	(void) mach_port_destroy(me, port[0]);
	(void) mach_port_destroy(me, port[1]);
	return i;
}

static int
arm_seventy_six_rights_given_back(void)
{
	mach_port_t	me = mach_task_self();
	vm_address_t	page = 0;
	kern_return_t	kr;
	unsigned	made = 0, late = 0, asked = 0, later = 0;
	int		round, ok = 1;

	kr = vm_allocate(me, &page, vm_page_size, TRUE);
	if (kr == KERN_SUCCESS)
		kr = vm_inherit(me, page, vm_page_size, VM_INHERIT_SHARE);
	if (kr == KERN_SUCCESS)
		kr = task_get_special_port(me, TASK_BOOTSTRAP_PORT, &a76.boot);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [76] no page to share with a child, or no "
		       "bootstrap port (0x%x) — WRONG\n", kr);
		return 0;
	}
	for (round = 0; round < A76_PARENTS && ok; round++)
		ok = a76_parent(round, &made, &late);
	a72 = (struct a72_page *) page;
	for (round = 0; round < A76_THREADS && ok; round++)
		ok = a76_thread(round, &asked, &later);
	a72 = NULL;
	(void) vm_deallocate(me, page, vm_page_size);
	if (MACH_PORT_VALID(a76.boot))
		(void) mach_port_deallocate(me, a76.boot);
	if (ok)
		printf("act_test: [76] %d tasks ended as %u were made from "
		       "them, and %u were refused as the rights had gone; %d "
		       "threads ended their task as their ports were asked for "
		       "%u times, and %u were refused so (#1217)\n",
		       A76_PARENTS, made, late, A76_THREADS, asked, later);
	return ok;
}

/*
 * ── Arm seventy-seven: what a program puts as a special port is a right, and
 *    no more (#1218) ──
 *
 * A thread can be told that another port is its own, and a task's ledgers are
 * among its special ports.  A port that was put in the first place took that of
 * the kernel's own pointer to the thread's, and was disabled and destroyed at
 * the thread's end in place of that one, whoever received from it.  What was
 * put in the others was taken for a ledger, as another task was made from that
 * one and as the task ended, and any port can be put there, or none.  And the
 * ledgers that task_create() was given were neither taken nor given back.
 *
 * So each gets a port of this program's to which nobody else has a right, or no
 * port at all.  Whoever asks is told of it, the kernel's own work goes on
 * without it, and once the thread and the tasks have ended the port is here as
 * it was, with no right to send to it left.
 */
#define	A77_BACK_MS	10000	/* the most a wait here may take */

/* The port is here, and the kernel has `had' rights to send to it. */
static int
a77_senders(mach_port_t port, unsigned had, const char *when)
{
	mach_port_status_t	st;

	memset(&st, 0, sizeof st);
	if (!a69_status(port, &st)) {
		printf("act_test: [77] %s the port that was put there is gone "
		       "— WRONG (#1218)\n", when);
		return 0;
	}
	if (st.mps_srights == (had != 0))
		return 1;
	printf("act_test: [77] %s there is %s right to send to the port that "
	       "was put there — WRONG (#1218)\n", when,
	       st.mps_srights ? "a" : "no");
	return 0;
}

/* `port' put as a special port of a thread's or a task's, and no right to send
 * to it left here. */
static kern_return_t
a77_put(int of_a_thread, mach_port_t whose, int which, mach_port_t port)
{
	mach_port_t	me = mach_task_self();
	kern_return_t	kr;

	kr = mach_port_insert_right(me, port, port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = of_a_thread ? thread_set_special_port(whose, which, port)
			 : task_set_special_port(whose, which, port);
	(void) mach_port_deallocate(me, port);
	return kr;
}

/* A thread that is made and never let go, told of `port'; and it ends. */
static int
a77_thread(mach_port_t port)
{
	mach_port_t		me = mach_task_self(), th = MACH_PORT_NULL;
	mach_port_t		told = MACH_PORT_DEAD;
	struct act_window	w;
	kern_return_t		kr, named;

	kr = thread_create(me, &th);
	if (kr == KERN_SUCCESS)
		kr = a77_put(1, th, THREAD_KERNEL_PORT, port);
	if (kr == KERN_SUCCESS)
		kr = thread_get_special_port(th, THREAD_KERNEL_PORT, &told);
	named = thread_suspend(th);
	if (MACH_PORT_VALID(told))
		(void) mach_port_deallocate(me, told);
	if (kr != KERN_SUCCESS || told != port || named != KERN_SUCCESS) {
		printf("act_test: [77] a thread's own port was put (0x%x), it "
		       "is told of %s, and by its first one it answers 0x%x — "
		       "WRONG (#1218)\n", kr,
		       told == port ? "it" : "another", named);
		return 0;
	}
	if (!a77_senders(port, 1, "with a thread told that it is its own"))
		return 0;
	kr = thread_terminate(th);
	act_window_start(&w, 1);
	while (!a72_gone(th) && !act_window_spent(&w, A77_BACK_MS))
		(void) act_window_nap(&w);
	if (kr != KERN_SUCCESS || !a72_gone(th)) {
		printf("act_test: [77] the thread was ended (0x%x) and is %s "
		       "there — WRONG (#1218)\n", kr,
		       a72_gone(th) ? "not" : "still");
		return 0;
	}
	(void) mach_port_deallocate(me, th);
	return a77_senders(port, 0, "after the end of that thread");
}

/* This thread told of `port' by the trap that says which is its own, and then
 * of its first one again. */
static int
a77_this_thread(mach_port_t port)
{
	mach_port_t	me = mach_task_self(), first = mach_thread_self();
	mach_port_t	told = MACH_PORT_NULL, again;
	kern_return_t	kr, back;

	kr = a77_put(1, first, THREAD_KERNEL_PORT, port);
	if (kr == KERN_SUCCESS)
		told = mach_thread_self();
	back = thread_set_special_port(first, THREAD_KERNEL_PORT, first);
	again = mach_thread_self();
	if (MACH_PORT_VALID(told))
		(void) mach_port_deallocate(me, told);
	if (kr != KERN_SUCCESS || told != port || back != KERN_SUCCESS
	    || again != first) {
		printf("act_test: [77] this thread's own port was put (0x%x) "
		       "and put back (0x%x), and it was told of %s and then "
		       "of %s — WRONG (#1218)\n", kr, back,
		       told == port ? "it" : "another",
		       again == first ? "its first one" : "another");
		return 0;
	}
	(void) mach_port_deallocate(me, again);
	(void) mach_port_deallocate(me, first);
	return a77_senders(port, 0, "once this thread has its own again");
}

/* A task with no ledger of one kind, and `port' for the other, and one that is
 * made from it; and both end. */
static int
a77_ledgers(mach_port_t port)
{
	mach_port_t	me = mach_task_self(), task = MACH_PORT_NULL;
	mach_port_t	made = MACH_PORT_NULL;
	mach_port_t	wired = MACH_PORT_DEAD, paged = MACH_PORT_DEAD;
	kern_return_t	kr, ended;

	kr = task_create(me, NULL, 0, FALSE, &task);
	if (kr == KERN_SUCCESS)
		kr = task_set_special_port(task, TASK_WIRED_LEDGER_PORT,
					   MACH_PORT_NULL);
	if (kr == KERN_SUCCESS)
		kr = a77_put(0, task, TASK_PAGED_LEDGER_PORT, port);
	if (kr == KERN_SUCCESS)
		kr = task_create(task, NULL, 0, FALSE, &made);
	if (kr == KERN_SUCCESS)
		kr = task_get_special_port(made, TASK_WIRED_LEDGER_PORT,
					   &wired);
	if (kr == KERN_SUCCESS)
		kr = task_get_special_port(made, TASK_PAGED_LEDGER_PORT,
					   &paged);
	if (MACH_PORT_VALID(paged))
		(void) mach_port_deallocate(me, paged);
	ended = task_terminate(made);
	if (ended == KERN_SUCCESS)
		ended = task_terminate(task);
	(void) mach_port_deallocate(me, made);
	(void) mach_port_deallocate(me, task);
	if (kr != KERN_SUCCESS || wired != MACH_PORT_NULL || paged != port
	    || ended != KERN_SUCCESS) {
		printf("act_test: [77] a task was made from one with no ledger "
		       "and with a port that is none (0x%x), it has %s and "
		       "%s, and both ended (0x%x) — WRONG (#1218)\n", kr,
		       wired == MACH_PORT_NULL ? "none" : "one",
		       paged == port ? "that port" : "another", ended);
		return 0;
	}
	return a77_senders(port, 0, "after the end of the tasks that had it");
}

/* A task asked for with a ledger, by the message, which libmach sends only
 * where the trap cannot: the trap moves no right. */
#define	A77_REQUEST_ID	2001		/* task_create()'s */

static kern_return_t
a77_by_message(mach_port_t *ledger, mach_port_t *made)
{
	static mach_port_t	reply;
	union {
		struct {
			mach_msg_header_t		h;
			mach_msg_body_t			b;
			mach_msg_ool_ports_descriptor_t	ledgers;
			NDR_record_t			ndr;
			mach_msg_type_number_t		n;
			boolean_t			inherit;
		}	in;
		struct {
			mach_msg_header_t		h;
			mach_msg_body_t			b;
			mach_msg_port_descriptor_t	task;
		}	out;
		struct {
			mach_msg_header_t		h;
			NDR_record_t			ndr;
			kern_return_t			ret;
		}	refused;
		unsigned char			bytes[256];
	}	m;
	mach_msg_return_t	mr;

	if (reply == MACH_PORT_NULL)
		reply = mach_reply_port();
	memset((void *) &m, 0, sizeof m);
	m.in.h.msgh_bits = MACH_MSGH_BITS_COMPLEX |
			   MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					  MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.in.h.msgh_remote_port = mach_task_self();
	m.in.h.msgh_local_port = reply;
	m.in.h.msgh_id = A77_REQUEST_ID;
	m.in.b.msgh_descriptor_count = 1;
	m.in.ledgers.address = ledger;
	m.in.ledgers.count = 1;
	m.in.ledgers.disposition = MACH_MSG_TYPE_COPY_SEND;
	m.in.ledgers.type = MACH_MSG_OOL_PORTS_DESCRIPTOR;
	m.in.ndr = NDR_record;
	m.in.n = 1;
	mr = mach_msg(&m.in.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof m.in,
		      sizeof m, reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS)
		return mr;
	if (!(m.in.h.msgh_bits & MACH_MSGH_BITS_COMPLEX))
		return m.refused.ret;
	*made = m.out.task.name;
	return KERN_SUCCESS;
}

static int
a77_given(mach_port_t port)
{
	mach_port_t	me = mach_task_self(), made = MACH_PORT_NULL;
	mach_port_t	ledger[1];
	kern_return_t	kr;

	ledger[0] = port;
	kr = mach_port_insert_right(me, port, port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr == KERN_SUCCESS) {
		kr = a77_by_message(ledger, &made);
		(void) mach_port_deallocate(me, port);
	}
	if (MACH_PORT_VALID(made)) {
		(void) task_terminate(made);
		(void) mach_port_deallocate(me, made);
	}
	if (kr != KERN_NOT_SUPPORTED) {
		printf("act_test: [77] task_create() was given a ledger and "
		       "answered 0x%x — WRONG (#1218)\n", kr);
		return 0;
	}
	return a77_senders(port, 0, "after task_create() refused it");
}

static int
arm_seventy_seven_special_ports(void)
{
	mach_port_t	port;
	kern_return_t	kr;
	int		ok;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: [77] no port to put anywhere (0x%x) — "
		       "WRONG\n", kr);
		return 0;
	}
	ok = a77_thread(port) && a77_this_thread(port) && a77_ledgers(port)
	     && a77_given(port);
	(void) mach_port_destroy(mach_task_self(), port);
	if (ok)
		printf("act_test: [77] a thread and a task have as a special "
		       "port what was put there, a ledger or not, and it comes "
		       "to no harm as they end (#1218)\n");
	return ok;
}

/*
 * ── Arm seventy-eight: no system call is emulated (#1219) ──
 *
 * A task could have its system calls sent back to it, by a vector of addresses
 * that a program gave.  Nothing here used it, and x86-64 did not look at it;
 * nor did the kernel look at the range that was asked for, before it wrote
 * there.  So none is taken, by either of the calls that gave one, and there is
 * none to be told of.  What is asked for here is the one entry that means
 * nothing.
 */
static int
arm_seventy_eight_nothing_is_emulated(void)
{
	mach_port_t		me = mach_task_self();
	vm_offset_t		none = 0;
	emulation_vector_t	had = NULL;
	mach_msg_type_number_t	n = 0;
	int			start = 0;
	kern_return_t		one, several, told;

	one = task_set_emulation(me, 0, 0);
	several = task_set_emulation_vector(me, 0, &none, 1);
	told = task_get_emulation_vector(me, &start, &had, &n);
	if (told == KERN_SUCCESS && n != 0)
		(void) vm_deallocate(me, (vm_address_t) had, n * sizeof *had);
	if (one == KERN_NOT_SUPPORTED && several == KERN_NOT_SUPPORTED
	    && told == KERN_NOT_SUPPORTED) {
		printf("act_test: [78] no system call is emulated: a task "
		       "takes no vector for that, and has none (#1219)\n");
		return 1;
	}
	printf("act_test: [78] a vector to emulate system calls was given "
	       "(0x%x, 0x%x) and asked for (0x%x) — WRONG (#1219)\n", one,
	       several, told);
	return 0;
}

/*
 * Arm seventy-nine (#1027): TWO THREADS THAT TALK HAVE ONE SLICE BETWEEN THEM.
 *
 * An RPC hands the processor to the server, and its reply hands it back, and
 * neither goes through the run queues: whoever has it goes on with the slice of
 * the one that gave it.  With one of its own each time the two would never come
 * to the end of one, and a thread as good as they are would wait for as long as
 * they talk.  And a slice that is over as a message is on its way is over: the
 * hand-over put out what the clock had asked for, and the two went on until the
 * next tick.
 *
 * C and S talk, on the one processor, beside E, which spins; round robin all
 * three, at one priority, with a quantum of A79_QUANTUM_MS -- which is no
 * number of ticks, so that a slice's end and the next tick are apart.  A turn
 * of the two is over when E has run, and what it lasted is what C adds up from
 * one answer to the next, so that a thread better than the three, which comes
 * in between, adds nothing.  One turn in eight or more that is A79_LATE_US
 * longer than the quantum is WRONG, and so are fewer turns than A79_TURNS in
 * A79_LIMIT_MS.
 *
 * Where nothing ends but at a tick, a turn has until the tick after its
 * quantum.  The kernel says so in its shortest timeout, and is held to it:
 * where most of A79_NAPS naps of a millisecond last less than two, it is WRONG.
 */
#define	A79_NOT_ASKED	(-1)
#define	A79_QUANTUM_MS	7
#define	A79_WORSE	4		/* than this thread, which ends it */
#define	A79_TURNS	100
#define	A79_LIMIT_MS	20000
#define	A79_LATE_US	1000
#define	A79_STEP_US	500		/* a longer one was somebody else's */
#define	A79_NAPS	9
#define	A79_CALL	7901
#define	A79_LAST	7902

union a79_msg {
	mach_msg_header_t	h;
	unsigned char		b[256];
};

static mach_port_t		a79_pset, a79_service;
static int			a79_pri, a79_max;
static volatile int		a79_ready, a79_refused, a79_stop, a79_gone;
static volatile int		a79_owner;	/* 1 C and S, 2 E */
static volatile unsigned	a79_turns, a79_calls;
static unsigned long long	a79_us;		/* TSC counts in one */
static unsigned long long	a79_ran[A79_TURNS + 1];

/* This thread round robin, or as it was. */
static void
a79_policy(int rr)
{
	policy_timeshare_base_data_t	base;
	policy_timeshare_limit_data_t	limit;
	policy_rr_base_data_t		rr_base;
	policy_rr_limit_data_t		rr_limit;
	mach_port_t			self = mach_thread_self();
	kern_return_t			kr;

	if (rr) {
		rr_base.quantum = A79_QUANTUM_MS;
		rr_base.base_priority = a79_pri + A79_WORSE;
		rr_limit.max_priority = a79_pri + A79_WORSE;
		kr = thread_set_policy(self, a79_pset, POLICY_RR,
				       (integer_t *) &rr_base,
				       POLICY_RR_BASE_COUNT,
				       (integer_t *) &rr_limit,
				       POLICY_RR_LIMIT_COUNT);
	} else {
		base.base_priority = a79_pri;
		limit.max_priority = a79_max;
		kr = thread_set_policy(self, a79_pset, POLICY_TIMESHARE,
				       (integer_t *) &base,
				       POLICY_TIMESHARE_BASE_COUNT,
				       (integer_t *) &limit,
				       POLICY_TIMESHARE_LIMIT_COUNT);
	}
	if (kr != KERN_SUCCESS)
		(void) __sync_fetch_and_add(&a79_refused, 1);
	(void) mach_port_deallocate(mach_task_self(), self);
}

static void
a79_begin(void)
{
	a79_policy(1);
	(void) __sync_fetch_and_add(&a79_ready, 1);
	while (a79_ready < 3)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
}

static void *
a79_end(void)
{
	a79_policy(0);
	(void) __sync_fetch_and_add(&a79_gone, 1);
	return NULL;
}

static void *
a79_server(void *arg)
{
	union a79_msg		m;
	mach_msg_option_t	opt = MACH_RCV_MSG;
	int			last = 0;

	(void) arg;
	a79_begin();
	while (mach_msg(&m.h, opt, opt & MACH_SEND_MSG ? sizeof m.h : 0,
			last ? 0 : sizeof m,
			last ? MACH_PORT_NULL : a79_service,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) ==
	       MACH_MSG_SUCCESS && !last) {
		last = m.h.msgh_id == A79_LAST;
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
		m.h.msgh_size = sizeof m.h;
		m.h.msgh_local_port = MACH_PORT_NULL;
		opt = last ? MACH_SEND_MSG : MACH_SEND_MSG | MACH_RCV_MSG;
	}
	return a79_end();
}

static void *
a79_client(void *arg)
{
	union a79_msg		m;
	mach_port_t		reply = *(mach_port_t *) arg;
	unsigned long long	last, now, ran = 0;
	int			turn = -1, id;

	a79_begin();
	last = __builtin_ia32_rdtsc();
	do {
		id = a79_stop ? A79_LAST : A79_CALL;
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					       MACH_MSG_TYPE_MAKE_SEND_ONCE);
		m.h.msgh_size = sizeof m.h;
		m.h.msgh_remote_port = a79_service;
		m.h.msgh_local_port = reply;
		m.h.msgh_id = id;
		if (mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof m.h,
			     sizeof m, reply, MACH_MSG_TIMEOUT_NONE,
			     MACH_PORT_NULL) != MACH_MSG_SUCCESS)
			break;
		now = __builtin_ia32_rdtsc();
		if (a79_owner != 1) {		/* E has run since */
			a79_owner = 1;
			if (turn >= 0 && turn < A79_TURNS)
				a79_ran[turn] = ran;
			a79_turns = (unsigned) ++turn;
			ran = 0;
		} else if (now - last < A79_STEP_US * a79_us)
			ran += now - last;
		last = now;
		a79_calls++;
	} while (id != A79_LAST);
	return a79_end();
}

static void *
a79_equal(void *arg)
{
	(void) arg;
	a79_begin();
	while (!a79_stop) {
		a79_owner = 2;
		__asm__ volatile ("pause");
	}
	return a79_end();
}

static int
arm_seventy_nine_one_slice(void)
{
	mach_port_t			host, reply, self;
	struct policy_timeshare_info	ts;
	mach_msg_type_number_t		n = POLICY_TIMESHARE_INFO_COUNT;
	pthread_t			th[3];
	unsigned			i, ms, turns, late = 0, soon = 0;
	unsigned			over = A79_LATE_US;
	unsigned long long		us, most = 0, sum = 0, t0;
	kern_return_t			kr;
	int				ok, least = least_timeout_ms();

	if (processors() != 1) {
		printf("act_test: [79] two threads that talk and one beside "
		       "them — NOT ASKED, with more than one processor each "
		       "has its own (#1027)\n");
		return A79_NOT_ASKED;
	}
	self = mach_thread_self();
	kr = thread_info(self, THREAD_SCHED_TIMESHARE_INFO, (thread_info_t) &ts,
			 &n);
	(void) mach_port_deallocate(mach_task_self(), self);
	if (kr != KERN_SUCCESS || default_pset(&a79_pset) != KERN_SUCCESS) {
		printf("act_test: [79] NOT ASKED — no processor set to give a "
		       "thread a policy by\n");
		return A79_NOT_ASKED;
	}
	a79_pri = ts.base_priority;
	a79_max = ts.max_priority;
	host = mach_host_self();
	a79_us = arm_tsc_a_ms(host) / 1000;
	(void) mach_port_deallocate(mach_task_self(), host);
	if (least > 1) {
		for (i = 0; i < A79_NAPS; i++) {
			t0 = a56_rdtsc();
			(void) nap(1);
			soon += a56_rdtsc() - t0 < 2000 * a79_us;
		}
		if (soon > A79_NAPS / 2) {
			printf("act_test: [79] %u of %u naps of a millisecond "
			       "took less than two, where no timeout is under "
			       "%d as the kernel says — WRONG (#1027)\n", soon,
			       A79_NAPS, least);
			(void) mach_port_deallocate(mach_task_self(), a79_pset);
			return 0;
		}
		over += (unsigned) least * 1000;
	}
	a79_service = arm_own_port(79);
	reply = arm_own_port(79);
	if (a79_service == MACH_PORT_NULL || reply == MACH_PORT_NULL)
		return 0;
	if (pthread_create(&th[0], NULL, a79_server, NULL) != 0 ||
	    pthread_create(&th[1], NULL, a79_client, &reply) != 0 ||
	    pthread_create(&th[2], NULL, a79_equal, NULL) != 0) {
		printf("act_test: [79] pthread_create failed — WRONG\n");
		return 0;
	}
	for (ms = 0; ms < A79_LIMIT_MS && a79_turns < A79_TURNS; ms += 50)
		(void) nap(50);
	turns = a79_turns < A79_TURNS ? a79_turns : A79_TURNS;
	a79_stop = 1;
	for (i = 0; i < 3; i++)
		(void) pthread_join(th[i], NULL);
	(void) mach_port_destroy(mach_task_self(), a79_service);
	(void) mach_port_destroy(mach_task_self(), reply);
	(void) mach_port_deallocate(mach_task_self(), a79_pset);

	if (a79_refused) {
		printf("act_test: [79] NOT ASKED — %d changes of policy were "
		       "refused (#1027)\n", a79_refused);
		return A79_NOT_ASKED;
	}
	/* The first began before E did. */
	for (i = 1; i < turns; i++) {
		us = a79_ran[i] / a79_us;
		sum += us;
		if (us > most)
			most = us;
		late += us > A79_QUANTUM_MS * 1000 + over;
	}
	ok = turns == A79_TURNS && late * 8 < turns;
	printf("act_test: [79] two threads that talk, %u calls in all, had %u "
	       "turns of %u beside one as good as they are: %llu us each, "
	       "%llu at most, %u over their one quantum of %u by %u or more%s "
	       "(#1027)\n",
	       a79_calls, turns, A79_TURNS, turns > 1 ? sum / (turns - 1) : 0,
	       most, late, A79_QUANTUM_MS * 1000, over,
	       ok ? "" : " — WRONG");
	return ok;
}

int
main(int argc, char **argv)
{
	kern_return_t	kr;
	int		passed = 0, arm_one_passed, arms = 19, r;

	(void) argc;
	(void) argv;

	printf("act_test: started (#475, #474)\n");

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&nap_port);
	if (kr != KERN_SUCCESS) {
		printf("act_test: no port to wait on (%d) — WRONG\n", kr);
		return 1;
	}

	arm_one_passed = timed(1, arm_one_terminate_in_exception);
	passed += arm_one_passed;
	passed += timed(2, arm_two_abort_in_mach_msg);
	passed += timed(3, arm_three_suspend_in_mach_msg);
	arms++;		/* arm seventy-one, #1017: beside the two above */
	passed += timed(71, arm_seventy_one_stops_itself);
	passed += timed(4, arm_four_state_of_a_thread_in_a_trap);
	passed += timed(5, arm_five_registers_a_trap_leaves);
	passed += timed(7, arm_seven_suspend_in_page_faults);

	/*
	 * An arm that was not asked is not an arm that passed: at more than
	 * one processor this one says NOT ASKED, and the count below is of the
	 * arms that were.
	 */
	r = timed(8, arm_eight_suspend_a_spinner);
	if (r == ARM8_NOT_ASKED)
		arms--;
	else
		passed += r;

	passed += timed(9, arm_nine_refused_create_running);
	passed += timed(10, arm_ten_abort_an_rpc_with_its_reply_on_the_way);
	passed += timed(11, arm_eleven_abort_a_thread_that_keeps_asking);
	r = timed(12, arm_twelve_look_at_the_reply_port);
	if (r < 0)		/* not asked is not passed (arm eight) */
		arms--;
	else
		passed += r;
	r = timed(13, arm_thirteen_message_to_a_receiver_being_read);
	if (r == ARM13_NOT_ASKED)	/* not asked is not passed (arm eight) */
		arms--;
	else
		passed += r;
	r = timed(14, arm_fourteen_terminate_inside_traps);
	if (r == ARM14_NOT_ASKED)	/* not asked is not passed (arm eight) */
		arms--;
	else
		passed += r;
	arms++;		/* arm twenty, #783: counted here, beside its call */
	r = timed(20, arm_twenty_no_empty_activation);
	if (r < 0)
		arms--;
	else
		passed += r;
	arms++;		/* arm twenty-one, #786 */
	r = timed(21, arm_twenty_one_set_limit_never_raises);
	if (r < 0)
		arms--;
	else
		passed += r;
	arms++;		/* arm twenty-three, #786: harmless even ablated */
	r = timed(23, arm_twenty_three_float_state_is_what_the_thread_finds);
	if (r < 0)
		arms--;
	else
		passed += r;
	arms++;		/* arm twenty-four, #786: harmless even ablated */
	r = timed(24, arm_twenty_four_initial_reads_initial);
	if (r < 0)
		arms--;
	else
		passed += r;
	arms++;		/* arm twenty-five, #786 */
	r = timed(25, arm_twenty_five_fifo_rr_need_the_set);
	if (r < 0)
		arms--;
	else
		passed += r;

	/*
	 * Down here, after everything above has printed, for arm sixteen's
	 * reason: on a healthy tree it is refused and returns, but on the
	 * processor_exit ablation the action thread panics (#453).
	 */
	arms++;		/* arm twenty-two, #786 */
	r = timed(22, arm_twenty_two_processor_ports_are_privileged);
	if (r < 0)
		arms--;
	else
		passed += r;
	arms++;		/* arm twenty-six, #771 */
	r = timed(26, arm_twenty_six_a_receive_that_slept_keeps_six);
	if (r < 0)
		arms--;
	else
		passed += r;

	arms++;		/* arm twenty-seven, #808 */
	passed += timed(27, arm_twenty_seven_send_size_cannot_take_the_trailer);
	arms++;		/* arm twenty-eight, #808 */
	passed += timed(28, arm_twenty_eight_send_past_the_inline_limit);
	arms++;		/* arm twenty-nine, #808 */
	passed += timed(29, arm_twenty_nine_receive_measured_with_its_trailer);
	arms++;		/* arm thirty, #808 */
	passed += timed(30, arm_thirty_scatter_list_one_word_short);
	arms++;		/* arm thirty-one, #840 */
	passed += timed(31, arm_thirty_one_descriptor_count_past_the_message);
	arms++;		/* arm thirty-two, #841 */
	passed += timed(32, arm_thirty_two_exception_answered_too_large);
	arms++;		/* arm thirty-three, #842 */
	passed += timed(33, arm_thirty_three_trailer_not_there);
	arms++;		/* arm thirty-four, #844 */
	passed += timed(34, arm_thirty_four_rpc_reply_seqno);
	arms++;		/* arm thirty-five, #843 */
	passed += timed(35, arm_thirty_five_port_array_with_no_room);
	arms++;		/* arm thirty-six, #810 */
	passed += timed(36, arm_thirty_six_vm_write_small_physical_copy);
	arms++;		/* arm thirty-seven, #812 */
	passed += timed(37, arm_thirty_seven_snapshot_of_untouched_memory);
	arms++;		/* arm thirty-eight, #813 */
	passed += timed(38, arm_thirty_eight_task_wire_unprivileged);
	arms++;		/* arm thirty-nine, #777 */
	r = timed(39, arm_thirty_nine_lost_bet_undone);
	if (r < 0)
		arms--;
	else
		passed += r;
	arms++;		/* arm forty, #777 */
	r = timed(40, arm_forty_nothing_after_the_hand_off);
	if (r < 0)
		arms--;
	else
		passed += r;
	arms++;		/* arm forty-one, #867 */
	passed += timed(41, arm_forty_one_body_disposition);
	arms++;		/* arm forty-two, #870 */
	passed += timed(42, arm_forty_two_simple_message_scattered);
	arms++;		/* arm forty-three, #871 */
	passed += timed(43, arm_forty_three_receive_gives_back);
	arms++;		/* arm forty-four, #880 */
	passed += timed(44, arm_forty_four_index_zero_name);
	arms++;		/* arm forty-five, #881 */
	r = timed(45, arm_forty_five_parked_sender);
	if (r < 0)
		arms--;
	else
		passed += r;
	arms++;		/* arm forty-six, #887 */
	passed += timed(46, arm_forty_six_exception_flavor);
	arms++;		/* arm forty-seven, #887 */
	r = timed(47, arm_forty_seven_failed_state_gives_back);
	if (r < 0)
		arms--;
	else
		passed += r;
	arms++;		/* arm sixty, #892 */
	passed += timed(60, arm_sixty_handler_shown_the_state);
	arms++;		/* arm fifty, #851 */
	passed += timed(50, arm_fifty_holes_come_back_zero);
	arms++;		/* arm forty-eight, #889 */
	passed += timed(48, arm_forty_eight_hint_and_lock_order);
	arms++;		/* arm forty-nine, #869 */
	passed += timed(49, arm_forty_nine_subsystem_released_once);
	arms++;		/* arm fifty-one, #868 */
	passed += timed(51, arm_fifty_one_rights_that_left);
	arms++;		/* arm fifty-two, #414 */
	passed += timed(52, arm_fifty_two_fs_base_goes_with_the_thread);
	arms++;		/* arm fifty-three, #414 */
	passed += timed(53, arm_fifty_three_threads_fault_together);
	arms++;		/* arm fifty-nine, #1144 */
	passed += timed(59, arm_fifty_nine_threads_fault_at_their_own_ports);
	arms++;		/* arm fifty-seven, #940 */
	passed += timed(57, arm_fifty_seven_dead_space);
	arms++;		/* arm fifty-six, #925 */
	r = timed(56, arm_fifty_six_abort_reaches_user_mode);
	if (r == ARM56_NOT_ASKED)	/* not asked is not passed (arm eight) */
		arms--;
	else
		passed += r;
	arms++;		/* arm fifty-five, #935: before [54], which [16] follows */
	passed += timed(55, arm_fifty_five_created_while_suspended);
	arms++;		/* arm fifty-four, #935 */
	passed += timed(54, arm_fifty_four_create_on_a_dying_task);
	arms++;		/* arm fifty-eight, #963 */
	passed += timed(58, arm_fifty_eight_task_name);
	arms++;		/* arm sixty-one, #1192 */
	passed += timed(61, arm_sixty_one_threads_stop_each_other);
	arms++;		/* arm sixty-two, #1192 */
	passed += timed(62, arm_sixty_two_ended_as_they_stop_each_other);
	arms++;		/* arm sixty-three, #1192 */
	passed += timed(63, arm_sixty_three_interrupted_stop_is_told);
	arms++;		/* arm sixty-four, #1192 */
	passed += timed(64, arm_sixty_four_ender_aborted_and_stopped);
	arms++;		/* arm sixty-five, #1192 */
	r = timed(65, arm_sixty_five_a_stop_keeps_a_depression);
	if (r == ARM65_NOT_ASKED)	/* not asked is not passed */
		arms--;
	else
		passed += r;
	arms++;		/* arm sixty-six, #1192 */
	r = timed(66, arm_sixty_six_aborted_as_it_makes_threads);
	if (r == ARM66_NOT_ASKED)	/* not asked is not passed */
		arms--;
	else
		passed += r;
	arms++;		/* arm sixty-seven, #1198 */
	passed += timed(67, arm_sixty_seven_registers_given_in_a_call);
	arms++;		/* arm sixty-eight, #1198 */
	passed += timed(68, arm_sixty_eight_the_address_of_its_own_fault);
	arms++;		/* arm sixty-nine, #1199 */
	passed += timed(69, arm_sixty_nine_a_notice_refused);
	arms++;		/* arm seventy, #1199 */
	passed += timed(70, arm_seventy_a_pagers_call_fails);
	arms++;		/* arm seventy-two, #1205 */
	passed += timed(72, arm_seventy_two_ends_with_its_maker);
	arms++;		/* arm seventy-three, #1211 */
	passed += timed(73, arm_seventy_three_names_another_port);
	arms++;		/* arm seventy-four, #1212 */
	passed += timed(74, arm_seventy_four_neither_is_made);
	arms++;		/* arm seventy-five, #1210 */
	passed += timed(75, arm_seventy_five_made_as_its_task_ends);
	arms++;		/* arm seventy-six, #1217 */
	passed += timed(76, arm_seventy_six_rights_given_back);
	arms++;		/* arm seventy-seven, #1218 */
	passed += timed(77, arm_seventy_seven_special_ports);
	arms++;		/* arm seventy-eight, #1219 */
	passed += timed(78, arm_seventy_eight_nothing_is_emulated);
	arms++;		/* arm seventy-nine, #1027 */
	r = timed(79, arm_seventy_nine_one_slice);
	if (r == A79_NOT_ASKED)		/* not asked is not passed */
		arms--;
	else
		passed += r;

	/*
	 * Before arm six, and after everything above has printed: on a healthy
	 * tree this arm only asks a trap and an RPC to refuse and returns, but on
	 * the #752 ablation it provokes the same kind of machine stop arm six
	 * does, so it belongs down here beside it.
	 */
	r = timed(16, arm_sixteen_name_not_copied_out);
	if (r == ARM16_NOT_ASKED)	/* #1045: as arms eight and thirteen */
		arms--;
	else
		passed += r;

	passed += timed(15, arm_fifteen_kernel_task_needs_privilege);
	passed += timed(19, arm_nineteen_last_page_unmapped);

	/*
	 * ⚠️ Last, and not by accident.  On a healthy tree this is the only arm
	 * that can stop the machine: it makes the kernel take a fault on its own
	 * return instruction, and if that fault is not attributed to the thread
	 * that caused it, nothing after this line runs.  Everything the other
	 * arms have to say is already printed by the time it is provoked.
	 */
	r = timed(6, arm_six_non_canonical_return);
	if (r < 0)			/* under TCG: looked_before_iretq() */
		arms--;
	else
		passed += r;

	/*
	 * And the two IRETQ returns after it (#780), for the same reason: each
	 * can stop the machine on a kernel without the fix, and does nothing to
	 * one with it.
	 */
	r = timed(17, arm_seventeen_start_at_a_noncanonical_rip);
	if (r < 0)
		arms--;
	else
		passed += r;
	r = timed(18, arm_eighteen_stopped_in_a_trap);
	if (r < 0)
		arms--;
	else
		passed += r;

	/*
	 * The last thing arm one is owed, asked now that the two arms after it
	 * have kept the machine busy for a while: a terminated thread must not
	 * have run any of its own code again.
	 */
	if (arm_one_thread_ran_on) {
		printf("act_test: [1] the terminated thread resumed past its "
		       "fault after all — WRONG\n");
		/* Once: an arm that already failed is not failed again. */
		if (arm_one_passed)
			passed--;
	}

	say_arm_times();
	printf("act_test: %d of %d arms passed%s\n", passed, arms,
	       passed == arms ? "" : " -- WRONG");

	/*
	 * 🔴 IT ENDS -- see the note at the end of fault_test's main for why
	 * the reason that used to be here was never true (#513).
	 *
	 * ⚠️ This said exit() for one commit, because arm one KILLS a thread
	 * with thread_terminate and does not join it, so libpthreads' count of
	 * live threads never comes back down and a `return' waited to be joined
	 * by a thread the kernel had destroyed.  That was treating the symptom:
	 * a return from main() is exit() by definition, and it is crt0's path
	 * that had to say so.  It does now, so this is a plain return again --
	 * which is what every other program in the bundle writes.
	 */
	return passed == arms ? 0 : 1;
}
