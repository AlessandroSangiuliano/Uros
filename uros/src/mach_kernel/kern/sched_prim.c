/*
 * Copyright 1991-1998 by Open Software Foundation, Inc. 
 *              All Rights Reserved 
 *  
 * Permission to use, copy, modify, and distribute this software and 
 * its documentation for any purpose and without fee is hereby granted, 
 * provided that the above copyright notice appears in all copies and 
 * that both the copyright notice and this permission notice appear in 
 * supporting documentation. 
 *  
 * OSF DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE 
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS 
 * FOR A PARTICULAR PURPOSE. 
 *  
 * IN NO EVENT SHALL OSF BE LIABLE FOR ANY SPECIAL, INDIRECT, OR 
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM 
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN ACTION OF CONTRACT, 
 * NEGLIGENCE, OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION 
 * WITH THE USE OR PERFORMANCE OF THIS SOFTWARE. 
 */
/*
 * MkLinux
 */
/* CMU_HIST */
/*
 * Revision 2.18.4.5  92/04/30  11:59:17  bernadat
 * 	Increased MAX_STUCK_THREADS to 64
 * 	[92/03/19            bernadat]
 * 
 * Revision 2.18.4.4  92/03/28  10:10:15  jeffreyh
 * 	Pick up changes from MK71
 * 	[92/03/20  13:16:25  jeffreyh]
 * 
 * Revision 2.19  92/02/19  16:06:35  elf
 * 	Added argument to compute_priority.  We dont always want to do
 * 	a reschedule right away.
 * 	[92/01/19            rwd]
 * 
 * Revision 2.18.4.3  92/03/03  16:20:15  jeffreyh
 * 	Fix printf
 * 	[92/02/25            jeffreyh]
 * 
 * Revision 2.18.4.2  92/02/21  14:26:59  jsb
 * 	Removed spurious newline.
 * 
 * Revision 2.18.4.1  92/02/18  19:10:20  jeffreyh
 * 	Increased MAX_STUCK_THREADS to 64
 * 	[92/02/11  08:01:16  bernadat]
 * 
 * Revision 2.18  91/09/04  11:28:26  jsb
 * 	Add a temporary hack to thread_dispatch for i860 support:
 * 	don't panic if thread->state is TH_WAIT.
 * 	[91/09/04  09:24:43  jsb]
 * 
 * Revision 2.17  91/08/24  11:59:46  af
 * 	Final form of do_priority_computation was missing a pair of parenthesis.
 * 	[91/07/19            danner]
 * 
 * Revision 2.16  91/07/31  17:47:27  dbg
 * 	When re-invoking the running thread (thread_block, thread_run):
 * 	. Mark the thread interruptible.
 * 	. If there is a continuation, call it instead of returning.
 * 	[91/07/26            dbg]
 * 
 * 	Fix timeout race.
 * 	[91/05/23            dbg]
 * 
 * 	Revised scheduling state machine.
 * 	[91/05/22            dbg]
 * 
 * Revision 2.15  91/05/18  14:32:58  rpd
 * 	Added check_simple_locks to thread_block and thread_run.
 * 	[91/05/02            rpd]
 * 	Changed recompute_priorities to use a private timer.
 * 	Changed thread_timeout_setup to initialize depress_timer.
 * 	[91/03/31            rpd]
 * 
 * 	Updated thread_invoke to check stack_privilege.
 * 	[91/03/30            rpd]
 * 
 * Revision 2.14  91/05/14  16:46:16  mrt
 * 	Correcting copyright
 * 
 * Revision 2.13  91/05/08  12:48:33  dbg
 * 	Distinguish processor sets from run queues in choose_pset_thread!
 * 	Remove (long dead) 'someday' code.
 * 	[91/04/26  14:43:26  dbg]
 * 
 * Revision 2.12  91/03/16  14:51:09  rpd
 * 	Added idle_thread_continue, sched_thread_continue.
 * 	[91/01/20            rpd]
 * 
 * 	Allow swapped threads on the run queues.
 * 	Added thread_invoke, thread_select.
 * 	Reorganized thread_block, thread_run.
 * 	Changed the AST interface; idle_thread checks for ASTs now.
 * 	[91/01/17            rpd]
 * 
 * Revision 2.11  91/02/05  17:28:57  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:16:51  mrt]
 * 
 * Revision 2.10  91/01/08  15:16:38  rpd
 * 	Added KEEP_STACKS support.
 * 	[91/01/06            rpd]
 * 	Added thread_continue_calls counter.
 * 	[91/01/03  22:07:43  rpd]
 * 
 * 	Added continuation argument to thread_run.
 * 	[90/12/11            rpd]
 * 	Added continuation argument to thread_block/thread_continue.
 * 	Removed FAST_CSW conditionals.
 * 	[90/12/08            rpd]
 * 
 * 	Removed thread_swap_tick.
 * 	[90/11/11            rpd]
 * 
 * Revision 2.9  90/09/09  14:32:36  rpd
 * 	Removed do_pset_scan call from sched_thread.
 * 	[90/08/30            rpd]
 * 
 * Revision 2.8  90/08/07  22:22:54  rpd
 * 	Fixed casting of a volatile comparison: the non-volatile should be casted or else.
 * 	Removed silly set_leds() mips thingy.
 * 	[90/08/07  15:56:08  af]
 * 
 * Revision 2.7  90/08/07  17:58:55  rpd
 * 	Removed sched_debug; converted set_pri, update_priority,
 * 	and compute_my_priority to real functions.
 * 	Picked up fix for thread_block, to check for processor set mismatch.
 * 	Record last processor info on all multiprocessors.
 * 	[90/08/07            rpd]
 * 
 * Revision 2.6  90/06/02  14:55:49  rpd
 * 	Updated to new scheduling technology.
 * 	[90/03/26  22:16:03  rpd]
 * 
 * Revision 2.5  90/01/11  11:43:51  dbg
 * 	Check for cpu shutting down on exit from idle loop - next_thread
 * 	will be THREAD_NULL in this case.
 * 	[90/01/03            dbg]
 * 
 * 	Make sure cpu is marked active on all exits from idle loop.
 * 	[89/12/11            dbg]
 * 
 * 	Removed more lint.
 * 	[89/12/05            dbg]
 * 
 * 	DLB's scheduling changes in thread_block don't work if partially
 * 	applied; a thread can run in two places at once.  Revert to old
 * 	code, pending a complete merge.
 * 	[89/12/04            dbg]
 * 
 * Revision 2.4  89/11/29  14:09:11  af
 * 	On Mips, delay setting of active_threads inside load_context,
 * 	or we might take exceptions in an embarassing state.
 * 	[89/11/03  17:00:04  af]
 * 
 * 	Long overdue fix: the pointers that the idle thread uses to check
 * 	for someone to become runnable are now "volatile".  This prevents
 * 	smart compilers from overoptimizing (e.g. Mips).
 * 
 * 	While looking for someone to run in the idle_thread(), rotate
 * 	console lights on Mips to show we're alive [useful when machine
 * 	becomes catatonic].
 * 	[89/10/28            af]
 * 
 * Revision 2.3  89/09/08  11:26:22  dbg
 * 	Add extra thread state cases to thread_switch, since it may now
 * 	be called by a thread about to block.
 * 	[89/08/22            dbg]
 * 
 * Revision 2.16.2.1  91/08/19  13:45:35  danner
 * 	Final form of do_priority_computation was missing a pair of parenthesis.
 * 	[91/07/19            danner]
 * 
 * 19-Dec-88  David Golub (dbg) at Carnegie-Mellon University
 *	Changes for MACH_KERNEL:
 *	. Import timing definitions from sys/time_out.h.
 *	. Split uses of PMAP_ACTIVATE and PMAP_DEACTIVATE into
 *	  separate _USER and _KERNEL macros.
 *
 * Revision 2.8  88/12/19  02:46:33  mwyoung
 * 	Corrected include file references.  Use <kern/macro_help.h>.
 * 	[88/11/22            mwyoung]
 * 	
 * 	In thread_wakeup_with_result(), only lock threads that have the
 * 	appropriate wait_event.  Both the wait_event and the hash bucket
 * 	links are only modified with both the thread *and* hash bucket
 * 	locked, so it should be safe to read them with either locked.
 * 	
 * 	Documented the wait event mechanism.
 * 	
 * 	Summarized ancient history.
 * 	[88/11/21            mwyoung]
 * 
 * Revision 2.7  88/08/25  18:18:00  mwyoung
 * 	Corrected include file references.
 * 	[88/08/22            mwyoung]
 * 	
 * 	Avoid unsigned computation in wait_hash.
 * 	[88/08/16  00:29:51  mwyoung]
 * 	
 * 	Add priority check to thread_check; make queue index unsigned,
 * 	so that checking works correctly at all.
 * 	[88/08/11  18:47:55  mwyoung]
 * 
 * 11-Aug-88  David Black (dlb) at Carnegie-Mellon University
 *	Support ast mechanism for threads.  Thread from local_runq gets
 *	minimum quantum to start.
 *
 *  9-Aug-88  David Black (dlb) at Carnegie-Mellon University
 *	Moved logic to detect and clear next_thread[] dispatch to
 *	idle_thread() from thread_block().
 *	Maintain first_quantum field in thread instead of runrun.
 *	Changed preempt logic in thread_setrun.
 *	Avoid context switch if current thread is still runnable and
 *	processor would go idle as a result.
 *	Added scanner to unstick stuck threads.
 *
 * Revision 2.6  88/08/06  18:25:03  rpd
 * Eliminated use of kern/mach_ipc_defs.h.
 * 
 * 10-Jul-88  David Golub (dbg) at Carnegie-Mellon University
 *	Check for negative priority (BUG) in thread_setrun.
 *
 * Revision 2.5  88/07/20  16:39:35  rpd
 * Changed "NCPUS > 1" conditionals that were eliminating dead
 * simple locking code to MACH_SLOCKS conditionals.
 * 
 *  7-Jul-88  David Golub (dbg) at Carnegie-Mellon University
 *	Split uses of PMAP_ACTIVATE and PMAP_DEACTIVATE into separate
 *	_USER and _KERNEL macros.
 *
 * 15-Jun-88  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Removed excessive thread_unlock() occurrences in thread_wakeup.
 *	Problem discovered and solved by Richard Draves.
 *
 * Historical summary:
 *
 *	Redo priority recomputation. [dlb, 29 feb 88]
 *	New accurate timing. [dlb, 19 feb 88]
 *	Simplified choose_thread and thread_block. [dlb, 18 dec 87]
 *	Add machine-dependent hooks in idle loop. [dbg, 24 nov 87]
 *	Quantum scheduling changes. [dlb, 14 oct 87]
 *	Replaced scheduling logic with a state machine, and included
 *	 timeout handling. [dbg, 05 oct 87]
 *	Deactivate kernel pmap in idle_thread. [dlb, 23 sep 87]
 *	Favor local_runq in choose_thread. [dlb, 23 sep 87]
 *	Hacks for master processor handling. [rvb, 12 sep 87]
 *	Improved idle cpu and idle threads logic. [dlb, 24 aug 87]
 *	Priority computation improvements. [dlb, 26 jun 87]
 *	Quantum-based scheduling. [avie, dlb, apr 87]
 *	Improved thread swapper. [avie, 13 mar 87]
 *	Lots of bug fixes. [dbg, mar 87]
 *	Accurate timing support. [dlb, 27 feb 87]
 *	Reductions in scheduler lock contention. [dlb, 18 feb 87]
 *	Revise thread suspension mechanism. [avie, 17 feb 87]
 *	Real thread handling [avie, 31 jan 87]
 *	Direct idle cpu dispatching. [dlb, 19 jan 87]
 *	Initial processor binding. [avie, 30 sep 86]
 *	Initial sleep/wakeup. [dbg, 12 jun 86]
 *	Created. [avie, 08 apr 86]
 */
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990,1989,1988,1987 Carnegie Mellon University
 * All Rights Reserved.
 * 
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 * 
 * CARNEGIE MELLON ALLOWS FREE USE OF THIS SOFTWARE IN ITS "AS IS"
 * CONDITION.  CARNEGIE MELLON DISCLAIMS ANY LIABILITY OF ANY KIND FOR
 * ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 * 
 * Carnegie Mellon requests users of this software to return to
 * 
 *  Software Distribution Coordinator  or  Software.Distribution@CS.CMU.EDU
 *  School of Computer Science
 *  Carnegie Mellon University
 *  Pittsburgh PA 15213-3890
 * 
 * any improvements or extensions that they make and grant Carnegie Mellon
 * the rights to redistribute these changes.
 */
/*
 */
/*
 *	File:	sched_prim.c
 *	Author:	Avadis Tevanian, Jr.
 *	Date:	1986
 *
 *	Scheduling primitives
 *
 */

#include <cpus.h>
#include <mach_rt.h>
#include <mach_kdb.h>
#include <simple_clock.h>
#include <mach_host.h>
#include <hw_footprint.h>
#include <fast_tas.h>
#include <power_save.h>
#include <fast_idle.h>
#include <task_swapper.h>

#include <ddb/db_output.h>
#include <mach/machine.h>
#include <kern/ast.h>
#include <kern/counters.h>
#include <kern/cpu_number.h>
#include <kern/etap_macros.h>
#include <kern/lock.h>
#include <kern/macro_help.h>
#include <kern/machine.h>
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/queue.h>
#include <kern/rcu.h>
#include <kern/sched.h>
#include <mach/clock_types.h>		/* TIME_ABSOLUTE, TIME_RELATIVE (#1025) */
#include <kern/sched_prim.h>
#include <kern/syscall_profile.h>	/* #411 */
#include <kern/ipc_sched.h>
#include <kern/syscall_subr.h>
#include <kern/thread.h>
#include <kern/thread_swap.h>
#include <kern/thread_switch.h>		/* #1072 */
#include <machine/slice.h>		/* #1027 */
#include <kern/cpu_time.h>		/* #788: thread_timer_delta */
#include <kern/time_out.h>
#include <kern/uslock_census.h>		/* #486 */
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <mach/policy.h>

#if	TASK_SWAPPER
#include <kern/task_swap.h>
extern int task_swap_on;
#endif	/* TASK_SWAPPER */

extern int hz;

unsigned	sched_slice_us = SCHED_SLICE_US;	/* #1027 */

unsigned	sched_tick;

#if	SIMPLE_CLOCK
int		sched_usec;
#endif	/* SIMPLE_CLOCK */

thread_t	sched_thread_id;

/* Forwards */
void		wait_queue_init(void);

void		set_pri(
			thread_t	th,
			int		pri,
			int		resched);

thread_t	choose_pset_thread(
			processor_t		myprocessor,
			processor_set_t		pset);

#if	NCPUS > 1
thread_t	choose_thread(
			processor_t		myprocessor);
#endif	/*NCPUS > 1*/

int		run_queue_enqueue(
			run_queue_t	rq,
			thread_t	th,
			boolean_t	tail);

void		idle_thread_continue(void);
void		do_thread_scan(void);
static void	do_runq_scan(
			run_queue_t	runq,
			queue_t		stuck);

#if	FAST_IDLE
int		idle_thread_loop(int);
#endif	/* FAST_IDLE */

void		dump_run_queues(run_queue_t);
void		dump_run_queue_struct( run_queue_t );
void		dump_processor( processor_t );
void		dump_processor_set( processor_set_t );

#if	DEBUG
void		checkrq(
			run_queue_t	rq,
			char		*msg);

void		thread_check(
			thread_t	th,
			run_queue_t	rq);

#endif	/*DEBUG*/

/* #1025: once a second, on the master's queue, by its softclock thread. */
static struct callout	recompute_priorities_callout;

/*
 *	State machine
 *
 * states are combinations of:
 *  R	running
 *  W	waiting (or on wait queue)
 *  N	non-interruptible
 *  O	swapped out
 *  I	being swapped in
 *
 * init	action 
 *	assert_wait thread_block    clear_wait 		swapout	swapin
 *
 * R	RW, RWN	    R;   setrun	    -	       		-
 * RN	RWN	    RN;  setrun	    -	       		-
 *
 * RW		    W		    R	       		-
 * RWN		    WN		    RN	       		-
 *
 * W				    R;   setrun		WO
 * WN				    RN;  setrun		-
 *
 * RO				    -			-	R
 *
 */

/*
 *	Waiting protocols and implementation:
 *
 *	Each thread may be waiting for exactly one event; this event
 *	is set using assert_wait().  That thread may be awakened either
 *	by performing a thread_wakeup_prim() on its event,
 *	or by directly waking that thread up with clear_wait().
 *
 *	The implementation of wait events uses a hash table.  Each
 *	bucket is queue of threads having the same hash function
 *	value; the chain for the queue (linked list) is the run queue
 *	field.  [It is not possible to be waiting and runnable at the
 *	same time.]
 *
 *	Locks on both the thread and on the hash buckets govern the
 *	wait event field and the queue chain field.  Because wakeup
 *	operations only have the event as an argument, the event hash
 *	bucket must be locked before any thread.
 *
 *	Scheduling operations may also occur at interrupt level; therefore,
 *	interrupts below splsched() must be prevented when holding
 *	thread or hash bucket locks.
 *
 *	The wait event hash table declarations are as follows:
 */

#define NUMQUEUES	59

queue_head_t		wait_queue[NUMQUEUES];
decl_simple_lock_data(,wait_lock[NUMQUEUES])

/*
 * Which bucket an event waits in.
 *
 * The event is a pointer used as a token, so the bits that distinguish two
 * events are the low ones -- the allocator's granularity and above.  It is
 * hashed at pointer width, which on a 64-bit machine is the whole of it: the
 * old form cast to int, discarding the upper half and taking two events that
 * differ only above bit 31 to the same bucket.
 *
 * The `< 0 ? ~x : x' dance went with that cast.  It existed because a
 * pointer cast to a SIGNED int is negative whenever the top bit is set, and
 * % of a negative value in C truncates toward zero -- so it would have
 * indexed the array from below.  Hashing unsigned removes the question
 * rather than answering it.
 *
 * ⚠️ NUMQUEUES is 59, a prime, and the modulo is what mixes: with a power of
 * two it would keep only the low bits and every event in one allocation slab
 * would land in the same bucket.  The prime is load-bearing, not a taste.
 */
#define wait_hash(event) \
	(((vm_offset_t)(event)) % NUMQUEUES)

void
sched_init(void)
{
	callout_init(&recompute_priorities_callout);	/* #1025 */

	wait_queue_init();
	pset_sys_bootstrap();		/* initialize processer mgmt. */
	queue_init(&action_queue);
	simple_lock_init(&action_lock, ETAP_THREAD_ACTION);
	sched_tick = 0;
#if	SIMPLE_CLOCK
	sched_usec = 0;
#endif	/* SIMPLE_CLOCK */
	ast_init();
}

void
wait_queue_init(void)
{
	register int	i;

	for (i = 0; i < NUMQUEUES; i++) {
		queue_init(&wait_queue[i]);
		simple_lock_init(&wait_lock[i], ETAP_THREAD_WAIT);
	}
}

/*
 *	Thread timeout routine, called when its wait's deadline comes (#1025).
 *
 *	In the clock's interrupt, on the processor whose callout queue holds the
 *	timer: it only makes the thread runnable, so it runs there and not in a
 *	thread, as FreeBSD's C_DIRECT_EXEC callouts and Linux's hrtimers do.
 *	FreeBSD's idiom for a callout without a lock of its own, under the
 *	thread's: set again since it fired (pending) is a later wait's timer,
 *	and stopped (not active) is a wait a wakeup ended -- only with neither
 *	is the wait ended here.  Every set is made under the thread's lock, so
 *	one made meanwhile shows; a cancel comes from a waker holding the lock,
 *	or from the thread itself once woken, before any later wait of its own.
 *
 *	No reference is given back: the timer holds none.  #787 gave it one,
 *	carried by a fired timer to softclock; in an interrupt the last one
 *	could not be given back, thread_deallocate() taking the processor set's
 *	lock, which blocks.  thread_deallocate() drains the timer instead, so a
 *	run of this in progress ends before the thread is freed.
 */
/*
 * #1025: thread_timeout()'s runs, in the clock's interrupt and in a thread:
 * a wakeup should never be handed to a softclock thread (callout_test).
 */
unsigned long	thread_timeouts_direct;
unsigned long	thread_timeouts_threaded;

void
thread_timeout(
	thread_t thread)
{
	spl_t		s;

	if (callout_running_direct(&thread->timer))
		thread_timeouts_direct++;
	else
		thread_timeouts_threaded++;

	s = splsched();
	thread_lock(thread);
	if (!callout_pending(&thread->timer) &&
	    callout_active(&thread->timer)) {
		callout_deactivate(&thread->timer);
		clear_wait_locked(thread, THREAD_TIMED_OUT, FALSE);
	}
	thread_unlock(thread);
	splx(s);
}

/*
 * #1025: the wait timer on this processor's callout queue, run in its clock's
 * interrupt.  Set again before it ran, it is moved; the callout's own answer
 * is not needed, since the timer holds no reference.
 */
void
thread_timer_set(
	thread_t	thread,
	uint64_t	when,
	uint64_t	precision,
	int		flags)
{
	(void) callout_reset_on(&thread->timer, when, precision,
				(callout_func_t *) thread_timeout, thread,
				cpu_number(), flags | C_DIRECT_EXEC);
}

/*
 * Nothing to stop unless a timer was set since the last stop or run:
 * CALLOUT_ACTIVE, the caller's state, which thread_timer_set() sets and a
 * stop or thread_timeout() clears, each under the thread's lock -- the look at
 * the timer's `set' that reset_timeout_check() made before #1025.  Without
 * it every wakeup, clear_wait() and thread_wakeup() and the receive's own,
 * took the lock of the queue the timer was last on, and an RPC between two
 * threads or two tasks cost 3.4 to 4.9% more on omen's metal, in every round
 * of an alternated A/B against the epic (#1025).
 */
void
thread_timer_cancel(
	thread_t	thread)
{
	if (!callout_active(&thread->timer))
		return;
	(void) callout_stop(&thread->timer);
}

/*
 *	thread_set_timeout:
 *
 *	Set a timer for the current thread, if the thread
 *	is ready to wait.  Must be called between assert_wait()
 *	and thread_block().
 */
 
void
thread_set_timeout(
	int	t)	/* timeout interval in ticks */
{
	thread_set_timeout_ns((uint64_t) t * (uint64_t) (1000000000 / hz));
}

/*
 * #1025: the same in nanoseconds, a wait that says no precision: a sixteenth
 * of it, callout_when()'s, and one count of the clock's source more.
 */
void
thread_set_timeout_ns(
	uint64_t	ns)
{
	register thread_t	thread = current_thread();
	spl_t	s;

	s = splsched();
	thread_lock(thread);
	if ((thread->state & TH_WAIT) != 0)
		thread_timer_set(thread, ns, 0, 0);
	thread_unlock(thread);
	splx(s);
}

/*
 *	Routine:	urmach_wait_until	(trap, #1025)
 *	Purpose:
 *		Block the calling thread until `when' on URMACH_MONOTONIC_CLOCK
 *		(TIME_ABSOLUTE), or `when' nanoseconds from now (TIME_RELATIVE),
 *		and at most `precision' past it -- on the thread's own timer, a
 *		callout run in the clock's interrupt, with no alarm list and no
 *		lock shared with other sleepers, which clock_sleep() goes
 *		through.  A wait from now gets the count of the clock's source
 *		that callout_when() adds, and is made a deadline here so that
 *		its precision is the one asked: callout_when() would give a wait
 *		from now a sixteenth of it.
 *
 *		The event is the thread's own, which nothing wakes: the timer or
 *		an abort ends the wait, and sleepers do not crowd one bucket of
 *		the wait hash.
 *	Returns:
 *		KERN_SUCCESS		the time came, or had come
 *		KERN_ABORTED		the wait was aborted before it came
 *		KERN_INVALID_VALUE	flags neither of the two
 */
kern_return_t
urmach_wait_until(
	unsigned long long	when,
	unsigned long long	precision,
	int			flags)
{
	thread_t	self = current_thread();
	uint64_t	deadline, now;
	spl_t		s;

	if (flags != TIME_ABSOLUTE && flags != TIME_RELATIVE)
		return (KERN_INVALID_VALUE);
	now = machine_callout_now();
	if (flags == TIME_RELATIVE) {
		if (when == 0)
			return (KERN_SUCCESS);
		deadline = now + machine_callout_resolution();
		deadline = UINT64_MAX - deadline < when ? UINT64_MAX
							: deadline + when;
	} else {
		if (when <= now)
			return (KERN_SUCCESS);
		deadline = when;
	}

	assert_wait((event_t) &self->timer, TRUE);
	s = splsched();
	thread_lock(self);
	thread_timer_set(self, deadline, precision, C_ABSOLUTE);
	thread_unlock(self);
	splx(s);
	thread_block();
	thread_timer_cancel(self);
	return (self->wait_result == THREAD_TIMED_OUT ? KERN_SUCCESS
						     : KERN_ABORTED);
}

/*
 * Set up thread timeout element when thread is created.
 */
void
thread_timeout_setup(
	register thread_t	thread)
{
	callout_init(&thread->timer);		/* #1025 */
	callout_init(&thread->depress_timer);
}

static __inline__ boolean_t	wake_dequeued(
					thread_t	thread,
					int		result);

/*
 *	Routine:	thread_go
 *	Purpose:
 *		Start a thread running.
 *	Conditions:
 *		The caller knows the thread is still in the wait it means to
 *		end, because it holds the lock of the queue it has just taken
 *		the thread off: the lock the thread must take to leave that
 *		wait.  Once the lock is dropped the thread may already be in a
 *		later wait, which looks the same here, and this would end that
 *		one instead (#700).
 */

void
thread_go(thread_t thread)
{
	int	s, state;

	s = splsched();
	thread_lock(thread);

	thread_timer_cancel(thread);	/* #1025 */

	/*
	 * #299 (SMP): thread_go() wakes a thread parked via thread_will_wait()
	 * (an IPC receiver on imq_threads), which never sets wait_event.  A
	 * thread instead queued on the event/mutex wait-hash has wait_event !=
	 * NO_EVENT; we must NOT clear its TH_WAIT, or we wake it out of a lock
	 * it has not acquired and leave a stale entry on the hash (which then
	 * makes thread_wakeup_prim panic finding it without TH_WAIT).  This
	 * happens when an IPC receiver is aborted (act_abort) but, before it
	 * removes itself from imq_threads, re-blocks on imq_lock; a concurrent
	 * ipc_mqueue_changed() then dequeues it from imq_threads and thread_go's
	 * it.  Skipping it here is safe: it is still TH_WAIT on the mutex hash
	 * and will be woken normally by the lock release, then sees ith_state
	 * and handles the change on its own re-run.  assert_wait sets wait_event
	 * under thread_lock too, so the check is race-free.
	 */
	if ((thread->state & TH_WAIT) && thread->wait_event == NO_EVENT) {
#if	WAKER_TRACK
		/*
		 * #687: and still the wait the caller took it off.  A thread
		 * put on an IPC queue again since is in a later wait, which
		 * this would end with nothing delivered: the late wakeup that
		 * #700 closed in ipc_mqueue_deliver(), stopped here where it
		 * is made, with the waker's stack on the screen.
		 */
		if (thread->ith_dq_seq != thread->ith_park_seq) {
			waker_say(thread);
			panic("thread_go: thread %p was taken off an IPC queue "
			      "at its park %u and is in park %u, which this "
			      "would end (#687, #700)", thread,
			      thread->ith_dq_seq, thread->ith_park_seq);
		}
#endif	/* WAKER_TRACK */
		/*
		 * #709: what every wakeup does to a thread off its wait queue,
		 * from the one copy (#607) -- and with it TH_SUSP.  A thread
		 * that thread_stop() stopped stays off the run queues, and
		 * thread_unstop() restarts it.  The copy that was here left
		 * TH_SUSP out, so a message restarted a receiver while
		 * thread_get_state() or thread_set_state() worked on it.
		 */
		(void) wake_dequeued(thread, THREAD_AWAKENED);
		WAKER_NOTE(thread, THREAD_AWAKENED, NO_EVENT,
			   __builtin_return_address(0));
	}

	thread_unlock(thread);
	splx(s);
}

#if	WAKER_TRACK
#include <ddb/ksym.h>		/* x86-64's: the kernel's own symbols */

/* A waker's caller by name, or "?" with the address printed beside it. */
static const char *
waker_sym(void *from, uint64_t *off)
{
	const char	*nm;

	*off = 0;
	if (from == WAKER_FROM_HOTPATH)
		return "mach_msg_overwrite_trap's claim";
	if (from == WAKER_FROM_DTS)
		return "ipc_mqueue_deliver's direct switch";
	if (from == 0)
		return "nobody";
	nm = ksym_lookup_call((uint64_t) from, off);
	return nm != 0 ? nm : "?";
}

/*
 * #687: what a thread says about its last wait, one line, one printf (#578):
 * who ended it, on which processor, with what result and on which event, its
 * IPC park count and the count it was last taken off at, and the caller of its
 * last assert_wait().  For the panics that find a thread woken with nothing
 * delivered, and for thread_go()'s, which finds the wakeup that is late.
 */
void
waker_say(thread_t thread)
{
	uint64_t	woff, aoff;
	const char	*woke = waker_sym(thread->woke_from, &woff);
	const char	*asked = waker_sym(thread->wait_from, &aoff);

	printf("waker: thread %p, state 0x%x, wait_event %p, wait_result %d; "
	       "last woken by %s+0x%lx (%p) on cpu %d with result %d, ending "
	       "a wait on %p (0: an IPC queue, or another wait on no event); "
	       "IPC park %u, taken off one at %u; last assert_wait from "
	       "%s+0x%lx (#687)\n", thread,
	       thread->state, thread->wait_event, thread->wait_result, woke,
	       (unsigned long) woff, thread->woke_from, thread->woke_cpu,
	       thread->woke_result, thread->woke_event, thread->ith_park_seq,
	       thread->ith_dq_seq, asked, (unsigned long) aoff);
}
#endif	/* WAKER_TRACK */

/*
 *	Routine:	thread_will_wait
 *	Purpose:
 *		Assert that the thread intends to block.
 */

#if	MACHINE_PREEMPTION_LEVEL
/*
 * #599: assert_wait()'s rule (#490, #558), kept by its two siblings too: no
 * instant at which this thread is TH_WAIT, the preemption level is zero AND
 * the interrupt level is spllo -- the conditions under which a kernel-mode
 * return takes an AST (trap_take_ast).
 *
 * The IPC paths declare their wait with thread_will_wait*() under the port's
 * or the mqueue's lock -- a mutex -- and unlock after it.  A preemption between
 * the TH_WAIT store and the unlock puts the thread to sleep holding that lock,
 * and the thread that would have woken it waits on the lock for ever.  Caught
 * live on an entry-16 boot at -smp 1 (599-caccia2-2-gdb.txt): bootstrap in
 * ipc_mqueue_deliver -> _mutex_lock, asleep on the mqueue's mutex; the
 * receiver asleep in ipc_mqueue_receive -> thread_will_wait -> splx ->
 * ast_taken -> thread_block, holding it.  The IOMMU fault reporter's timed
 * wakeups made the window easier to land in; they did not open it.
 *
 * Given back where the window ends: assert_wait_preempt_release() in
 * thread_block_reason(), and in thread_run() for thread_switch's hand-off.
 */
static void
will_wait_preempt_raise(thread_t thread)
{
	assert(thread == current_thread());
	/* A wait inside a wait: see __assert_wait(), once per window. */
	if (thread->wait_preempt)
		return;
	disable_preemption();
	thread->wait_preempt = TRUE;
}
#endif	/* MACHINE_PREEMPTION_LEVEL */

void
thread_will_wait(thread_t thread)
{
	int	s;

#if	MACHINE_PREEMPTION_LEVEL
	will_wait_preempt_raise(thread);	/* #599: before TH_WAIT */
#endif
	s = splsched();
	thread_lock(thread);

	thread->wait_result = -1;	/* none yet: a waker writes it (#787) */
	thread->state |= TH_WAIT;

	thread_unlock(thread);
	splx(s);
}

/*
 *	Routine:	thread_will_wait_with_timeout
 *	Purpose:
 *		Assert that the thread intends to block,
 *		with a timeout.
 */

void
thread_will_wait_with_timeout(thread_t thread, mach_msg_timeout_t msecs)
{
	int s;

#if	MACHINE_PREEMPTION_LEVEL
	will_wait_preempt_raise(thread);	/* #599: before TH_WAIT */
#endif
	s = splsched();
	thread_lock(thread);

	thread->wait_result = -1;	/* none yet: a waker writes it (#787) */
	thread->state |= TH_WAIT;

	/*
	 * #1025: the milliseconds asked, from now, and a sixteenth of them
	 * past: no tick added, where convert_ipc_timeout_to_ticks() added one
	 * so that a wait counted in ticks would never end early (#923).
	 */
	thread_timer_set(thread, (uint64_t) msecs * 1000000, 0, 0);

	thread_unlock(thread);
	splx(s);
}

void __assert_wait(event_t event, boolean_t interruptible, boolean_t first);
void assert_wait_first(event_t event, boolean_t interruptible);
/*
 *	assert_wait:
 *
 *	Assert that the current thread is about to go to
 *	sleep until the specified event occurs.
 */
__inline__ void
__assert_wait(
	event_t		event,
	boolean_t	interruptible,
	boolean_t	first)
{
	register queue_t	q;
	register int		index;
	register thread_t	thread;
	register simple_lock_t	lock;
	spl_t			s;

	thread = current_thread();
	if (!thread) {
		/*
		 * Issue #190: assert_wait was being reached during early
		 * machine_init (before thread_init / scheduler) when the
		 * vm_map_entry zone needed to grow recursively.  Bare
		 * assert(thread) made this almost untriagable; surface the
		 * event and the caller so future occurrences land closer to
		 * their root cause.
		 */
		/*
		 * #445: one return address, not three.
		 *
		 * __builtin_return_address(1) and (2) ask for the caller's
		 * caller, which the C standard does not define and GCC warns
		 * about: with a tail call, with inlining, or with the frame
		 * pointer omitted, that walk has nothing to walk and may
		 * return garbage or fault.  It worked here only because this
		 * kernel is built -fno-omit-frame-pointer -- an unrelated flag
		 * chosen for the backtracer, which anyone could reasonably
		 * change.  A diagnostic that lies when a build flag moves is
		 * worse than one that says less.
		 *
		 * Argument 0 is well-defined and stays.  The rest of the chain
		 * is not lost: panic() enters the debugger, and `trace` at that
		 * prompt walks the stack properly instead of guessing at it.
		 */
		panic("assert_wait: no current_thread "
		      "(event=%p ra=%p) — caller invoked sleep before "
		      "scheduler is up; use `trace` at the ddb prompt for the "
		      "rest of the chain",
		      event, __builtin_return_address(0));
	}
	/*
	 * #1114: an idle thread never waits.  It has no thread to give its
	 * processor to: thread_block() comes back to it with the wait still
	 * declared, and the next assert_wait() finds that wait.  That was how
	 * the boot of 938-dma-owner-wants-the-task-port ended in the sweep of
	 * 06/12, "already asserted event": an RCU callback the idle loop ran,
	 * dma_slot_retired(), had asked for a mutex another processor held.
	 * Said here, at the first wait, where the backtrace still shows what
	 * asked for it.
	 */
	if (thread->state & TH_IDLE)
		panic("assert_wait: processor %d's idle thread declares a wait on "
		      "%p, and an idle thread must never wait (#1114)",
		      cpu_number(), event);
	if (thread->wait_event != NO_EVENT) {
		panic("assert_wait: already asserted event %p\n",
			thread->wait_event);
	}

#if	MACHINE_PREEMPTION_LEVEL
	/*
	 * 🔴 THE WAIT IS DECLARED, AND THE CALLER STILL HOLDS ITS LOCK (#490).
	 *
	 * What follows this function, at every one of its callers, is
	 * `unlock(l); thread_block()' -- Mach's own idiom, and the macro
	 * thread_sleep_mutex() in <kern/sched_prim.h> spells it out.  Between
	 * TH_WAIT and that block the thread owns the lock, so on a machine that
	 * preempts in kernel mode an AST there finds a thread that has already
	 * declared a wait: thread_block_reason() puts it to sleep holding the
	 * lock, and every later taker waits for ever.  Caught twice in the
	 * debugger, both times two threads over the mutex of one of them -- one
	 * asleep on it, its owner suspended inside special_handler().
	 *
	 * 🔑 Raised HERE and not at the 67 callers.  Every existing
	 * assert_wait/unlock/block sequence becomes safe without being touched,
	 * and one written tomorrow in the old style is safe when it is written.
	 * Auditing the callers is the weaker fix for the reason it always is:
	 * it works until the sixty-eighth.
	 *
	 * 🔥 BEFORE THE STATE IS WRITTEN, NOT AFTER THE LOCKS ARE DROPPED
	 * (#558).  This was raised at the end, after the TH_WAIT store below
	 * and after the two usimple_unlock()s -- with the note "before splx(),
	 * not after", because splx() replays deferred interrupts.  splx() was
	 * not the only way in.  The last usimple_unlock() is `sti' followed by
	 * the decrement of this same level, and sti's one-instruction shadow
	 * delivers an interrupt that arrived while the wait queue was locked
	 * exactly after that decrement: TH_WAIT set, level zero, two
	 * instructions before the raise.  The idle census caught it with the
	 * stack in hand -- ast_taken() under trap_common, and above it the
	 * frame of assert_wait returning to vm_fault_page, whose object lock
	 * the sleeper still held and its own waker was queued on.
	 *
	 * ⚠️ So the rule is about the STATE, not about any one way an interrupt
	 * can arrive: no instant may exist at which this thread is TH_WAIT, the
	 * level is zero and the spl is spllo.  Raising before the store makes
	 * that true however the spin locks and splx() below behave.  (The level
	 * is given back at splsched in thread_block_reason() and thread_run(),
	 * and reaches zero before thread_invoke() raises it again: there the
	 * spl half of the rule is what holds -- #599.)
	 *
	 * #599: once per window.  A thread that has declared a wait and then
	 * sleeps on a lock declares a second one inside it, and a second raise
	 * would be given back once -- the block that ends both windows releases
	 * one -- leaving this processor a level for good.  The one raise
	 * already taken covers the inner window too.
	 */
	if (!thread->wait_preempt) {
		disable_preemption();
		thread->wait_preempt = TRUE;
	}
#endif	/* MACHINE_PREEMPTION_LEVEL */

	s = splsched();
	if (event != NO_EVENT) {
		index = wait_hash(event);
		q = &wait_queue[index];
		lock = simple_lock_addr(wait_lock[index]);

		simple_lock(lock);
		thread_lock(thread);
		if (first) {
			enqueue_head(q, (queue_entry_t) thread);
		} else {
			enqueue_tail(q, (queue_entry_t) thread);
		}
		thread->wait_event = event;
		if (interruptible)
			thread->state |= TH_WAIT;
		else
			thread->state |= TH_WAIT | TH_UNINT;
		thread->sleep_stamp = sched_tick;
		thread_unlock(thread);
		simple_unlock(lock);
	} else {
		thread_lock(thread);
		if (interruptible)
			thread->state |= TH_WAIT;
		else
			thread->state |= TH_WAIT | TH_UNINT;
		thread->sleep_stamp = sched_tick;
		thread_unlock(thread);
	}

	splx(s);
}

#if	MACHINE_PREEMPTION_LEVEL
/*
 * Give back what the assert above took.  See <kern/sched_prim.h> for why this
 * is one function called from every way out of the window rather than a rule.
 */
void
assert_wait_preempt_release(thread_t thread)
{
	/*
	 * ⚠️ Only for the thread that owes it, and only on its own processor.
	 * clear_wait() is mostly called on somebody ELSE -- a waker reaching
	 * into a sleeper -- and lowering this processor's level for a raise
	 * another processor took would be a level released twice.
	 */
	if (thread != current_thread())
		return;
	if (!thread->wait_preempt)
		return;

	thread->wait_preempt = FALSE;

	/*
	 * ⚠️ _no_check, deliberately.  thread_block_reason(), thread_run() and
	 * the futex hand-off are on their way into the scheduler, and a thread
	 * that clears its own wait usually returns through a trap soon after,
	 * so taking one here would be taking it in the middle of somebody's
	 * critical section for no gain.  A kernel thread that clears its own
	 * wait and goes on (irq_forward_thread) leaves a pending AST for the
	 * next return at spllo -- a delay, not a loss.  Whether the checking form should act
	 * on an urgent AST at all is #462, and it is not this window.
	 */
	enable_preemption_no_check();
}
#endif	/* MACHINE_PREEMPTION_LEVEL */

void
assert_wait(
	event_t		event,
	boolean_t	interruptible)
{
	/*
	 * #558: the caller, recorded here rather than one frame deeper,
	 * because __assert_wait() would only ever see this wrapper.
	 */
	current_thread()->wait_from = __builtin_return_address(0);
	__assert_wait(event, interruptible, FALSE);
}

void
assert_wait_first(
	event_t		event,
	boolean_t	interruptible)
{
	current_thread()->wait_from = __builtin_return_address(0);
	__assert_wait(event, interruptible, TRUE);
}

/*
 * The wake locks of two threads, the one at the lower address first.
 */
static void
wake_lock_two(
	thread_t	a,
	thread_t	b)
{
	assert(a != b);
	wake_lock(a < b ? a : b);
	wake_lock(a < b ? b : a);
}

static void
wake_unlock_two(
	thread_t	a,
	thread_t	b)
{
	wake_unlock(a);
	wake_unlock(b);
}

/*
 * thread_[un]stop(thread)
 *	Once a thread has blocked interruptibly (via assert_wait) prevent 
 *	it from running until thread_unstop.
 *
 * 	If someone else has already stopped the thread, wait for the
 * 	stop to be cleared, and then stop it again.
 *
 * 	Return FALSE if interrupted.
 *
 * NOTE: thread_hold/thread_suspend should be called on the thread
 *	before calling thread_stop.  TH_SUSP is only recognized when
 *	a thread blocks and only prevents clear_wait/thread_wakeup
 *	from restarting an interruptible wait.  The wake_active flag is
 *	used to indicate that someone is waiting on the thread.
 *
 * 🔴 WHO HAS BEEN ASKED TO STOP STOPS NOBODY (#1192).
 *
 * A stopped thread woken from an interruptible wait stays off the run queues
 * until whoever stopped it lets it go.  Two threads that had each marked the
 * other, and then waited for it, stayed there for good, and so did three in a
 * ring.  So a thread marks another only while it is not marked itself, and
 * looks and marks under the wake locks of both: of two, one comes second,
 * finds the mark on itself and sleeps here, where the other finds it off its
 * processor, does what it came for and lets it go.  In a chain of stops each
 * thread was marked after it had marked the next one, and a ring would need
 * that of all of its threads.
 *
 * It waits for its own mark to go on an event of its own, since
 * thread_dispatch() wakes wake_active's as it leaves its processor, and
 * uninterruptibly.  An abort would gain it nothing: marked, it does not run
 * before it is let go, whatever ends its wait.  And one that was aborted
 * before it came here, whose interruptible waits all end at once, would come
 * back for ever from the callers that try again (task_terminate(),
 * processor_set_destroy()) and never leave the processor that its stopper
 * waits for it to leave.
 */
boolean_t
thread_stop( thread_t thread )
{
	thread_t	self = current_thread();
	spl_t		s = splsched();

	wake_lock_two(self, thread);

	while ((self->state | thread->state) & TH_SUSP) {
		if (self->state & TH_SUSP)
			assert_wait((event_t)&self->state, FALSE);
		else {
			thread->wake_active = TRUE;
			assert_wait((event_t)&thread->wake_active, TRUE);
		}
		wake_unlock_two(self, thread);
		splx(s);
		thread_block();
		if( self->wait_result != THREAD_AWAKENED )
			return FALSE;
		s = splsched();
		wake_lock_two(self, thread);
	}
	thread_lock(thread);
	thread->state |= TH_SUSP;
	thread_unlock(thread);

	wake_unlock_two(self, thread);
	splx(s);
	return TRUE;
}

/*
 *	Clear TH_SUSP and if the thread has been stopped and is now runnable,
 *	put it back on the run queue.
 */
void
thread_unstop( thread_t thread )
{
	boolean_t	stopped, waited_for = FALSE;
	spl_t		s = splsched();

	wake_lock(thread);
	thread_lock(thread);

	stopped = (thread->state & TH_SUSP) != 0;
	if (stopped) {
		thread->state &= ~TH_SUSP;
		if ((thread->state & (TH_RUN|TH_WAIT)) == 0) {
			thread->state |= TH_RUN;
#if	THREAD_SWAPPER
			if (thread->state & TH_SWAPPED_OUT)
				thread_swapin(thread, FALSE);
			else
#endif	/* THREAD_SWAPPER */
				thread_setrun(thread, TRUE, TAIL_Q);
		}
		waited_for = thread->wake_active;
		thread->wake_active = FALSE;
	}
	thread_unlock(thread);
	wake_unlock(thread);
	splx(s);

	/*
	 * Itself, if it is in thread_stop() and waits for its mark to go; and
	 * whoever waits there to mark it in turn, who was told only when it
	 * next left its processor if its own wait had ended by now (#1192).
	 */
	if (stopped)
		thread_wakeup((event_t)&thread->state);
	if (waited_for)
		thread_wakeup((event_t)&thread->wake_active);
}

/*
 * Wait for the thread's RUN bit to clear
 */
boolean_t
thread_wait( thread_t thread )
{
    	spl_t s;

    	s = splsched();
    	wake_lock(thread);
	while( thread->state & (TH_RUN/*|TH_UNINT*/) ) {
#if	NCPUS > 1
		if (thread->last_processor != PROCESSOR_NULL) {
			cause_ast_check(thread->last_processor);
		}
#endif	/* NCPUS > 1 */
		thread->wake_active = TRUE;
		assert_wait((event_t)&thread->wake_active, TRUE);
		wake_unlock(thread);
		splx(s);
		thread_block();
		if( current_thread()->wait_result != THREAD_AWAKENED )
			return FALSE;
		s = splsched();
		wake_lock(thread);
	}
	wake_unlock(thread);
	splx(s);
	return TRUE;
}


/*
 * thread_stop_wait(thread)
 *	Stop the thread then wait for it to block interruptibly
 */
boolean_t
thread_stop_wait( thread_t thread )
{
	if (thread_stop(thread)) {
		if (thread_wait(thread)) {
			return (TRUE);
		}
		thread_unstop(thread);
	}
	return (FALSE);
}

/*
 *	wake_dequeued:
 *
 *	What every wakeup does to a thread once it is off its wait queue: the
 *	state change, and then the run queue -- or the swapin thread, for a
 *	thread whose kernel stack the thread swapper has unwired.  Called at
 *	splsched with the thread locked.  Answers FALSE when the thread was not
 *	waiting at all, which its two callers judge differently: a wakeup that
 *	dequeued it calls that impossible, an abort calls it nothing to do.
 *
 *	🔑 ONE COPY (#607).  thread_wakeup_prim() and clear_wait_locked() each
 *	carried this switch, case for case, and the futex hand-off carried a third
 *	that had drifted from both -- see thread_handoff_to_parked_waiter().
 */
static __inline__ boolean_t
wake_dequeued(
	register thread_t	thread,
	int			result)
{
	register int	state = thread->state;

	switch (state & TH_SCHED_STATE) {
	    case	  TH_WAIT | TH_SUSP | TH_UNINT:
	    case	  TH_WAIT           | TH_UNINT:
	    case	  TH_WAIT:
		/*
		 *	Sleeping and not suspendable - put
		 *	on run queue.
		 */
		thread->state = (state &~ TH_WAIT) | TH_RUN;
		thread->wait_result = result;
		/***** this test should not BE HERE
		if (result != THREAD_INTERRUPTED)
		 *****/
			thread->at_safe_point = NOT_AT_SAFE_POINT;
#if	THREAD_SWAPPER
		if (thread->state & TH_SWAPPED_OUT)
			thread_swapin(thread, FALSE);
		else
#endif	/* THREAD_SWAPPER */
			thread_setrun(thread, TRUE, TAIL_Q);
		return TRUE;

	    case	  TH_WAIT | TH_SUSP :
	    case TH_RUN | TH_WAIT | TH_SUSP | TH_UNINT:
	    case TH_RUN | TH_WAIT	    | TH_UNINT:
	    case TH_RUN | TH_WAIT | TH_SUSP:
	    case TH_RUN | TH_WAIT:
		/*
		 *	Either already running, or suspended.
		 */
		thread->state = state &~ TH_WAIT;
		thread->wait_result = result;
		/***** this test should not BE HERE
		if (result != THREAD_INTERRUPTED)
		 *****/
			thread->at_safe_point = NOT_AT_SAFE_POINT;
		return TRUE;

	    default:
		/*
		 *	Not waiting.
		 */
		return FALSE;
	}
}

/*
 * Rounds in which clear_wait_locked()'s second read found a waker in flight on
 * the clearing thread's own wait, and waited for it (#599).  Counted under the
 * thread's lock but not atomically, so a figure, not a census; -V prints it,
 * the evidence that its rounds met the window.
 */
unsigned int	clear_wait_relock_waits;

/*
 * 🔴 A THREAD CLEARING ITS OWN WAIT LETS A WAKER IN FLIGHT FINISH (#599).
 *
 * WAKING_EVENT is a waker on another processor between its two halves: it has
 * taken the thread off the hash, under the bucket's lock, and has not yet
 * woken it, under the thread's.  A thread that clears its OWN wait and
 * returns in that state hands its caller a wait still declared -- TH_WAIT set,
 * wait_event WAKING_EVENT -- until the waker gets this lock:
 * irq_forward_thread took a mutex that way and mutex_lock_assert_safe()
 * stopped a four-processor boot (599-g2-x64char-smp4), and the RCU drain
 * thread asserted its next wait that way and assert_wait() panicked, twice in
 * entry 22 under TCG.  So the waker is let finish -- it needs only this
 * thread's lock -- and the caller carries on from the clear the waker made.
 * Another thread's wait is left to its waker.  Not seen on one processor: the
 * waker there runs both halves at splsched.  Called with the thread locked;
 * answers whether it waited.
 */
static boolean_t
clear_wait_after_waker(
	thread_t	thread)
{
	boolean_t	waited = FALSE;

	while (thread->wait_event == (event_t)WAKING_EVENT &&
	       thread == current_thread()) {
		thread_unlock(thread);
		__asm__ __volatile__("pause" : : : "memory");
		thread_lock(thread);
		waited = TRUE;
	}
	return waited;
}

/*
 *	clear_wait_locked:
 *
 *	Clear the wait condition for the specified thread.  Start the thread
 *	executing if that is appropriate.  Called with raised splsched
 *	and with the thread locked.
 *
 *	parameters:
 *	  thread		thread to awaken
 *	  result		Wakeup result the thread should see
 *	  interrupt_only	Don't wake up the thread if it isn't
 *				interruptible.
 */
void
clear_wait_locked(
	register thread_t	thread,
	int			result,
	boolean_t		interrupt_only)
{
	register int		index;
	register queue_t	q;
	register event_t	event;
	register simple_lock_t	lock;
#if	WAKER_TRACK
	event_t			ended;
#endif

	if (interrupt_only && (thread->state & TH_UNINT)) {
		/*
		 *	can`t interrupt thread
		 */
		return;
	}

	/*
	 * If the wait_event field is in the transitional state, we're racing
	 * with someone in thread_wakeup_prim(), who has unlocked the hash
	 * bucket lock but hasn't yet woken the thread.  Another thread's wait
	 * is theirs to finish, and we return; our own is waited for (#599).
	 */
	(void) clear_wait_after_waker(thread);
	event = thread->wait_event;
	if (event == (event_t)WAKING_EVENT) {
		return;
	}
#if	WAKER_TRACK
	ended = event;		/* #687: event is NO_EVENT below once removed */
#endif

	if (event != NO_EVENT) {
		thread_unlock(thread);
		index = wait_hash(event);
		q = &wait_queue[index];
		lock = simple_lock_addr(wait_lock[index]);
		simple_lock(lock);
		/*
		 *	If the thread is still waiting on that event,
		 *	then remove it from the list.  If it is waiting
		 *	on a different event, or no event at all, then
		 *	someone else did our job for us.
		 */
		thread_lock(thread);
		if (thread->wait_event == event) {
			remqueue(q, (queue_entry_t)thread);
			thread->wait_event = NO_EVENT;
			event = NO_EVENT;		/* cause to run below */
		}
		simple_unlock(lock);
		/*
		 * #599, the second read: the thread's lock was let go for the
		 * bucket's, and a waker can take the thread off the hash in
		 * that gap.  Its own wait then waits for the waker, as at the
		 * first read; the bucket's lock is given back first, since the
		 * waker's second half does not need it.
		 */
		if (clear_wait_after_waker(thread))
			clear_wait_relock_waits++;
	}
	if (event == NO_EVENT) {
		thread_timer_cancel(thread);	/* #1025 */
#if	WAKER_TRACK
		if (wake_dequeued(thread, result))
			WAKER_NOTE(thread, result, ended,
				   __builtin_return_address(0));
#else
		(void) wake_dequeued(thread, result);
#endif
	}

	/*
	 * #753: a thread that took back its own wait runs on past it, so the
	 * TH_UNINT that wait set is over too.  thread_invoke() clears the bit
	 * on a thread it switches to, and thread_block() on one whose wait
	 * ended before it blocked; a thread that clears its own wait and
	 * carries on reached neither, and kept the bit into whatever came
	 * next -- an interruptible wait that thread_abort() could then not
	 * interrupt, or the assertion in thread_terminate_self() that a dying
	 * thread has none.  The x86-64 mutex clears its own wait whenever its
	 * second announce finds the word free.
	 */
	if (thread == current_thread() && (thread->state & TH_WAIT) == 0)
		thread->state &= ~TH_UNINT;
}

#if	MACH_LDEBUG || MACH_KDB || DEBUG
void		log_thread_action (char *, long, long, long);
#endif

/*
 *	thread_wakeup_prim:
 *
 *	Common routine for thread_wakeup, thread_wakeup_with_result,
 *	and thread_wakeup_one.
 *
 */
void
thread_wakeup_prim(
	event_t		event,
	boolean_t	one_thread,
#if	MACH_LDEBUG
	int		result,
	boolean_t	debug)
#else
	int		result)
#endif /* MACH_LDEBUG */
{
	register queue_t	q;
	register int		index;
	register thread_t	thread, next_th;
	register simple_lock_t	lock;
	queue_head_t		wake_queue;
	spl_t			s;

	index = wait_hash(event);
	q = &wait_queue[index];
	s = splsched();
	lock = simple_lock_addr(wait_lock[index]);

	simple_lock(lock);
	thread = (thread_t) queue_first(q);
	queue_init (&wake_queue);

#if	MACH_LDEBUG
	if (debug) {
		log_thread_action ("thread_wakeup - entry", (long)event, 0, 0);
	}
#endif

	while (!queue_end(q, (queue_entry_t)thread)) {
		next_th = (thread_t) queue_next((queue_t) thread);

		if (thread->wait_event == event) {
		        remqueue(q, (queue_entry_t) thread);
			enqueue (&wake_queue, (queue_entry_t) thread);
			thread->wait_event = (event_t)WAKING_EVENT;

			if (one_thread)
				break;
		}

		thread = next_th;
	}

	simple_unlock(lock);

	while (!queue_empty (&wake_queue)) {
		thread = (thread_t) dequeue (&wake_queue);

		thread_lock(thread);

#if	MACH_LDEBUG
		if (debug) {
			log_thread_action ("thread_wakeup - thread", (long)event,
					(long)thread, (long)(thread->state));
		}
#endif

		thread_timer_cancel(thread);	/* #1025 */
		if (!wake_dequeued(thread, result))
			panic("thread_wakeup");
		WAKER_NOTE(thread, result, event, __builtin_return_address(0));
		thread->wait_event = NO_EVENT;
		thread_unlock(thread);
	}
	splx(s);
}

/*
 * Waiters the hand-off declined because they were swapped out, which -O
 * prints: the evidence that the case #607 is about happened.  Counted under
 * the victim's lock but not atomically, so a figure, not a census.
 */
unsigned int	handoff_declined_swapped;

/*
 *	thread_handoff_to_parked_waiter:
 *
 *	Futex (#324) direct hand-off.  Find one thread waiting on `event`
 *	and, if it is *fully parked* (its context is saved -- detectable
 *	because thread_dispatch() clears TH_RUN once the blocked thread has
 *	been switched away), switch directly to it via thread_invoke(),
 *	bypassing the run-queue + reschedule round-trip.  The caller must
 *	have already done assert_wait() on its own wait event, so the
 *	current thread parks here (keeping its stack) and resumes when later
 *	woken.
 *
 *	SMP-safe: a thread still in the assert_wait()->thread_block() window
 *	is TH_WAIT|TH_RUN (not yet parked); we must NOT switch to it (its
 *	saved context is stale), so we wake it the normal way instead.
 *
 *	Returns TRUE if the hand-off happened (current thread blocked and was
 *	later resumed).  Returns FALSE if no parked waiter was found (the
 *	caller should fall back to a normal block); a found-but-not-parked
 *	waiter is woken normally and FALSE is returned, and so is any waiter
 *	when the caller has an abort pending (#703).
 */
boolean_t
thread_handoff_to_parked_waiter(
	event_t		event)
{
	register queue_t	q;
	register int		index;
	register thread_t	thread, next_th;
	register thread_t	self = current_thread();
	register simple_lock_t	lock;
	thread_t		victim = THREAD_NULL;
	boolean_t		parked, aborted;
	register int		ostate;
	spl_t			s;

	index = wait_hash(event);
	q = &wait_queue[index];
	s = splsched();
	lock = simple_lock_addr(wait_lock[index]);

	simple_lock(lock);
	thread = (thread_t) queue_first(q);
	while (!queue_end(q, (queue_entry_t)thread)) {
		next_th = (thread_t) queue_next((queue_t) thread);
		/* Skip self: with a same-word wake+wait the caller has just
		 * asserted_wait on this very key, so it is in this queue too. */
		if (thread->wait_event == event && thread != self) {
			remqueue(q, (queue_entry_t) thread);
			thread->wait_event = (event_t) WAKING_EVENT;
			victim = thread;
			break;
		}
		thread = next_th;
	}
	simple_unlock(lock);

	if (victim == THREAD_NULL) {
		splx(s);
		return FALSE;
	}

	/*
	 * 🔴 AN ABORT PENDING ON THE CALLER IS ANSWERED, NOT PARKED OVER (#703).
	 * thread_abort() sets TH_ABORT and interrupts a wait only if there is
	 * one, so a caller aborted before its assert_wait() carries the bit
	 * here, and thread_block_reason() -- the one place that reads it --
	 * would end its wait at once.  thread_invoke() below does not read it:
	 * the waiter is woken the ordinary way instead, and the caller's
	 * thread_block() answers the abort.  An abort after the assert_wait()
	 * needs nothing here, since it finds the caller waiting.
	 */
	thread_lock(self);
	aborted = (self->state & TH_ABORT) != 0;
	thread_unlock(self);

	thread_lock(victim);
	thread_timer_cancel(victim);	/* #1025 */
	victim->wait_event = NO_EVENT;

	/*
	 * Parked == TH_WAIT and nothing else: not running, not stopped, not
	 * uninterruptible -- and not swapped out.
	 *
	 * 🔴 TH_SWAPPED_OUT IS NOT A SCHEDULING STATE (#607), so a mask built
	 * from those did not name it, and a waiter the thread swapper had
	 * swapped out counted as parked.  thread_invoke() then switched onto
	 * it: onto a kernel stack thread_swapout() had unwired and the pageout
	 * daemon may already have taken, with the thread still marked out.
	 * Every other wakeup swaps such a thread in first, and now so does
	 * this one, through wake_dequeued() below.
	 */
	ostate = victim->state;
	parked = ((ostate & (TH_SCHED_STATE | TH_SWAPPED_OUT)) == TH_WAIT);

	if (!parked || aborted) {
		if ((ostate & (TH_SCHED_STATE | TH_SWAPPED_OUT))
		    == (TH_WAIT | TH_SWAPPED_OUT))
			handoff_declined_swapped++;

		/*
		 * Not cleanly parked, or the caller has an abort to answer: wake
		 * it the way every other wakeup does, and let the caller block
		 * normally.
		 *
		 * 🔴 THIS WAS A COPY OF THAT, AND THE COPY HAD DRIFTED (#607).  It
		 * set TH_RUN on every victim, then put on a run queue only one
		 * that had been neither running nor stopped -- so a STOPPED
		 * waiter (thread_stop(), TH_WAIT|TH_SUSP) was left TH_RUN on no
		 * run queue.  thread_unstop(), finding TH_RUN, only cleared
		 * TH_SUSP, and the thread never ran again.  wake_dequeued() leaves
		 * a stopped waiter TH_SUSP alone, which is what thread_unstop()
		 * restarts -- the meaning TH_SUSP has above thread_stop().
		 *
		 * ⚠️ A victim still inside its own assert_wait()->thread_block()
		 * window on another processor is TH_RUN|TH_WAIT, and only loses
		 * TH_WAIT here: when it reaches thread_block() it sees itself
		 * runnable and does not block.  Never thread_setrun() a thread
		 * that is running -- #360's futex ping-pong ran one waiter on up
		 * to six processors at once.
		 */
		/* Dequeued off the wait hash, so it must have been waiting. */
		if (!wake_dequeued(victim, THREAD_AWAKENED))
			panic("thread_handoff_to_parked_waiter");
		WAKER_NOTE(victim, THREAD_AWAKENED, event,
			   __builtin_return_address(0));
		thread_unlock(victim);
		splx(s);
		return FALSE;
	}

	victim->state = (ostate &~ TH_WAIT) | TH_RUN;
	victim->wait_result = THREAD_AWAKENED;
	victim->at_safe_point = NOT_AT_SAFE_POINT;
	WAKER_NOTE(victim, THREAD_AWAKENED, event, __builtin_return_address(0));
	thread_unlock(victim);

	/* Direct switch.  self (already TH_WAIT via the caller's assert_wait)
	 * is disposed -- and so parked -- by the victim's own post-switch
	 * thread_dispatch(); self resumes here when it is later woken. */
#if	MACHINE_PREEMPTION_LEVEL
	/*
	 * #599: one of the ways out of assert_wait()'s window, beside
	 * thread_block_reason(), thread_run() and clear_wait(): what the caller's
	 * assert_wait() raised is given back here, at splsched, or this
	 * processor keeps it and self leaves owing it.
	 */
	mp_disable_preemption();
	assert_wait_preempt_release(self);
	mp_enable_preemption();
#endif
	thread_invoke(self, victim, 0);

	splx(s);
	return TRUE;
}

#if	NCPUS > 1
/*
 *	thread_bind:
 *
 *	Force a thread to execute on the specified processor.
 *	If the thread is currently executing, it may wait until its
 *	time slice is up before switching onto the specified processor.
 *
 *	A processor of PROCESSOR_NULL causes the thread to be unbound.
 *	xxx - DO NOT export this to users.
 */
void
thread_bind(
	register thread_t	thread,
	processor_t		processor)
{
	spl_t	s;

	s = splsched();
	thread_lock(thread);
	thread_bind_locked(thread,processor);
	thread_unlock(thread);
	splx(s);
}

/*
 *	thread_bind_here:
 *
 *	Bind the calling thread to the processor it is running on, and answer
 *	which one (#646).  The read and the bind happen with preemption off,
 *	so the answer is the processor the thread stays on.  A caller that
 *	read cpu_number() bare and then counted on running there -- choosing
 *	"a processor that is not this one" for a test, say -- held a number
 *	that could already name a processor it had left.  Undone with
 *	thread_bind(current_thread(), PROCESSOR_NULL).
 */
int
thread_bind_here(void)
{
	int	cpu;

	disable_preemption();
	cpu = cpu_number();
	thread_bind(current_thread(), cpu_to_processor(cpu));
	enable_preemption();
	return cpu;
}
#endif	/*NCPUS > 1*/

/*
 * #319 instrumentation: is the global pset->runq.lock actually contended /
 * interfered with?  Per-CPU (cache-line isolated) counters; rdtsc around the
 * lock acquire in thread_select.  Dumped every few seconds from sched_thread
 * (PROCESS context -- printing from hertz_tick at interrupt level nested
 * inside the BSP's own console writes and wedged the OMEGA 32-CPU bring-up),
 * and only for intervals with real scheduling activity so boot output stays
 * untouched.  setrun vs gq (global-runq enqueues) shows the saturation ratio
 * -- how many wakeups fall onto the GLOBAL runq vs land on an idle CPU.  The
 * dump zeroes the counters, so each printed line is one interval -> the
 * cycles/acquire form a time series across a concurrency sweep.
 *
 * Diagnostic tool, compiled out by default: build with
 * cmake -DUROS_S319_INSTRUMENT=ON when measuring scheduler behavior.
 * 32-core results (2026-07): lock uncontended (~0.2% of CPU time), but idle
 * CPUs full-speed-polling runq.count inflated every acquire (842 vs 445 cyc)
 * -> the idle-loop gcount sampling fix below.
 */
#ifndef	S319_INSTRUMENT
#define	S319_INSTRUMENT	0
#endif

#if	S319_INSTRUMENT
#include <kern/tsc.h>		/* urmach_tsc (#537) */

struct s319_stat {
	unsigned long long	psetlock_cyc;	/* cycles acquiring pset->runq.lock */
	unsigned long		psetlock_cnt;	/* # acquisitions (thread_select) */
	unsigned long		psetlock_max;	/* worst single acquire (cycles) */
	unsigned long		setrun;		/* unbound thread_setrun calls */
	unsigned long		psetenq;	/* enqueues onto the GLOBAL runq */
	unsigned long		localhoff;	/* #356 hand-off-on-block enqueues */
	char			pad[64];	/* isolate each entry to its own line */
} s319[NCPUS] __attribute__((aligned(64)));

/*
 * The clock is <kern/tsc.h>'s (#537).  This had its own copy, the one of three
 * without the "memory" clobber or, on x86-64, the fence -- so a lock acquire's
 * cycles were read by a different clock than the profiles' columns.
 */

void
s319_dump(void)
{
	unsigned long	sum_avg = 0, navg = 0, mx = 0;
	unsigned long	tot_cnt = 0, tot_setrun = 0, tot_enq = 0, tot_lq = 0;
	int		cpu;

	/*
	 * Each CPU's cycles averaged in an unsigned long, which i386 divides
	 * with an instruction: a 64-bit divide there is a call to
	 * i386/divide64.c's loop (#415, #708).  A few seconds per CPU fits;
	 * then the averages are meaned.
	 */
	for (cpu = 0; cpu < NCPUS; cpu++) {
		unsigned long	cnt = s319[cpu].psetlock_cnt;

		if (cnt != 0) {
			sum_avg += (unsigned long) s319[cpu].psetlock_cyc / cnt;
			navg++;
		}
		if (s319[cpu].psetlock_max > mx)
			mx = s319[cpu].psetlock_max;
		tot_cnt += cnt;
		tot_setrun += s319[cpu].setrun;
		tot_enq += s319[cpu].psetenq;
		tot_lq += s319[cpu].localhoff;
		s319[cpu].psetlock_cyc = 0;
		s319[cpu].psetlock_cnt = 0;
		s319[cpu].psetlock_max = 0;
		s319[cpu].setrun = 0;
		s319[cpu].psetenq = 0;
		s319[cpu].localhoff = 0;
	}

	/*
	 * Only report intervals with real load: keeps bring-up and idle
	 * screens clean (and the bench's own output mostly unmolested).
	 */
	if (tot_setrun < 1000)
		return;
	printf("s319: setrun=%lu lq=%lu gq=%lu acq=%lu avg=%lu max=%lu cyc/acq\n",
	       tot_setrun, tot_lq, tot_enq, tot_cnt,
	       navg ? sum_avg / navg : 0, mx);
}
#endif	/* S319_INSTRUMENT */

/*
 *	The end of the slice that `thread' begins at `now': the rest of the one
 *	that it was preempted in, or a whole one.  0 for one that has no end
 *	(#1027).
 */
static unsigned long
slice_begin(
	register thread_t	thread,
	unsigned long		now)
{
	unsigned long	left = thread->unconsumed_quantum, whole, end;

	thread->unconsumed_quantum = 0;
	if (thread->policy == POLICY_FIFO || (thread->state & TH_IDLE))
		return 0;
	whole = machine_slice_counts(thread->policy == POLICY_RR ?
				     (unsigned) thread->sched_data :
				     sched_slice_us);
	end = now + (left != 0 && left < whole ? left : whole);
	return end != 0 ? end : 1;
}

/*
 *	A switch's part of the slices (#1027), as it is charged at `now'.
 *
 *	The old thread keeps the rest of its slice, for when it runs again; with
 *	none left it goes behind its equals, AST_QUANTUM, whatever took it off.
 *	The new one begins its own where it was selected; one that is handed the
 *	processor by name goes on with the old one's, which has nothing left
 *	then: two that hand it to each other would never come to the end of one,
 *	and an equal of theirs never run.
 */
static int
slice_switch(
	register processor_t	myprocessor,
	register thread_t	old_thread,
	register thread_t	new_thread,
	unsigned long		now,
	int			reason)
{
	unsigned long	end = myprocessor->slice_end;

	old_thread->unconsumed_quantum = 0;
	if (!myprocessor->slice_fresh)
		return reason;

	if (old_thread->policy != POLICY_FIFO) {
		if (end != 0 && (long) (end - now) > 0)
			old_thread->unconsumed_quantum = end - now;
		else
			reason |= AST_QUANTUM;
	}
	myprocessor->slice_fresh = FALSE;
	myprocessor->slice_end = slice_begin(new_thread, now);
	machine_slice_set();
	return reason;
}

/*
 *	Select a thread for this processor (the current processor) to run.
 *	May select the current thread.
 *	Assumes splsched.
 */

thread_t
thread_select(
	register processor_t	myprocessor)
{
	register thread_t	thread;
	processor_set_t		pset;
#if	NCPUS > 1
	register run_queue_t	runq = &myprocessor->runq;
#endif	/* NCPUS > 1 */
	boolean_t		other_runnable;

	/*
	 *	Check for other non-idle runnable threads.
	 */
	myprocessor->first_quantum = TRUE;
	pset = myprocessor->processor_set;
	thread = current_thread();

#if     NCPUS > 1
	simple_lock(&runq->lock);
#endif  /* NCPUS > 1 */
#if	S319_INSTRUMENT
	{
		unsigned long long	_s0, _s1;
		unsigned long		_sd;
		register int		_sc;

		_s0 = urmach_tsc();
		simple_lock(&pset->runq.lock);
		_s1 = urmach_tsc();
		_sd = (unsigned long) (_s1 - _s0);
		_sc = cpu_number();
		s319[_sc].psetlock_cyc += _sd;
		s319[_sc].psetlock_cnt++;
		if (_sd > s319[_sc].psetlock_max)
			s319[_sc].psetlock_max = _sd;
	}
#else
	simple_lock(&pset->runq.lock);
#endif

	other_runnable =
#if	NCPUS > 1
	    runq->count > 0 ||
#endif	/* NCPUS > 1 */
	    pset->runq.count > 0;

	if ((!other_runnable ||
#if	NCPUS > 1
	     runq->low > thread->sched_pri &&
#endif	/* NCPUS > 1 */
				pset->runq.low > thread->sched_pri
	    )		&&
#if	MACH_HOST
	    (thread->processor_set == pset) &&
#endif	/* MACH_HOST */
#if	NCPUS > 1
	    ((thread->bound_processor == PROCESSOR_NULL) ||
	     (thread->bound_processor == myprocessor)) &&
#endif	/* NCPUS > 1 */
	    (thread->state == TH_RUN)) {

		/* I am the highest priority runnable thread: */
		simple_unlock(&pset->runq.lock);
#if     NCPUS > 1
		simple_unlock(&runq->lock);
#endif  /* NCPUS > 1 */

		thread_lock(thread);
		if (thread->sched_stamp != sched_tick)
			update_priority(thread);
		thread_unlock(thread);
#if	NCPUS > 1
	} else if (other_runnable) {
		simple_unlock(&pset->runq.lock);
		simple_unlock(&runq->lock);
		thread = choose_thread(myprocessor);
#endif	/* NCPUS > 1 */
	} else {
#if     NCPUS > 1
		simple_unlock(&runq->lock);
#endif  /* NCPUS > 1 */

		/*
		 *	Nothing non-idle runnable, including myself.
		 *	Return if this
		 *	thread is still runnable on this processor.
		 *	Check for priority update if required.
		 */
		/* get an idle thread to run */
		thread = choose_pset_thread(myprocessor, pset);
	}

	/*
	 * #1189: a thread goes on with what was left of its slice, if it was
	 * preempted, and has a whole one if it slept or its last one ran out:
	 * thread_dispatch() leaves nothing then.  Each time it was chosen it
	 * had a whole one, and it goes back to the head of its queue when
	 * preempted, so one preempted more often than a quantum kept its
	 * equals off the processor for as long as that lasted.
	 *
	 * #1027: from the switch on (slice_switch()).  The thread that was
	 * running already has no switch, and the slice it had goes on, or
	 * another begins here if that one was over.
	 */
	myprocessor->slice_fresh = thread != current_thread();
	if (!myprocessor->slice_fresh) {
		if (myprocessor->slice_end == 0)
			myprocessor->slice_end =
				slice_begin(thread, machine_slice_now());
		machine_slice_set();
	}
	return (thread);
}


/*
 *	Stop running the current thread and start running the new thread.
 *	It returns when the current thread runs again.
 *	The reason parameter == AST_QUANTUM if the thread blocked
 *	because its quantum expired.
 *	Assumes splsched.
 */

mach_counter_t  c_thread_invoke_same;

void
thread_invoke(
	register thread_t	old_thread,
	register thread_t	new_thread,
	int			reason)
{
	etap_data_t	probe_data;

	/*
	 *	Mark thread interruptible.
	 */
	thread_lock(new_thread);
	new_thread->state &= ~TH_UNINT;

	/*
	 *	Check for invoking the same thread.
	 */
	if (old_thread == new_thread) {
		counter(++c_thread_invoke_same);
		thread_unlock(new_thread);
		return;
	}

	/*
	 *	Thread is now interruptible.
	 */
#if	NCPUS > 1
	mp_disable_preemption();
	new_thread->last_processor = current_processor();
	mp_enable_preemption();
#endif	/* NCPUS > 1 */

	thread_unlock(new_thread);

#if	NCPUS > 1
	/*
	 * #777: the old thread leaves the processor.  If the thread it queued
	 * here is the one that gets it, the bet was won.  If another does, one
	 * of higher priority or a processor's action thread, the bet was lost
	 * here: the wakee would wait behind that thread on a queue no other
	 * processor takes from, for as long as it runs and with others idle.
	 */
	if (old_thread->handoff_wakee != THREAD_NULL) {
		if (old_thread->handoff_wakee != new_thread)
			(void) thread_handoff_undo(URMACH_HANDOFF_UNDO_LEFT);
		old_thread->handoff_wakee = THREAD_NULL;
		old_thread->handoff_spare = FALSE;
	}
#endif	/* NCPUS > 1 */

	ETAP_DATA_LOAD(probe_data[0], new_thread);
	ETAP_DATA_LOAD(probe_data[1], old_thread->etap_reason);
	ETAP_DATA_LOAD(probe_data[2], reason);
	ETAP_PROBE_DATA(ETAP_P_THREAD_CTX,
			EVENT_END,
			old_thread,
			&probe_data,
			ETAP_DATA_ENTRY*3);

	ETAP_SET_REASON(old_thread, BLOCKED_ON_CLEAR);

	/*
	 *	Set up ast context of new thread and charge it from here on;
	 *	and the slices of the two (#1027).
	 */
	reason = slice_switch(current_processor(), old_thread, new_thread,
			      thread_switch_prepare(old_thread, new_thread),
			      reason);

	/*
	 *	switch_context is machine-dependent.  It does the
	 *	machine-dependent components of a context-switch, like
	 *	changing address spaces.  It updates active_threads.
	 */
#if	MACH_ASSERT
	if (watchacts & WA_SWITCH) {
	    vm_offset_t stack = new_thread->kernel_stack;
	    printf("thread_invoke(old=%p,new=%p) \n",
			old_thread, new_thread);
	    printf("\tcurrent_thr=%p\n", current_thread());
	}
#endif	/* MACH_ASSERT */

	old_thread->reason = reason;
	counter_always(c_thread_invoke_csw++);

	/*
	 * N.B. On return from the call to switch_context, 'old_thread'
	 * points at the thread that yielded to us.  Unfortunately, at
	 * this point, there are no simple_locks held, so if we are preempted
	 * before the call to thread_dispatch blocks preemption, it is
	 * possible for 'old_thread' to terminate, leaving us with a
	 * stale thread pointer.
	 */

	/*
	 * #411/#392: the trap this thread is inside stops doing work here and
	 * starts waiting.  Charged to its own column rather than left in the
	 * body phase, which is what made the first run of that profile report
	 * a Mach trap of three hundred million cycles.
	 *
	 * #392 also stamps the clock into new_thread's sample here: that stamp
	 * is the far side of the switch, and the thread being switched to is the
	 * only one that can charge the interval after it.
	 */
	SP_BLOCKED(old_thread, new_thread, SP_BODY);

	disable_preemption();
	old_thread = switch_context(old_thread, new_thread);

	/* #411: back on a processor — one of the two ways, the other being
	 * mach_msg()'s own switch (#392). */
	SP_BACK();

	/*
	 *	We're back.  Now old_thread is the thread that resumed
	 *	us, and we have to dispatch it.
	 */
#if	MACH_RT
	if (old_thread->preempt == TH_NOT_PREEMPTABLE) {
	    /*
	     * Mark that we have been really preempted
	     */
	    old_thread->preempt = TH_PREEMPTED;
	}
#endif /* MACH_RT */
	thread_dispatch(old_thread);
	/*
	 * #392: the switch is closed HERE and not at SP_BACK, because the issue
	 * asks for switch_context and thread_dispatch together -- a thread that
	 * has been switched to is not yet running its own code until the thread
	 * it displaced has been disposed of.
	 */
	SP_SWITCHED();
	enable_preemption();

	ETAP_DATA_LOAD(probe_data[0], old_thread);
	ETAP_PROBE_DATA(ETAP_P_THREAD_CTX,
			EVENT_BEGIN,
			current_thread(),
			&probe_data,
			ETAP_DATA_ENTRY*1);
}

/*
 *	thread_begin:
 *
 *	Called when launching a new thread, at splsched(): the switch to a
 *	thread that has never run comes out in the machine's trampoline, on
 *	that thread's own stack, and the trampoline calls this with the
 *	function the thread was made to begin in.
 */
void
thread_begin(
	register thread_t old_thread,
	void		(*start)(void))
{
	register thread_t self = current_thread();

	/*
	 *	We must dispatch the old thread and then
	 *	call the current thread's own function.
	 *	There might not be an old thread, if we are
	 *	the first thread to run on this processor.
	 *
	 *	Nothing to charge to the profile of #411: a thread that has
	 *	never run is in no trap, so it has no sample open.
	 */

	if (old_thread != THREAD_NULL)
		thread_dispatch(old_thread);
	self->at_safe_point = NOT_AT_SAFE_POINT;

	/*
	 * N.B. - the following is necessary, since thread_invoke()
	 * inhibits preemption on entry and reenables before it
	 * returns.  Unfortunately, the first time a newly-created
	 * thread executes, it magically appears here, and never
	 * executes the enable_preemption() call in thread_invoke().
	 */

	enable_preemption();
	spllo();

#if	MACH_ASSERT
	if (watchacts & WA_SCHED) {
		printf("thread_begin(old=%p) thr_self=%p, start=%p\n",
			old_thread, self, start);
	}
#endif	/* MACH_ASSERT */

	(*start)();
	/*NOTREACHED*/
}

#if	MACH_LDEBUG || MACH_KDB || DEBUG

#define THREAD_LOG_SIZE		300

struct {
	unsigned int	stamp;
	thread_t	thread;
	long		info1;
	long		info2;
	long		info3;
	char		* action;
} thread_log[THREAD_LOG_SIZE];

int		thread_log_index;

void		check_thread_time(long n);


int	check_thread_time_crash;

#if 0
void
check_thread_time(long us)
{
	struct t64	temp;

	if (!check_thread_time_crash)
		return;

	temp = thread_log[0].stamp;
	cyctm05_diff (&thread_log[1].stamp, &thread_log[0].stamp, &temp);

	if (temp.l >= us && thread_log[1].info != 0x49) /* HACK!!! */
		panic ("check_thread_time");
}
#endif

/*
 * 🔥 THE GUARD ON THE DEFINITION DID NOT COVER THE GUARD ON THE CALLERS (#415).
 *
 * This is compiled under `#if MACH_LDEBUG || MACH_KDB' -- see the block that
 * opens above -- and device/ds_routines.c calls it under `#if DEBUG'.  Two
 * conditions, never compared, and on i386 they happened to overlap because
 * that target builds with MACH_KDB=1.  x86-64 builds with MACH_KDB=0, so a
 * Debug configuration there compiled thirteen calls to a function nothing
 * defined and did not link.
 *
 * ⚠️ And the declarations disagreed as well: kern/clock.c said
 * `void (thread_t, char *)' against this `(char *, long, long, long)'.  C
 * compares nothing across translation units, and the linker was never asked
 * because no configuration that compiled the callers had ever been built.
 *
 * ⚠️ I first "fixed" this by adding a second definition in kern/debug.c,
 * having concluded from a grep truncated by `head' that there was none.  The
 * i386 Debug build said `multiple definition' immediately.  An enumeration
 * that has been cut short is not an enumeration.
 */
void
log_thread_action(char * action, long info1, long info2, long info3)
{
	int	i;
	spl_t	x;
	static  unsigned int tstamp;

#if 0
	if (!cyctm05_initialized)
		return;
#endif

	x = sploff();

	for (i = THREAD_LOG_SIZE-1; i > 0; i--) {
		thread_log[i] = thread_log[i-1];
	}

#if 0
	do {
		cyctm05_stamp_masked (&thread_log[0].stamp);

	} while ((thread_log[0].stamp.l & 0x0000ffff) == 0);
#else
	thread_log[0].stamp = tstamp++;
#endif
	thread_log[0].thread = current_thread();
	thread_log[0].info1 = info1;
	thread_log[0].info2 = info2;
	thread_log[0].info3 = info3;
	thread_log[0].action = action;
/*	strcpy (&thread_log[0].action[0], action);*/

	splon(x);
}
#endif /* MACH_LDEBUG || MACH_KDB */

#if	MACH_KDB
#include <ddb/db_output.h>
void		db_show_thread_log(void);

void
db_show_thread_log(void)
{
	int	i;

	db_printf ("%s %s %s %s %s %s\n", " Thread ", "  Info1 ", "  Info2 ",
			"  Info3 ", "    Timestamp    ", "Action");

	for (i = 0; i < THREAD_LOG_SIZE; i++) {
		db_printf ("%08x %08x %08x %08x %08x %s\n",
			thread_log[i].thread,
			thread_log[i].info1,
			thread_log[i].info2,
			thread_log[i].info3,
			thread_log[i].stamp,
			thread_log[i].action);
	}
}
#endif	/* MACH_KDB */

/*
 *	thread_block_reason:
 *
 *	Block the current thread.  If the thread is runnable
 *	then someone must have woken it up between its request
 *	to sleep and now.  In this case, it goes back on a
 *	run queue.
 *
 *	A thread that sleeps keeps its kernel stack and the frames
 *	on it, and returns from here when it runs again.
 */

counter(mach_counter_t  c_thread_block_calls = 0;)
 
#if     FAST_IDLE
unsigned int    fast_idle_enabled = 0;
counter(mach_counter_t  c_thread_block_run_hit = 0;)
counter(mach_counter_t  c_thread_block_run_miss = 0;)
counter(mach_counter_t  c_thread_block_fast_idle_rejected = 0;)
#endif  /* FAST_IDLE */

void
thread_block_reason(
	int	safe_point,
	int	reason)
{
	register thread_t thread = current_thread();
	register processor_t myprocessor;
	register thread_t new_thread;
	spl_t		s;
	int             ast_flags;
	register int	aborted;
#if	FAST_IDLE
	int		fast_idle_allowed = 1;
#endif	/* FAST_IDLE */

	counter(++c_thread_block_calls);

	check_simple_locks();

	s = splsched();

	mp_disable_preemption();

	/*
	 * 🔑 AT splsched (#490).  What assert_wait() took is given back here
	 * because the window it was protecting ends exactly here: from this
	 * point the thread is committed to the scheduler, which is where being
	 * taken off the processor is the intended outcome rather than the
	 * defect.  #599: the level does reach zero before thread_invoke()
	 * raises it again -- mp_enable_preemption() below -- and what keeps an
	 * AST out of that stretch is the spl: trap_take_ast refuses a kernel-
	 * mode AST when the interrupt level is not spllo.  On x86-64 the spl
	 * is a software level and interrupts still arrive at splsched; only the
	 * AST is refused.
	 *
	 * ⚠️ Unconditional, and it is a no-op for a thread that declared no
	 * wait -- thread_block() is called by plenty that did not.
	 */
	assert_wait_preempt_release(thread);

	myprocessor = current_processor();

	thread_lock(thread);
	thread->at_safe_point = safe_point;

	aborted = (thread->state & TH_ABORT);
	if( aborted )
		clear_wait_locked( thread, THREAD_INTERRUPTED, TRUE );
	/*
	 * #787: a wait that ended before the block -- wake_dequeued() takes
	 * TH_WAIT off a thread that is still running and leaves TH_UNINT --
	 * leaves the state TH_RUN|TH_UNINT, and thread_select() keeps the
	 * running thread only at exactly TH_RUN: it gave way to anything
	 * runnable, a lower priority included, until a tick looked again.
	 * The wait is over and the bit with it, here, before the selection;
	 * thread_invoke() cleared it only once the thread was switched back
	 * to, after it had been passed over.
	 */
	if ((thread->state & (TH_WAIT | TH_UNINT)) == TH_UNINT)
		thread->state &= ~TH_UNINT;
	thread_unlock(thread);

#if	FAST_TAS
	{
		extern int recover_ras();

		if (csw_needed(thread, myprocessor))
			recover_ras(thread);
	}
#endif	/* FAST_TAS */

	/* Unconditionally remove either | both */
	ast_off(cpu_number(), (AST_QUANTUM|AST_BLOCK|AST_URGENT));

      restart: (void)&&restart; /* suppress unused-label: goto inside #if FAST_IDLE */
	new_thread = thread_select(myprocessor);
	assert(new_thread);

#if	FAST_IDLE
	/*
	 *	If the thread yielding the processor is "important",
	 *	i.e., not idle or depressed, and is about to switch
	 *	to an un-important thread, then short-cut instead
	 *	into the idle loop, in the context of the current
	 *	thread.  That way, the current thread can be "awoken"
	 *	and restored to a fully-running condition very quickly,
	 *	without any context switch overhead or latency.
	 *	However, only try this short-cut once per thread_block,
	 *	because there are still good reasons to wind up in the
	 *	real idle thread.
	 */
	if (new_thread->priority >= DEPRESSPRI &&
	    thread->priority < DEPRESSPRI &&
	    fast_idle_enabled &&
	    fast_idle_allowed) {
		/*
		 *	Re-enqueue the newly-selected thread so that
		 *	it remains eligible to run.  The thread priority
		 *	checks, above, as a side-effect guarantee that
		 *	we don't have to worry about the case where
		 *	thread_select specifies the same thread to run again.
		 */
		if (new_thread->state & TH_IDLE) {
#if	NCPUS > 1
			myprocessor->processor_set->idle_count--;
#else	/* NCPUS > 1 */
			default_pset.idle_count--;
#endif	/* NCPUS > 1 */
			myprocessor->state = PROCESSOR_RUNNING;
		} else {
			thread_lock(new_thread);
			thread_setrun(new_thread, FALSE, TAIL_Q);
			thread_unlock(new_thread);
		}
		spllo();
		fast_idle_allowed = idle_thread_loop(FAKE_IDLE_THREAD);
		/*
		 *	Taking thread lock to peek at these bits
		 *	can't eliminate a race; so don't bother.
		 */
		if ((thread->state & (TH_WAIT|TH_SUSP|TH_RUN)) == TH_RUN) {
			/*
			 *	Caller may have asked to block
			 *	uninterruptibly, and the current
			 *	scheduler algorithms don't always
			 *	clear this bit when waking a thread
			 *	in the weird state we were just in
			 *	(RUN/WAIT/SUSP).
			 */
			if (thread->state & TH_UNINT) {
				thread_lock(thread);
				thread->state &= ~TH_UNINT;
				thread_unlock(thread);
			}
			counter(++c_thread_block_run_hit);
			splx(s);
			mp_enable_preemption();
			return;
		} else {
			counter(++c_thread_block_run_miss);
			counter(fast_idle_allowed ? 0 :
				++c_thread_block_fast_idle_rejected);
			(void) splsched();
			goto restart;
		}
	}
#endif	/* FAST_IDLE */

	mp_enable_preemption();

	thread_invoke(thread, new_thread, reason);

	splx(s);
}

/*
 *	thread_block:
 *
 *	Now calls thread_block_reason() which forwards the
 *	the reason parameter to thread_invoke() so it can
 *	do the right thing if the thread's quantum expired.
 */
void
thread_block(void)
{
	thread_block_reason(NOT_AT_SAFE_POINT, 0);
}

/*
 *	thread_block_at:
 *
 *	thread_block() at a safe point.
 */
void
thread_block_at(
	int	safe_point)
{
	thread_block_reason(safe_point, 0);
}

/*
 *	thread_run:
 *
 *	Switch directly from the current thread to a specified
 *	thread.  Both the current and new threads must be
 *	runnable.
 */
void
thread_run(
	int			safe_point,
	register thread_t	new_thread,
	int			reason)		/* #889: as thread_invoke()'s */
{
	register thread_t thread = current_thread();
	spl_t	s;

#if	MACH_ASSERT
	if (watchacts & WA_SWITCH)
		printf("thread_run(safe_point=%d,thr=%p) self=%p\n",
			safe_point, new_thread, thread);
#endif	/* MACH_ASSERT */

	s = splsched();
#if	MACHINE_PREEMPTION_LEVEL
	/*
	 * #599: as in thread_block_reason(), the wait window ends here, at
	 * splsched(): the level does reach zero with TH_WAIT set before
	 * thread_invoke() raises it again, and what keeps an AST out of that
	 * stretch is the spl -- trap_take_ast refuses a kernel-mode AST when
	 * the interrupt level is not spllo; interrupts themselves still arrive
	 * on x86-64 -- as it is in thread_block_reason().  It used to be given
	 * back before splsched, where a return could take the AST.  Only
	 * thread_switch(SWITCH_OPTION_WAIT) with a hand-off hint reaches this
	 * with a wait declared; a no-op for everyone else.
	 */
	mp_disable_preemption();
	assert_wait_preempt_release(thread);
	mp_enable_preemption();
#endif
	thread_lock(thread);
	thread->at_safe_point = safe_point;
	thread_unlock(thread);
	thread_invoke(thread, new_thread, reason);
	splx(s);

#if	MACH_ASSERT
	if (watchacts & WA_SWITCH)
		printf("\tthread_run BACK AS thr=%p\n", current_thread());
#endif	/* MACH_ASSERT */
}


/*
 *	Dispatches a running thread that is not	on a runq.
 *	Called at splsched.
 */

void
thread_dispatch(
	register thread_t	thread)
{
	/*
	 *	If we are discarding the thread's stack, we must do it
	 *	before the thread has a chance to run.
	 */

#if	MACH_ASSERT
	if (watchacts & WA_SWITCH)
		printf("\tthread_dispatch(thr=%p)\n", thread);
#endif	/* MACH_ASSERT */

	/*
	 * #331 step 2: primary QSBR quiescent point.  We run here as the new
	 * thread just after a context switch, so this CPU has passed through a
	 * point with no active RCU reader (a reader never blocks/switches).
	 */
	urmach_rcu_quiescent_state();

	wake_lock(thread);
	thread_lock(thread);

	switch (thread->state & (TH_RUN|TH_WAIT|TH_UNINT|TH_IDLE)) {
	    case TH_RUN			    | TH_UNINT:
	    case TH_RUN:
		/*
		 *	No reason to stop.  Put back on a run queue.
		 */
	
		if (thread->reason & AST_QUANTUM) {
			/* #1189: before the queue, where another processor
			 * may take it at once */
			thread->unconsumed_quantum = 0;
			thread_setrun(thread, FALSE, TAIL_Q);
		}
		else {
			thread_setrun(thread, FALSE, HEAD_Q);
		}
		break;

	    case TH_RUN | TH_WAIT	    | TH_UNINT:
	    case TH_RUN | TH_WAIT:
		thread->sleep_stamp = sched_tick;
		/* fallthrough */
	    case	  TH_WAIT:			/* this happens! */
	
		/*
		 *	Waiting
		 */
		thread->state &= ~TH_RUN;
		if (thread->policy == POLICY_TIMESHARE)
			thread->unconsumed_quantum = 0;		/* #1189 */
		if (thread->wake_active) {
		    thread->wake_active = FALSE;
			thread_unlock(thread);
		    wake_unlock(thread);
		    thread_wakeup((event_t)&thread->wake_active);
		    return;
		}
		break;

	    case TH_RUN | TH_IDLE:
		/*
		 *	Drop idle thread -- it is already in
		 *	idle_thread_array.
		 */
		break;

	    default:
		panic("State 0x%x \n",thread->state);
	}
	thread_unlock(thread);
	wake_unlock(thread);
}

/*
 *	Define shifts for simulating (5/8)**n
 */

shift_data_t	wait_shift[32] = {
	{1,1},{1,3},{1,-3},{2,-7},{3,5},{3,-5},{4,-8},{5,7},
	{5,-7},{6,-10},{7,10},{7,-9},{8,-11},{9,12},{9,-11},{10,-13},
	{11,14},{11,-13},{12,-15},{13,17},{13,-15},{14,-17},{15,19},{16,18},
	{16,-19},{17,22},{18,20},{18,-20},{19,26},{20,22},{20,-22},{21,-27}};

/*
 *	do_priority_computation:
 *
 *	Calculate new priority for thread based on its base priority plus
 *	accumulated usage.  PRI_SHIFT and PRI_SHIFT_2 convert from
 *	usage to priorities.  SCHED_SHIFT converts for the scaling
 *	of the sched_usage field by SCHED_SCALE.  This scaling comes
 *	from the multiplication by sched_load (thread_timer_delta)
 *	in sched.h.  sched_load is calculated as a scaled overload
 *	factor in compute_mach_factor (mach_factor.c).
 */
#ifdef	PRI_SHIFT_2
#if	PRI_SHIFT_2 > 0
#define do_priority_computation(th, pri)				\
	MACRO_BEGIN							\
	(pri) = (th)->priority	/* start with base priority */		\
	    + ((th)->sched_usage >> (PRI_SHIFT + SCHED_SHIFT))		\
	    + ((th)->sched_usage >> (PRI_SHIFT_2 + SCHED_SHIFT));	\
	if ((pri) > LPRI) (pri) = LPRI;					\
	MACRO_END
#else	/* PRI_SHIFT_2 */
#define do_priority_computation(th, pri)				\
	MACRO_BEGIN							\
	(pri) = (th)->priority	/* start with base priority */		\
	    + ((th)->sched_usage >> (PRI_SHIFT + SCHED_SHIFT))		\
	    - ((th)->sched_usage >> (SCHED_SHIFT - PRI_SHIFT_2));	\
	if ((pri) > LPRI) (pri) = LPRI;					\
	MACRO_END
#endif	/* PRI_SHIFT_2 */
#else	/* defined(PRI_SHIFT_2) */
#define do_priority_computation(th, pri)				\
	MACRO_BEGIN							\
	(pri) = (th)->priority	/* start with base priority */		\
	    + ((th)->sched_usage >> (PRI_SHIFT + SCHED_SHIFT));		\
	if ((pri) > LPRI) (pri) = LPRI;					\
	MACRO_END
#endif	/* defined(PRI_SHIFT_2) */

/*
 *	compute_priority:
 *
 *	Compute the effective priority of the specified thread.
 *	The effective priority computation is as follows:
 *
 *	Take the base priority for this thread and add
 *	to it an increment derived from its cpu_usage.
 *
 *	The thread *must* be locked by the caller. 
 */

void
compute_priority(
	register thread_t	thread,
        boolean_t		resched)
{
	register int	pri;
	
	pri = 0;

	if (thread->policy == POLICY_TIMESHARE) {
	    do_priority_computation(thread, pri);
	    if (thread->depress_priority < 0)
		set_pri(thread, pri, resched);
	    else
		thread->depress_priority = pri;
	}
	else {
	    set_pri(thread, thread->priority, resched);
	}
}

/*
 *	compute_my_priority:
 *
 *	Version of compute priority for current thread or thread
 *	being manipulated by scheduler (going on or off a runq).
 *	Only used for priority updates.  Policy or priority changes
 *	must call compute_priority above.  Caller must have thread
 *	locked and know it is timesharing and not depressed.
 */

void
compute_my_priority(
	register thread_t	thread)
{
	register int temp_pri;

	do_priority_computation(thread,temp_pri);
	assert(thread->runq == RUN_QUEUE_NULL);
	thread->sched_pri = temp_pri;
}

/*
 *	recompute_priorities:
 *
 *	Update the priorities of all threads periodically.
 */
void
recompute_priorities(void)
{
	register thread_t	thread;

#if	SIMPLE_CLOCK
	int			new_usec;
#endif	/* SIMPLE_CLOCK */

	sched_tick++;		/* age usage one more time */
	(void) callout_reset_on(&recompute_priorities_callout, 1000000000ULL,
				0, (callout_func_t *) recompute_priorities,
				(void *) 0, master_cpu, 0);	/* #1025 */
#if	SIMPLE_CLOCK
	/*
	 *	Compensate for clock drift.  sched_usec is an
	 *	exponential average of the number of microseconds in
	 *	a second.  It decays in the same fashion as cpu_usage.
	 */
	new_usec = sched_usec_elapsed();
	sched_usec = (5*sched_usec + 3*new_usec)/8;
#endif	/* SIMPLE_CLOCK */
	/*
	 *	Wakeup scheduler thread.
	 */
	thread = sched_thread_id;
	if (thread != THREAD_NULL) {
		spl_t s = splsched();
		thread_lock(thread);
		clear_wait_locked(thread, THREAD_AWAKENED, FALSE);
		/*
		 * One test (#605).  It was written twice, nested, both copies
		 * under the thread lock, so the inner one could never decide
		 * anything the outer had not -- and invited an edit to one.
		 */
		if (sched_tick - thread->sched_stamp > 1)
			update_priority(thread);
		thread_unlock(thread);
		splx(s);
	}
}

/*
 *	update_priority
 *
 *	Cause the priority computation of a thread that has been 
 *	sleeping or suspended to "catch up" with the system.  Thread
 *	*MUST* be locked by caller.  If thread is running, then this
 *	can only be called by the thread on itself.
 */
void
update_priority(
	register thread_t	thread)
{
	register unsigned int	ticks;
	register shift_t	shiftp;
	register int		temp_pri;

	ticks = sched_tick - thread->sched_stamp;
	assert(ticks != 0);

	/*
	 *	If asleep for more than 30 seconds forget all
	 *	cpu_usage, else catch up on missed aging.
	 *	5/8 ** n is approximated by the two shifts
	 *	in the wait_shift array.
	 */
	thread->sched_stamp += ticks;
	thread_timer_delta(thread);
	if (ticks >  30) {
		thread->cpu_usage = 0;
		thread->sched_usage = 0;
	}
	else {
		thread->cpu_usage += thread->cpu_delta;
		thread->sched_usage = sched_usage_sum(thread->sched_usage,
						      thread->sched_delta);
		shiftp = &wait_shift[ticks];
		if (shiftp->shift2 > 0) {
		    thread->cpu_usage =
			(thread->cpu_usage >> shiftp->shift1) +
			(thread->cpu_usage >> shiftp->shift2);
		    thread->sched_usage =
			(thread->sched_usage >> shiftp->shift1) +
			(thread->sched_usage >> shiftp->shift2);
		}
		else {
		    thread->cpu_usage =
			(thread->cpu_usage >> shiftp->shift1) -
			(thread->cpu_usage >> -(shiftp->shift2));
		    thread->sched_usage =
			(thread->sched_usage >> shiftp->shift1) -
			(thread->sched_usage >> -(shiftp->shift2));
		}
	}
	thread->cpu_delta = 0;
	thread->sched_delta = 0;

	/*
	 *	Recompute priority if appropriate.
	 */
	if (
	    (thread->policy == POLICY_TIMESHARE) &&
	    (thread->depress_priority < 0)) {
		run_queue_t	rq;

		do_priority_computation(thread, temp_pri);
		rq = rem_runq(thread);
		thread->sched_pri = temp_pri;
		if (rq != RUN_QUEUE_NULL)
			thread_setrun(thread, TRUE, TAIL_Q);
	}
}

/*
 * Put a thread on a run queue whose lock is held, at its priority, and take
 * it off one -- all but the count, which is the caller's, because the idle
 * loop reads it without the lock (#1026, run_queue_requeue()).
 */
static __inline__ void
run_queue_link(
	register run_queue_t	rq,
	register thread_t	th,
	boolean_t		tail)
{
	register int	whichq = th->sched_pri;

	if ( tail ) {
		enqueue_tail(&(rq)->runq[whichq], (queue_entry_t) (th));
	} else {
		enqueue_head(&(rq)->runq[whichq], (queue_entry_t) (th));
	}
	setbit(whichq, (rq)->bitmap);
	if (whichq < (rq)->low) {
		(rq)->low = whichq;
	}
	if (whichq == DEPRESSPRI)
		(rq)->depress_count++;
	(th)->runq = (rq);
	(th)->whichq = whichq;
}

static __inline__ void
run_queue_unlink(
	register run_queue_t	rq,
	register thread_t	th)
{
	remqueue(&rq->runq[0], (queue_entry_t) th);
	if (th->whichq == DEPRESSPRI)
		rq->depress_count--;
	if (queue_empty(rq->runq + th->sched_pri)) {
		/* update run queue status */
		clrbit(th->sched_pri, rq->bitmap);
		rq->low = ffsbit(rq->bitmap);
	}
	th->runq = RUN_QUEUE_NULL;
}

/*
 * Enqueue thread on run_queue.
 */
int
run_queue_enqueue(
	register run_queue_t	rq,
	register thread_t	th,
	boolean_t		tail)
{
	register int	whichq;
	int oldrqcount;

	whichq = (th)->sched_pri;
	if (whichq < 0 || whichq > MINPRI) {
		panic("run_queue_enqueue: bad pri (%d)\n", whichq);
	}
#if	NCPUS > 1
	if (th->bound_processor != PROCESSOR_NULL &&
	    rq != &th->bound_processor->runq) {
		sched_bound_displaced++;			/* #615 */
		sched_bound_displaced_slot = th->bound_processor->slot_num;
	}
#endif	/* NCPUS > 1 */

	simple_lock(&(rq)->lock);	/* lock the run queue */
#if	DEBUG
	checkrq((rq), "run_queue_enqueue: before adding thread");
#endif	/* DEBUG */
	assert(th->runq == RUN_QUEUE_NULL);
	/*
	 * #1158: and the thread's lock held, by whoever puts it here.  A null
	 * runq is the thread lock's (kern/thread.h), so a thread put on a queue
	 * without its lock lands under the feet of one that holds it and has
	 * just read it on none: thread_depress_timeout()'s set_pri() did, and
	 * asserted that it still was.  Read, not owned -- the word says only
	 * that the lock is held, which is what the protocol asks.
	 */
	assert(hw_lock_held(&th->lock.interlock));
	run_queue_link(rq, th, tail);
	oldrqcount = (rq)->count++;
#if	DEBUG
	thread_check((th), (rq));
	checkrq((rq), "run_queue_enqueue: after adding thread");
#endif	/* DEBUG */
	simple_unlock(&(rq)->lock);
	return( oldrqcount );
}

#if	NCPUS > 1
/*
 * #356: run-time gate for the synchronous-RPC hand-off-on-block placement
 * (see the hint consumption in thread_setrun).  On x86-64 it is on, for a
 * thread of any task (#446, #777: x86_64/cpu/startup.c).  On i386 it is off by
 * default, for same-binary A/B on hardware: -X turns it on, or -P, its old
 * name, for a thread of the waker's task.
 *
 * The hand-off also stays dormant until EVERY CPU has passed cpu_up()
 * (machine_info.avail_cpus reaches real_ncpus -- guaranteed on any boot
 * that completes, since start_other_cpus barriers on all APs): shifting
 * bench wakeup placement DURING bring-up widened a latent window where a
 * slave-init AP (no current_thread yet) kernel-faults into a contended map
 * mutex and panics in assert_wait ("sleep before scheduler is up", seen on
 * OMEGA cpu 20).  Placement only matters under load, so keep it off until
 * bring-up is done.
 */
/* .data, NOT bss: parse_arguments() runs BEFORE i386_init()'s BSS clear, so a
 * zero-initialised flag would be silently wiped back to 0 after -P set it --
 * the exact #337 trap (see halt_in_debugger in model_dep.c). */
int	sched_rpc_handoff __attribute__((section(".data"))) = 0;
extern int	real_ncpus;

/*
 * #446: what the hand-off did.  Each processor counts the woken threads it queued on
 * itself, split by whether the thread was of its waker's task, and the census
 * says the sums (x86_64/cpu/quiet_census.c).  A line of its own for each
 * processor because this is the hand-off's own path, taken on every RPC: one
 * shared counter would be a cache line passed between the very processors whose
 * placement is being measured.  Each counter has one writer, its processor, so
 * none is lost; a sum read while they move is a little behind, which a count of
 * what happened can afford.
 */
static struct sched_handoff_count {
	unsigned long	same_task;
	unsigned long	other_task;
	unsigned long	other_task_fenced;	/* sent to an idle processor */
	unsigned long	undone[SCHED_HANDOFF_UNDO_WHERE];	/* #777 */
} __attribute__((aligned(64))) sched_handoff_count[NCPUS];

/*
 * The third count is the check (#446): a woken thread of another task, its
 * waker about to block, that the same-task fence sent to an idle processor
 * instead.  Where the hand-off reaches any task it has to stay at zero, and the
 * census says WRONG when it does not -- which is how the fence, put back by a
 * patch or by a mistake, is seen in the first boot after it.
 */
void
sched_rpc_handoff_counts(
	unsigned long	*same_task,
	unsigned long	*other_task,
	unsigned long	*other_task_fenced)
{
	int	cpu;

	*same_task = 0;
	*other_task = 0;
	*other_task_fenced = 0;
	for (cpu = 0; cpu < NCPUS; cpu++) {
		*same_task += sched_handoff_count[cpu].same_task;
		*other_task += sched_handoff_count[cpu].other_task;
		*other_task_fenced += sched_handoff_count[cpu].other_task_fenced;
	}
}

/*
 * #777: the bets lost and undone, by where it showed: SCHED_HANDOFF_UNDO_*
 * and URMACH_HANDOFF_UNDO_*.
 */
void
sched_rpc_handoff_undone(
	unsigned long	undone[SCHED_HANDOFF_UNDO_WHERE])
{
	int	cpu, where;

	for (where = 0; where < SCHED_HANDOFF_UNDO_WHERE; where++) {
		undone[where] = 0;
		for (cpu = 0; cpu < NCPUS; cpu++)
			undone[where] += sched_handoff_count[cpu].undone[where];
	}
}

/*
 * #777: undo a hand-off on block whose bet was lost.
 *
 * The hint queued the woken thread on this processor's own run queue, which
 * no other processor takes from (thread_select() reads its own and the set's),
 * on the bet that the waker would block at once and leave it the processor.
 * Where the waker does not -- its receive found a message, or its call
 * returns to user space unblocked -- the woken thread would wait behind it for
 * a tick or a quantum.  So it is taken off this queue and dispatched the
 * ordinary way, to an idle processor if there is one, and a lost race costs
 * microseconds instead.
 *
 * The waker knows the thread by name only: once it ran, it may have exited,
 * so handoff_wakee is never followed.  It is looked for on this processor's
 * queue, under the queue's lock, by comparing pointers; a thread found there
 * is alive, since a thread on a run queue has not run.  Not found, it already
 * ran, and there is nothing to undo.  The queue is this processor's because the
 * waker cannot have moved with a hand-off pending: it leaves a processor through
 * thread_invoke(), which settles it, or through the hot path's switch, which
 * settles it first.
 *
 * Called at splsched or lower, with no lock held; returns whether it undid one.
 */
boolean_t
thread_handoff_undo(
	int	where)
{
	thread_t	self = current_thread();
	thread_t	th = self->handoff_wakee;
	run_queue_t	rq;
	queue_t		q = (queue_t) 0;
	queue_entry_t	e;
	int		whichq;
	boolean_t	found = FALSE;
	spl_t		s;

	if (th == THREAD_NULL)
		return FALSE;
	self->handoff_wakee = THREAD_NULL;
	self->handoff_spare = FALSE;

	s = splsched();
	mp_disable_preemption();
	rq = &current_processor()->runq;
	simple_lock(&rq->lock);
	for (whichq = rq->low; whichq <= MINPRI && !found; ) {
		q = rq->runq + whichq;
		for (e = queue_first(q); !queue_end(q, e); e = queue_next(e))
			if ((thread_t) e == th) {
				found = TRUE;
				break;
			}
		if (!found)
			whichq++;
	}
	if (found) {
		remqueue(q, (queue_entry_t) th);
		rq->count--;
		if (th->whichq == DEPRESSPRI)
			rq->depress_count--;
		if (queue_empty(q)) {
			clrbit(whichq, rq->bitmap);
			rq->low = ffsbit(rq->bitmap);
		}
		th->runq = RUN_QUEUE_NULL;
	}
	simple_unlock(&rq->lock);
	if (found) {
		thread_lock(th);
		thread_setrun(th, TRUE, TAIL_Q);	/* no hint now: the ordinary way */
		thread_unlock(th);
		sched_handoff_count[cpu_number()].undone[where]++;
	}
	mp_enable_preemption();
	splx(s);
	return found;
}
#endif	/* NCPUS > 1 */

/*
 * #615: a bound thread queued on a run queue other than its own processor's,
 * where a processor it is not bound to may take it -- counted by
 * run_queue_enqueue() wherever it happens.  thread_setrun()'s unbound branch
 * did it: a bound thread waiting in its processor's next_thread, displaced by
 * a more urgent unbound one, went to the processor SET's queue, and
 * pmap_bench caught its worker bound to processor 0 running wholly on
 * another.  Counted without a lock of its own -- two processors at once may
 * lose an increment, which a count of presence can afford -- and read by
 * pmap_bench after each arm.
 */
unsigned int	sched_bound_displaced;
int		sched_bound_displaced_slot = -1;

/*
 *	urmach_processor_dispatch:
 *
 *	Gives an idle processor its thread (#799).  The idle loop can leave its
 *	wait for a count on a queue, and then it reads state and takes
 *	PROCESSOR_DISPATCHING to mean that next_thread is there.  So next_thread
 *	is written first, and the order is the compiler's to keep: neither field
 *	is volatile, and i386's build wrote them the other way at two sites of
 *	three.  Both targets are TSO, so a compiler barrier is all it takes here
 *	and in the reader; a port to weak memory needs real ones in both.
 *
 *	Called with the locks that let this processor be taken off the idle
 *	queue: the readers take none of them.
 */
static __inline__ void
urmach_processor_dispatch(
	processor_t	processor,
	thread_t	th)
{
	processor->next_thread = th;
	urmach_rcu_barrier();
	processor->state = PROCESSOR_DISPATCHING;
}

/*
 *	urmach_processor_dispatched_thread:
 *
 *	The readers' half of urmach_processor_dispatch(): the thread given to a
 *	processor the caller has just found PROCESSOR_DISPATCHING.  There are
 *	two readers on the processor itself: the idle loop, and thread_setrun()
 *	in an interrupt that comes while the idle loop waits and another
 *	processor is writing.  With no other processor to write,
 *	thread_setrun()'s NCPUS == 1 branch reads the field as it is.
 */
static __inline__ thread_t
urmach_processor_dispatched_thread(
	processor_t	processor)
{
	thread_t	th;

	urmach_rcu_barrier();
	th = processor->next_thread;
	if (th == THREAD_NULL)
		panic("processor %d is DISPATCHING with no next_thread (#799)",
		      processor->slot_num);
	return (th);
}

#if	NCPUS > 1
/*
 *	pset_idle_dispatch:
 *
 *	Gives th, locked and on no run queue, to the first of the set's idle
 *	processors; FALSE when there is none.  Preemption is off.
 */
static boolean_t
pset_idle_dispatch(
	processor_set_t	pset,
	thread_t	th)
{
	processor_t	processor;

	simple_lock(&pset->idle_lock);
	if (pset->idle_count == 0) {
		simple_unlock(&pset->idle_lock);
		return FALSE;
	}
	processor = (processor_t) queue_first(&pset->idle_queue);
	queue_remove(&pset->idle_queue, processor, processor_t,
		processor_queue);
	pset->idle_count--;
	urmach_processor_dispatch(processor, th);
	simple_unlock(&pset->idle_lock);
#if	POWER_SAVE
	machine_idle_wake(processor->slot_num);
#endif	/* POWER_SAVE */
	return TRUE;
}

/*
 *	pset_second_look:
 *
 *	th has just gone on the set's run queue because the count of the
 *	set's idle processors said none, and one may have gone idle since
 *	(#1026): it looked at the queue before th was on it, and counted
 *	itself after the count was read.  Nobody told it, and it waits with a
 *	thread to run on its queue.  Its tick ended that wait, up to ten
 *	milliseconds late; without one, th waits for as long as the other
 *	processors have something else.
 *
 *	🔑 So the count is read again now that th is on the queue.  A
 *	processor that goes idle counts itself, and looks at the queue once
 *	more before it waits (machine_idle()).  Each side writes its own word
 *	and then reads the other's -- Dekker's pair, the shape of
 *	tools/litmus -- and with a full fence between the two on both sides,
 *	at least one sees the other.  The idle side's is the one that goes
 *	with saying it waits; this side's is here.
 *
 *	The processor found is given th, taken back off the queue, rather than
 *	woken to look there: by the time it is woken it may have been given
 *	another thread, and a second idle one would not be told.  th is locked,
 *	so when it is not on the queue any more, a processor has taken it to
 *	run it.
 */
static void
pset_second_look(
	processor_set_t	pset,
	thread_t	th,
	boolean_t	tail)
{
	for (;;) {
		smp_mb();
		if (pset->idle_count == 0 || rem_runq(th) == RUN_QUEUE_NULL)
			return;
		if (pset_idle_dispatch(pset, th))
			return;
		(void) run_queue_enqueue(&pset->runq, th, tail);
	}
}
#endif	/* NCPUS > 1 */

/*
 *	Whether `th', made ready on this processor, takes it from the thread
 *	that runs here: better, or as good as one whose slice is over -- which
 *	waited for the next tick to find it (#1027).  That one goes behind its
 *	equals then, and one that a better thread preempts before them.
 */
static __inline__ boolean_t
setrun_preempts(
	processor_t	processor,
	thread_t	th,
	ast_t		*ast_flags)
{
	int	pri = current_thread()->sched_pri;

	if (pri == th->sched_pri && !processor->first_quantum &&
	    processor->state == PROCESSOR_RUNNING) {
		*ast_flags = AST_QUANTUM;
		return TRUE;
	}
	return pri > th->sched_pri;
}

/*
 *	thread_setrun:
 *
 *	Make thread runnable; dispatch directly onto an idle processor
 *	if possible.  Else put on appropriate run queue (processor
 *	if bound, else processor set.  Caller must have lock on thread.
 *	This is always called at splsched.
 *	The tail parameter, if TRUE || TAIL_Q, indicates that the 
 *	thread should be placed at the tail of the runq. If 
 *	FALSE || HEAD_Q the thread will be placed at the head of the 
 *      appropriate runq.
 */
void
thread_setrun(
	register thread_t	th,
	boolean_t		may_preempt,
	boolean_t		tail)
{
	register processor_t	processor;
	register run_queue_t	rq;
	thread_t		cur_th;
	boolean_t		displaced = FALSE;	/* #1158: cur_th, locked, queued */
#if	NCPUS > 1
	register processor_set_t	pset;
#endif	/* NCPUS > 1 */
	/*
	 * #787: a preemption, not a quantum run out.  AST_QUANTUM made
	 * thread_dispatch() put the preempted thread at the tail of its
	 * queue and give an RR thread a new quantum; POSIX wants a preempted
	 * FIFO or RR thread at the head of its priority's list with what was
	 * left of its quantum, which is what AST_BLOCK gets it, as ast_taken()
	 * already does for a thread preempted in its first quantum.
	 */
	ast_t			ast_flags = AST_BLOCK;

	mp_disable_preemption();

	/*
	 * #559: this thread becomes runnable HERE, and the stamp is the start
	 * of its run-queue phase -- the stretch between "somebody woke me" and
	 * "a processor took me", which is invisible while it sits inside the
	 * column that means "waiting for the other end".
	 */
	SP_RUNNABLE(th);

	assert(! (th->state & TH_SWAPPED_OUT));

	/*
	 *	Update priority if needed.
	 */
	if (th->sched_stamp != sched_tick) {
		update_priority(th);
	}

	assert(th->runq == RUN_QUEUE_NULL);

#if MACH_RT
        if ((th->policy == POLICY_FIFO || th->policy == POLICY_RR) &&
			th->priority < BASEPRI_SYSTEM) {
		ast_flags |= AST_URGENT;
#if 0
		log_thread_action ((long)th, "thread_setrun");
#endif
	}
#endif /* MACH_RT */

#if	NCPUS > 1
	/*
	 *	Try to dispatch the thread directly onto an idle processor.
	 */
	if ((processor = th->bound_processor) == PROCESSOR_NULL) {
	    /*
	     *	Not bound, any processor in the processor set is ok.
	     */
	    pset = th->processor_set;
#if	S319_INSTRUMENT
	    s319[cpu_number()].setrun++;
#endif

	    /*
	     * #356 hand-off on block: the waker flagged that it is about to
	     * block.  #777: ipc/mach_msg.c sets the hint only where it knows --
	     * a combined send-and-receive whose receive will block (on the
	     * reply port the message carries, or on a queue empty at the
	     * send), or a send whose caller says it blocks next
	     * (MACH_SEND_HANDOFF) -- not on every send.  A synchronous RPC pair is
	     * inherently serial, so instead of shipping the wakee to a remote
	     * idle CPU (cold caches, wake-from-idle latency -- the measured
	     * 32-core pre-saturation collapse) queue it on THIS cpu's local
	     * runq: thread_select picks it up the moment the waker blocks, on
	     * the one CPU where its data is warm.  One-shot, and for the one
	     * thread ipc_mqueue_deliver() names, the receiver; any other wakeup
	     * on the way goes the ordinary way.  Always on x86-64; by -X or -P
	     * on i386.
	     *
	     * Same-task only on i386.  The fence was put up there, where a
	     * switch between tasks on one CPU reloads cr3 and throws the whole
	     * TLB away, and the split was measured cheaper.  On x86-64 the
	     * hand-off is cheaper across tasks too, with PCID and without
	     * (#446, measured on 29/10; x86_64/cpu/startup.c has the numbers),
	     * so there it reaches a thread of any task.
	     */
	    if (sched_rpc_handoff &&
		machine_info.avail_cpus >= real_ncpus) {
		register thread_t	self = current_thread();

		/* #370: self is THREAD_NULL on an early-AP that has not yet
		 * installed its current thread; nothing to hand off then. */
		if (self != THREAD_NULL && self->handoff_target == th) {
			self->handoff_target = THREAD_NULL;
			if (
#if	MACH_HOST
			    pset == current_processor()->processor_set
#else	/* MACH_HOST */
			    TRUE
#endif	/* MACH_HOST */
			    ) {
				boolean_t	same = self->task ==
						       th->task;

				if (same ||
				    sched_rpc_handoff == SCHED_RPC_HANDOFF_ANY_TASK) {
#if	S319_INSTRUMENT
					s319[cpu_number()].localhoff++;
#endif
					if (same)
						sched_handoff_count[cpu_number()].same_task++;
					else
						sched_handoff_count[cpu_number()].other_task++;
					(void) run_queue_enqueue(
						&current_processor()->runq, th, tail);
					/* #777: by name, for thread_handoff_undo() */
					self->handoff_wakee = th;
					mp_enable_preemption();
					return;
				}
				/* #446: another task's thread, kept out by the fence */
				sched_handoff_count[cpu_number()].other_task_fenced++;
			}
		}
	    }

#if	HW_FOOTPRINT
	    /*
	     *	But first check the last processor it ran on.
	     */
	    processor = th->last_processor;
	    if (processor->state == PROCESSOR_IDLE) {
		    simple_lock(&processor->lock);
		    simple_lock(&pset->idle_lock);
		    if ((processor->state == PROCESSOR_IDLE)
#if	MACH_HOST
			&& (processor->processor_set == pset)
#endif	/* MACH_HOST */
			) {
			    queue_remove(&pset->idle_queue, processor,
			        processor_t, processor_queue);
			    pset->idle_count--;
			    urmach_processor_dispatch(processor, th);
			    simple_unlock(&pset->idle_lock);
			    simple_unlock(&processor->lock);
#if	POWER_SAVE
			    machine_idle_wake(processor->slot_num);
#endif	/* POWER_SAVE */
			    mp_enable_preemption();
		            return;
		    }
		    simple_unlock(&pset->idle_lock);
		    simple_unlock(&processor->lock);
	    }
#endif	/* HW_FOOTPRINT */

	    if (pset->idle_count > 0 && pset_idle_dispatch(pset, th)) {
		mp_enable_preemption();
		return;
	    }
	    rq = &(pset->runq);

	    /*
	     * Preempt check
	     */
	    processor = current_processor();
	    if (may_preempt &&
#if	MACH_HOST
		(pset == processor->processor_set) &&
#endif	/* MACH_HOST */
		/* #370: an early-AP can enter thread_setrun before its current
		 * thread is installed -- a periodic tick or resched IPI slipping
		 * past the bring-up splhigh() in slave_machine_init.  Nothing is
		 * running to preempt and current_thread() is THREAD_NULL, so the
		 * old unconditional deref read NULL+0x58 (sched_pri): the cr2=0x58
		 * early-AP page fault caught on OMEGA E-cores (cpu 25).  Skip it. */
		current_thread() != THREAD_NULL &&
		setrun_preempts(processor, th, &ast_flags)) {

		    /*
		     * XXX if we have a non-empty local runq or are
		     * XXX running a bound thread, ought to check for
		     * XXX another cpu running lower-pri thread to preempt.
		     *
		     *	Turn off first_quantum to allow csw.
		     */
		if (processor->state == PROCESSOR_DISPATCHING) {
		    /*
		     * #787: a second wakeup while this processor dispatches
		     * takes next_thread's place only if it is better.  The
		     * swap was made whatever the two priorities, and the
		     * better thread waited behind the worse for up to a tick:
		     * on one processor, a wakeup of two sleepers, the better
		     * first, inverted them every time.  The NCPUS == 1 branch
		     * below, which no build compiles, always compared.
		     */
		    cur_th = urmach_processor_dispatched_thread(processor);
		    /*
		     * #1158: and only with cur_th's lock, tried and not waited
		     * for.  cur_th goes to a run queue below, and a null runq
		     * is its lock's (kern/thread.h): one that holds it may have
		     * just read it on none, as thread_depress_timeout()'s
		     * set_pri() did -- a depressed thread is the first a better
		     * one displaces -- and asserted that it still was.  Not
		     * taken, no swap: th goes to the queue, and this processor
		     * is told to look again once it runs cur_th.  Tried, as
		     * priority.c's tick tries a thread's (#317), because a
		     * thread lock waited for on top of th's could wait for one
		     * that waits for th's.
		     */
		    if (cur_th->sched_pri > th->sched_pri) {
			if (simple_lock_try(&cur_th->lock)) {
			    processor->next_thread = th;
			    th = cur_th;
			    displaced = TRUE;
			} else {
			    processor->first_quantum = FALSE;
			    ast_on(cpu_number(), ast_flags);
			}
		    }
		} else {
		    processor->first_quantum = FALSE;
		    ast_on(cpu_number(), ast_flags);
		}
	    }

	    /*
	     * #615: the thread displaced from next_thread just above may be
	     * bound -- the bound branch below hands a bound thread to its idle
	     * processor exactly so -- and the set's queue is where any
	     * processor may take it.  Under TCG at 1.4 GHz a worker bound to
	     * processor 0 was taken by processor 1, 2 or 3 in about one boot
	     * in three.  It goes back to its own processor's queue: this one,
	     * whose next_thread it was.
	     */
	    if (th->bound_processor != PROCESSOR_NULL)
		rq = &th->bound_processor->runq;
#if	S319_INSTRUMENT
	    if (rq == &pset->runq)
		s319[cpu_number()].psetenq++;
#endif
	    (void)run_queue_enqueue(rq, th, tail);
	    if (rq == &pset->runq)
		pset_second_look(pset, th, tail);	/* #1026 */
	    if (displaced)
		thread_unlock(th);	/* #1158: cur_th's, taken to queue it */
	}
	else {
	    /*
	     *	Bound, can only run on bound processor.  Have to lock
	     *  processor here because it may not be the current one.
	     */
	    if (processor->state == PROCESSOR_IDLE) {
		simple_lock(&processor->lock);
		pset = processor->processor_set;
		simple_lock(&pset->idle_lock);
		if (processor->state == PROCESSOR_IDLE) {
		    queue_remove(&pset->idle_queue, processor,
			processor_t, processor_queue);
		    pset->idle_count--;
		    urmach_processor_dispatch(processor, th);
		    simple_unlock(&pset->idle_lock);
		    simple_unlock(&processor->lock);
#if	POWER_SAVE
		    machine_idle_wake(processor->slot_num);
#endif	/* POWER_SAVE */
		    mp_enable_preemption();
		    return;
		}
		simple_unlock(&pset->idle_lock);
		simple_unlock(&processor->lock);
	    }

	    /*
	     * Cause ast on processor if processor is on line and the bound
	     * thread outranks what runs there: by its priority, or, its
	     * queue having been empty, by its binding -- bound threads have
	     * implicit priority over non-bound threads.  #787: only the
	     * second was asked, so a bound thread better than the running
	     * one, queued behind others, waited for that processor's next
	     * tick.  An idle thread is bound and the worst of all, so an
	     * idle processor caught in the window between the 'if' above and
	     * here is sent the AST too; its handler looks at the idle thread
	     * (#748), and the idle loop finds the queue.
	     */
	    rq = &(processor->runq);
	    if (processor == current_processor()) {
		/* #370: same early-AP guard as the unbound path -- no current
		 * thread means nothing to preempt (bound-thread case). */
		if (current_thread() != THREAD_NULL &&
		    (setrun_preempts(processor, th, &ast_flags) ||
		     current_thread()->bound_processor == PROCESSOR_NULL)) {
		    if (processor->state == PROCESSOR_DISPATCHING) {
			/* #787: as in the unbound branch, only if better */
			cur_th = urmach_processor_dispatched_thread(processor);
			/* #1158: and with cur_th's lock, as there */
			if (cur_th->sched_pri > th->sched_pri) {
			    if (simple_lock_try(&cur_th->lock)) {
				processor->next_thread = th;
				th = cur_th;
				displaced = TRUE;
			    } else {
				processor->first_quantum = FALSE;
				ast_on(cpu_number(), ast_flags);
			    }
			}
		    } else {
			processor->first_quantum = FALSE;
			ast_on(cpu_number(), ast_flags);
		    }
		}
		(void)run_queue_enqueue(rq, th, tail);
		if (displaced)
		    thread_unlock(th);	/* #1158: cur_th's, taken to queue it */

	    } else {
		boolean_t	was_empty = (run_queue_enqueue(rq, th, tail) == 0);
		thread_t	active;

		/*
		 * #1026: th on the queue, then the look at what runs there.
		 * That processor may have found its queue empty before, and be
		 * on its way to its idle thread: either the idle thread is seen
		 * here, and it is sent the AST, or it sees th when it looks
		 * again before it waits, as in pset_second_look().
		 */
		smp_mb();
		if (processor->state != PROCESSOR_OFF_LINE &&
		    (active = cpu_data[processor->slot_num].active_thread)
							!= THREAD_NULL &&
		    ((was_empty && active->bound_processor != processor) ||
		     active->sched_pri > th->sched_pri ||
		     (active->sched_pri == th->sched_pri &&
		      !processor->first_quantum))) {	/* #1027 */
#if 0
		    /*
		     * Using ast_on() for another processor is illegal.
		     * We could pass some flags to cause_ast_check()
		     * to have it send more information about the ASTs we
		     * want to raise and let it handle it...
		     */
		    ast_on(processor->slot_num, ast_flags);
#endif
		    cause_ast_check(processor);
		}
	    }
	}
#else	/* NCPUS > 1 */
	/*
	 *	XXX should replace queue with a boolean in this case.
	 */
	if (default_pset.idle_count > 0) {
	    processor = (processor_t) queue_first(&default_pset.idle_queue);
	    assert(processor == current_processor());
	    queue_remove(&default_pset.idle_queue, processor,
		processor_t, processor_queue);
	    default_pset.idle_count--;
	    urmach_processor_dispatch(processor, th);
	    return;
	}

	rq = &(default_pset.runq);
	if (may_preempt) {
	    /*
	     * Preempt check
	     */
	    processor = current_processor();
	    if (processor->state == PROCESSOR_DISPATCHING) {
		/*
		 *	A second thread is to be awaken while dispatching
		 */
		if (processor->next_thread->sched_pri > th->sched_pri) {
		    cur_th = processor->next_thread;
		    processor->next_thread = th;
		    th = cur_th;
		}
	    } else if (setrun_preempts(processor, th, &ast_flags)) {
		/*
		 *	Turn off first_quantum to allow context switch.
		 */
		current_processor()->first_quantum = FALSE;
		ast_on(cpu_number(), ast_flags);
	    }
	}
	(void) run_queue_enqueue(rq, th, tail);
#endif	/* NCPUS > 1 */
	mp_enable_preemption();
}

/*
 *	run_queue_requeue:
 *
 *	Gives a thread, which is locked, its new priority, and the place that
 *	goes with it in the run queue it is on, if it is on one.
 *
 *	In one hold of the queue's lock, and with the count as it was, which the
 *	idle loop reads without the lock (#1026).  The thread was taken off the
 *	queue and put on it again, and a processor that looked in between, with
 *	nothing else to run, found the queue empty and went to wait: nobody was
 *	to tell it that the thread was back.
 */
static void
run_queue_requeue(
	thread_t	th,
	int		pri)
{
	run_queue_t	rq = th->runq;

	if (pri < 0 || pri > MINPRI)
		panic("run_queue_requeue: bad pri (%d)\n", pri);
	if (rq != RUN_QUEUE_NULL) {
		simple_lock(&rq->lock);
		if (th->runq == rq) {
			run_queue_unlink(rq, th);
			th->sched_pri = pri;
			run_queue_link(rq, th, TAIL_Q);
#if	DEBUG
			checkrq(rq, "run_queue_requeue: after moving thread");
#endif	/* DEBUG */
			simple_unlock(&rq->lock);
			return;
		}
		simple_unlock(&rq->lock);	/* a processor took it */
	}
	assert(th->runq == RUN_QUEUE_NULL);
	th->sched_pri = pri;
}

/*
 *	set_pri:
 *
 *	Set the priority of the specified thread to the specified
 *	priority.  This may cause the thread to change queues.
 *
 *	The thread *must* be locked by the caller.
 */

void
set_pri(
	thread_t	th,
	int		pri,
	boolean_t	resched)
{
	register struct run_queue	*rq;

	if (!resched) {
	    run_queue_requeue(th, pri);
	    return;
	}
	rq = rem_runq(th);
	assert(th->runq == RUN_QUEUE_NULL);
	th->sched_pri = pri;
	if (rq != RUN_QUEUE_NULL)
	    thread_setrun(th, TRUE, TAIL_Q);
}

/*
 *	rem_runq:
 *
 *	Remove a thread from its run queue.
 *	The run queue that the process was on is returned
 *	(or RUN_QUEUE_NULL if not on a run queue).  Thread *must* be locked
 *	before calling this routine.  Unusual locking protocol on runq
 *	field in thread structure makes this code interesting; see thread.h.
 */

run_queue_t
rem_runq(
	thread_t	th)
{
	register struct run_queue	*rq;

	rq = th->runq;
	/*
	 *	If rq is RUN_QUEUE_NULL, the thread will stay out of the
	 *	run_queues because the caller locked the thread.  Otherwise
	 *	the thread is on a runq, but could leave.
	 */
	if (rq != RUN_QUEUE_NULL) {
#if DEBUG
		thread_t	t;
		int		whichq;
#endif
		simple_lock(&rq->lock);
#if	DEBUG
		checkrq(rq, "rem_runq: at entry");
#endif	/* DEBUG */
		if (rq == th->runq) {
			/*
			 *	Thread is in a runq and we have a lock on
			 *	that runq.
			 */
#if	DEBUG
			checkrq(rq, "rem_runq: before removing thread");
			thread_check(th, rq);
#endif	/* DEBUG */
			run_queue_unlink(rq, th);
			rq->count--;
#if	DEBUG
			/* find in which queue the thread was */
			for (t = (thread_t) th->links.next;
			     (queue_head_t *) t < &rq->runq[0] ||
			     (queue_head_t *) t > &rq->runq[MINPRI];
			     t = (thread_t) t->links.next);
			whichq = ((queue_head_t *) t) - &rq->runq[0];
			if (whichq != th->sched_pri) {
				panic("rem_runq: whichq %d != sched_pri %d\n",
				      whichq, th->sched_pri);
			}
			checkrq(rq, "rem_runq: after removing thread");
#endif	/* DEBUG */
			simple_unlock(&rq->lock);
		}
		else {
			/*
			 *	The thread left the runq before we could
			 * 	lock the runq.  It is not on a runq now, and
			 *	can't move again because this routine's
			 *	caller locked the thread.
			 */
			assert(th->runq == RUN_QUEUE_NULL);
			simple_unlock(&rq->lock);
			rq = RUN_QUEUE_NULL;
		}
	}

	return(rq);
}

#if	NCPUS > 1
/*
 *	choose_thread:
 *
 *	Choose a thread to execute.  The thread chosen is removed
 *	from its run queue.  Note that this requires only that the runq
 *	lock be held.
 *
 *	Strategy:
 *		Check processor runq first; if anything found, run it.
 *		Else check pset runq; if nothing found, return idle thread.
 *
 *	Second line of strategy is implemented by choose_pset_thread.
 *	This is only called on processor startup and when thread_block
 *	thinks there's something in the processor runq.
 */

thread_t
choose_thread(
	processor_t		myprocessor)
{
	thread_t		th;
	register queue_t	q;
	register run_queue_t	runq;
	processor_set_t		pset;

	runq = &myprocessor->runq;
	pset = myprocessor->processor_set;

	simple_lock(&runq->lock);
	if (runq->count > 0 && runq->low <= pset->runq.low) {
		q = runq->runq + runq->low;
		/*
		 * ⚠️ Outside MACH_ASSERT (#485).  The queue is not empty
		 * because runq->count and the bitmap say a thread sits at
		 * runq->low -- and if those disagree with the queue, q->next
		 * is the queue HEAD, cast to thread_t, and the next line
		 * writes through it.  A run-queue inconsistency becomes a wild
		 * write inside the scheduler.
		 *
		 * That is not an invariant a build may take on trust: it costs
		 * one comparison, on a path that has already taken the lock
		 * and loaded the pointer, and what it buys is that a corrupt
		 * structure stops here instead of spreading.  Same category as
		 * the free-list range check in REMOVE_FROM_ZONE.
		 */
		if (!queue_empty(q)) {
			th = (thread_t)q->next;
			((queue_entry_t)th)->next->prev = q;
			q->next = ((queue_entry_t)th)->next;
			th->runq = RUN_QUEUE_NULL;
			runq->count--;
			if (th->whichq == DEPRESSPRI)
			    runq->depress_count--;
			if (queue_empty(q)) {
				clrbit(runq->low, runq->bitmap);
				runq->low = ffsbit(runq->bitmap);
			}
			simple_unlock(&runq->lock);
			return(th);
		}
		panic("choose_thread");
		/*NOTREACHED*/
	}
	simple_unlock(&runq->lock);
	simple_lock(&pset->runq.lock);
	return(choose_pset_thread(myprocessor, pset));
}
#endif	/*NCPUS > 1*/

/*
 *	choose_pset_thread:  choose a thread from processor_set runq or
 *		set processor idle and choose its idle thread.
 *
 *	Caller must be at splsched and have a lock on the runq.  This
 *	lock is released by this routine.  myprocessor is always the current
 *	processor, and pset must be its processor set.
 *	This routine chooses and removes a thread from the runq if there
 *	is one (and returns it), else it sets the processor idle and
 *	returns its idle thread.
 */

thread_t
choose_pset_thread(
	register processor_t	myprocessor,
	processor_set_t		pset)
{
	register run_queue_t	runq;
	register thread_t	th;
	register queue_t	q;

	runq = &pset->runq;
	if (runq->count > 0) {
		q = runq->runq + runq->low;
		/*
		 * ⚠️ Outside MACH_ASSERT (#485).  The queue is not empty
		 * because runq->count and the bitmap say a thread sits at
		 * runq->low -- and if those disagree with the queue, q->next
		 * is the queue HEAD, cast to thread_t, and the next line
		 * writes through it.  A run-queue inconsistency becomes a wild
		 * write inside the scheduler.
		 *
		 * That is not an invariant a build may take on trust: it costs
		 * one comparison, on a path that has already taken the lock
		 * and loaded the pointer, and what it buys is that a corrupt
		 * structure stops here instead of spreading.  Same category as
		 * the free-list range check in REMOVE_FROM_ZONE.
		 */
		if (!queue_empty(q)) {
			th = (thread_t)q->next;
			((queue_entry_t)th)->next->prev = q;
			q->next = ((queue_entry_t)th)->next;
			th->runq = RUN_QUEUE_NULL;
			runq->count--;
			if (th->whichq == DEPRESSPRI)
			    runq->depress_count--;
			if (queue_empty(q)) {
				clrbit(runq->low, runq->bitmap);
				runq->low = ffsbit(runq->bitmap);
			}
			simple_unlock(&runq->lock);
			return(th);
		}
		panic("choose_pset_thread");
		/*NOTREACHED*/
	}
	simple_unlock(&runq->lock);

	/*
	 *	Nothing is runnable, so set this processor idle if it
	 *	was running.  If it was in an assignment or shutdown,
	 *	leave it alone.  Return its idle thread.
	 */
	simple_lock(&pset->idle_lock);
	if (myprocessor->state == PROCESSOR_RUNNING) {
	    myprocessor->state = PROCESSOR_IDLE;
	    /*
	     *	XXX Until it goes away, put master on end of queue, others
	     *	XXX on front so master gets used last.
	     */
	    if (myprocessor == master_processor) {
		queue_enter(&(pset->idle_queue), myprocessor,
			processor_t, processor_queue);
	    }
	    else {
		queue_enter_first(&(pset->idle_queue), myprocessor,
			processor_t, processor_queue);
	    }

	    pset->idle_count++;
	}
	simple_unlock(&pset->idle_lock);
	return(myprocessor->idle_thread);

#undef	pset
}

/*
 *	no_dispatch_count counts number of times processors go non-idle
 *	without being dispatched.  This should be very rare.
 */
int	no_dispatch_count = 0;

/*
 *	This is the idle thread, which just looks for other threads
 *	to execute.
 */

#if	FAST_IDLE
counter(mach_counter_t	c_idle_thread_loop_calls = 0;)
counter(mach_counter_t	c_idle_thread_fast = 0;)
counter(mach_counter_t	c_idle_thread_fast_thd_exits = 0;)
counter(mach_counter_t	c_idle_thread_fast_thd_state_exits = 0;)
counter(mach_counter_t	c_idle_thread_fast_def_runq = 0;)
counter(mach_counter_t	c_idle_thread_fast_myproc_runq = 0;)
counter(mach_counter_t	c_idle_thread_fast_proc_running = 0;)
counter(mach_counter_t	c_idle_thread_fast_proc_dispatch = 0;)
counter(mach_counter_t	c_idle_thread_fast_proc_idle = 0;)
counter(mach_counter_t	c_idle_thread_fast_proc_assign = 0;)
counter(mach_counter_t	c_idle_thread_fast_proc_shutdown = 0;)
#endif	/* FAST_IDLE */

#if	FAST_IDLE
void
idle_thread_continue(void)
{
	(void) idle_thread_loop(REAL_IDLE_THREAD);
	panic("idle_thread_continue:  real idle loop returned!");
}
#endif	/* FAST_IDLE */


#if	FAST_IDLE
/*
 *	When doing a fast idle (idle_thread_type == FAKE_IDLE_THREAD),
 *	return an indication to the caller whether further fast_idle
 *	activity is permitted on this thread's trip through the
 *	scheduler.  Non-zero means further fast_idle is permitted,
 *	zero means that the caller should immediately fall back to
 *	the deafult idle behavior.
 */
int
idle_thread_loop(int idle_thread_type)
#else	/* FAST_IDLE */
#define	IDLE_WAIT_SPL(s)	MACHINE_IDLE_SPL

void
idle_thread_continue(void)
#endif	/* FAST_IDLE */
{
	register processor_t myprocessor;
	register volatile thread_t *threadp;
	register volatile int *gcount;
#if	NCPUS > 1
	register volatile int *lcount;
#endif	/*NCPUS > 1*/
	register thread_t new_thread;
	register int state;
	int	mycpu;
	spl_t	s;
	register unsigned int idle_passes = 0;	/* #319 gcount sampling */
#if	FAST_IDLE
	register volatile int *thread_statep;
	register volatile int *depress_countp;
#if	NCPUS > 1
	register volatile int *depress2_countp;
#endif	/* NCPUS > 1 */
#endif	/* FAST_IDLE */
	extern spl_t    curr_ipl[];
	thread_t	idle_self = current_thread();

	mycpu = cpu_number();
	myprocessor = current_processor();
	threadp = (volatile thread_t *) &myprocessor->next_thread;
#if	NCPUS > 1
	lcount = (volatile int *) &myprocessor->runq.count;
#endif	/*NCPUS > 1*/
#if	FAST_IDLE
	thread_statep = (volatile int *) &(current_thread()->state);
	counter(++c_idle_thread_loop_calls);
	counter(idle_thread_type==FAKE_IDLE_THREAD ? ++c_idle_thread_fast : 0);
#if	NCPUS > 1
	depress2_countp = (volatile int *) &myprocessor->runq.depress_count;
#endif	/* NCPUS > 1 */
#endif	/* FAST_IDLE */

	while (TRUE) {
#if 0
		if (curr_ipl[cpu_number()])
			panic ("Idle thread at spl > 0?");
#endif
		/*
		 * #331 step 2: an idle CPU holds no RCU read reference, so
		 * report a quiescent state each pass -- lets grace periods
		 * finish promptly on idle CPUs without relying solely on the
		 * clock tick.
		 */
		urmach_rcu_quiescent_state();

		/*
		 * 🔴 NOT THE CALLBACKS (#1114).  This loop handed back what a
		 * grace period had released (#566), as thread context on every
		 * processor.  But a callback that frees memory can wait for a
		 * lock, and an idle thread cannot wait: dma_slot_retired()'s
		 * kfree() went to kmem_free() and a mutex another processor held,
		 * and the idle thread panicked.  The drain thread runs every
		 * callback (#608), within a tick of its grace period, and it
		 * can wait.
		 */

		/*
		 * And whatever the console has queued and nobody has handed to
		 * the port yet (#567).  Here for the same reason: an idle
		 * processor is exactly when there is time, and this never
		 * waits for the transmitter -- what will not fit right now
		 * stays in the ring for the next pass.
		 */
		cndrain();

#ifdef	MARK_CPU_IDLE
		MARK_CPU_IDLE(mycpu);
#endif	/* MARK_CPU_IDLE */

#if	MACH_HOST
		gcount = (volatile int *)
				&myprocessor->processor_set->runq.count;
#if	FAST_IDLE
		depress_countp = (volatile int *)
			&myprocessor->processor_set->runq.depress_count;
#endif	/* FAST_IDLE */
#else	/* MACH_HOST */
		gcount = (volatile int *) &default_pset.runq.count;
#if	FAST_IDLE
		depress_countp = (volatile int *)
			&default_pset.runq.depress_count;
#endif	/* FAST_IDLE */
#endif	/* MACH_HOST */


/*
 *	This cpu will be dispatched (by thread_setrun) by setting next_thread
 *	to the value of the thread to run next.  Also check runq counts.
 */
		/*
		 * #331 step 2: this CPU is about to wait for work -- mark it
		 * quiescent for QSBR for the whole idle span (cleared once it
		 * gets a thread to run below).
		 */
		urmach_rcu_idle_enter();

		s = splsched();
		machine_idle_found_level(s);	/* #526: see below */
		while ((*threadp == (volatile thread_t)THREAD_NULL) &&
#if	FAST_IDLE
		       (idle_thread_type == REAL_IDLE_THREAD ||
			*thread_statep & TH_WAIT)
		       && (*gcount <= *depress_countp)
#if	NCPUS > 1
		       && (*lcount <= *depress2_countp)
#endif	/* NCPUS > 1 */
#else	/* FAST_IDLE */
		       /*
		        * #319: sample the SHARED pset->runq.count only every
		        * 64th pass.  N idle CPUs spinning full speed on that
		        * one global line invalidation-storm every runq write
		        * by the busy CPUs (measured on 32-core bare metal:
		        * pset lock acquire avg 842 cyc with ~24 idle pollers
		        * vs 445 with none).  next_thread/local runq stay
		        * full-rate, so idle-dispatch latency is untouched;
		        * only the rare enqueue-to-global-while-idle race
		        * waits up to ~64 passes (a few microseconds).
		        */
		       ((idle_passes++ & 63) != 0 || *gcount == 0)
#if	NCPUS > 1
		       && (*lcount == 0)
#endif	/*NCPUS > 1*/
#endif	/* FAST_IDLE */
		       ) {

			/* check for ASTs while we wait */

			if (need_ast[mycpu] &~ AST_SCHEDULING) {
				/* don't allow scheduling ASTs */
				need_ast[mycpu] &= ~AST_SCHEDULING;
				ast_taken(FALSE, AST_ALL, IDLE_WAIT_SPL(s)
#if	FAST_IDLE
					  ,idle_thread_type
#endif	/* FAST_IDLE */
					  );
				/* back at spllo */
			}
			else
				/*
				 * 🔴 Zero, not `s' (#526).  `s' is whatever
				 * level this processor had when the loop looked,
				 * and restoring it is right for every thread but
				 * this one: the idle thread holds nothing, and a
				 * raised level it found and put back was held for
				 * ever -- each pass sampled it again and restored
				 * it again.  At SPLHI that defers the processor's
				 * own tick; on the master, timeout_tick() then
				 * never ran and every timed wait in the machine
				 * slept.  Seen as `s' = 14 in this frame on a
				 * wedged kernel, and 0 on the other processors.
				 * The level found is said by
				 * machine_idle_found_level(), not mended in
				 * silence.  (This was also the intent of the
				 * `Idle thread at spl > 0?' check above, which
				 * was never compiled.)
				 */
				splx(IDLE_WAIT_SPL(s));

			/* #319: spin-wait hint (rep;nop) -- eases the memory
			 * pipeline and the SMT sibling while idle-polling. */
			__asm__ volatile("pause");

			/*
			 * machine_idle is a machine dependent function,
			 * to conserve power.
			 */
#if	POWER_SAVE
			machine_idle(mycpu);
#endif /* POWER_SAVE */
			s = splsched();
			machine_idle_found_level(s);	/* #526 */
		}

		/* #331 step 2: leaving idle -- about to run a real thread. */
		urmach_rcu_idle_exit();

#if	POWER_SAVE
		/* #357: idle stint over -- reset the HLT grace window. */
		machine_idle_exit(mycpu);
#endif	/* POWER_SAVE */

#ifdef	MARK_CPU_ACTIVE
		splx(s);
		MARK_CPU_ACTIVE(mycpu);
		s = splsched();
#endif	/* MARK_CPU_ACTIVE */

		/*
		 *	This is not a switch statement to avoid the
		 *	bounds checking code in the common case.
		 *	The PROCESSOR_IDLE branch may re-loop here if state
		 *	changes under us.
		 */
	    for (;;) {
		state = myprocessor->state;
		if (state == PROCESSOR_DISPATCHING) {
			/*
			 *	Commmon case -- cpu dispatched.
			 *	#799: state first, as it was written last.
			 */
			new_thread =
			    urmach_processor_dispatched_thread(myprocessor);
			*threadp = (volatile thread_t) THREAD_NULL;
			myprocessor->state = PROCESSOR_RUNNING;
			/*
			 *	The new thread's slice, from the switch.
			 */
			myprocessor->slice_fresh = TRUE;
			myprocessor->first_quantum = TRUE;
#if	FAST_IDLE
			if (idle_thread_type == FAKE_IDLE_THREAD) {
				if (new_thread == current_thread())
					panic("new_thread 0x%x !FAKE",
					      new_thread);
				counter(++c_idle_thread_fast_proc_dispatch);
				return 1;
			}
#endif	/* FAST_IDLE */
			counter(c_idle_thread_handoff++);
	
			ETAP_SET_REASON(idle_self, BLOCKED_ON_IDLE_DONE);
			thread_run(NOT_AT_SAFE_POINT, new_thread, 0);
		}
#if	FAST_IDLE
		else if (state == PROCESSOR_RUNNING) {
			/*
			 *	We have something to run.  Return to
			 *	caller to sort this out.
			 */
			if (idle_thread_type != FAKE_IDLE_THREAD)
				panic("idle_thread_loop:  RUNNING but FAKE");

			counter(++c_idle_thread_fast_proc_running);
			counter((*thread_statep & TH_WAIT) ? 0 :
				++c_idle_thread_fast_thd_state_exits);
			counter((*threadp != (volatile thread_t)THREAD_NULL) ?
				++c_idle_thread_fast_thd_exits : 0);
			counter((*gcount > *depress_countp) ?
				++c_idle_thread_fast_def_runq : 0);
#if	NCPUS > 1
			counter((*lcount > *depress2_countp) ?
				++c_idle_thread_fast_myproc_runq : 0);
#endif	/* NCPUS > 1 */
			return 1;
		}
#endif	/* FAST_IDLE */
		else if (state == PROCESSOR_IDLE) {
			register processor_set_t pset;

			pset = myprocessor->processor_set;
			simple_lock(&pset->idle_lock);
			if (myprocessor->state != PROCESSOR_IDLE) {
				/*
				 *	Something happened, try again.
				 */
				simple_unlock(&pset->idle_lock);
				continue;
			}
			/*
			 *	Processor was not dispatched (Rare).
			 *	Set it running again.
			 */
			no_dispatch_count++;
			pset->idle_count--;
			queue_remove(&pset->idle_queue, myprocessor,
				processor_t, processor_queue);
			myprocessor->state = PROCESSOR_RUNNING;
			simple_unlock(&pset->idle_lock);
			counter(c_idle_thread_block++);
#if	FAST_IDLE
			if (idle_thread_type == FAKE_IDLE_THREAD) {
				counter(++c_idle_thread_fast_proc_idle);
				/*
				 *	Rare case:  out of pure paranoia,
				 *	fall back to non-fast idle.
				 */
				return 0;
			}
#endif	/* FAST_IDLE */

			ETAP_SET_REASON(idle_self, BLOCKED_ON_IDLE_DONE);
			thread_block();
		}
		else if ((state == PROCESSOR_ASSIGN) ||
			 (state == PROCESSOR_SHUTDOWN)) {
			/*
			 *	Changing processor sets, or going off-line.
			 *	Release next_thread if there is one.  Actual
			 *	thread to run in on a runq.
			 */
			if ((new_thread = (thread_t)*threadp)!= THREAD_NULL) {
				*threadp = (volatile thread_t) THREAD_NULL;
				/* #1158: queued under its own lock */
				thread_lock(new_thread);
				thread_setrun(new_thread, FALSE, TAIL_Q);
				thread_unlock(new_thread);
			}

#if	FAST_IDLE
			if (idle_thread_type == FAKE_IDLE_THREAD) {
				counter(state == PROCESSOR_ASSIGN ?
					++c_idle_thread_fast_proc_assign : 0);
				counter(state == PROCESSOR_SHUTDOWN ?
					++c_idle_thread_fast_proc_shutdown : 0);
				/*
				 *	These cases are a little strange.
				 *	Make sure that the next attempt
				 *	to reschedule uses a real idle
				 *	thread, and doesn't allow fast idle.
				 */
				return 0;
			}
#endif	/* FAST_IDLE */
			counter(c_idle_thread_block++);

			ETAP_SET_REASON(idle_self, BLOCKED_ON_IDLE_DONE);
			thread_block();
		}
		else {
			printf(" Bad processor state %d (Cpu %d)\n",
				cpu_state(mycpu), mycpu);
			panic("idle_thread");
		}
		break;	/* unreachable, all branches above return or panic */
	    } /* end for(;;) retry */

		/*
		 * #526: back from a thread_run() or thread_block(), at the
		 * level of whoever handed this processor back.  Zero, for the
		 * reason given at the wait above: `s' was
		 * sampled before the hand-off, and a raised value carried across
		 * it was put back afterwards.
		 */
		splx(IDLE_WAIT_SPL(s));
	}
}

void
idle_thread(void)
{
	register thread_t	self = current_thread();
	spl_t			s;

	stack_privilege(self);
	thread_swappable(current_thread(), FALSE);

	s = splsched();
	self->priority = IDLEPRI;
	self->sched_pri = IDLEPRI;
	self->policy = POLICY_RR;

	/*
	 *	Set the idle flag to indicate that this is an idle thread,
	 *	enter ourselves in the idle array, and thread_block() to get
	 *	out of the run queues (and set the processor idle when we
	 *	run next time).
	 */
	thread_lock(self);
	self->state |= TH_IDLE;
	current_processor()->idle_thread = self;
	thread_unlock(self);
	splx(s);

	counter(c_idle_thread_block++);
	thread_block();
	idle_thread_continue();
	/*NOTREACHED*/

	panic("idle_thread_continue!");
}

/*
 *	sched_thread: scheduler thread.
 *
 *	This thread handles periodic calculations in the scheduler that
 *	we don't want to do at interrupt level.  This allows us to
 *	avoid blocking 
 */
void
sched_thread(void)
{
    sched_thread_id = current_thread();
    thread_swappable(current_thread(), FALSE);

    /*
     * #486: arm the simple-lock census here rather than in the boot path.  By
     * the time this thread exists every processor is up and its %gs carries a
     * real CPU_DATA descriptor, which is what cpu_number() reads -- and the
     * census hooks sit on every simple lock in the kernel, including ones
     * taken long before that is true.  What is lost is the boot, which is not
     * what the question is about; a release that crosses the arming point is
     * counted as an underflow and reported rather than hidden.
     */
    uslock_census_arm();

    /*
     *	Sleep on event NO_EVENT, recompute_priorities() will awaken
     *	us by calling clear_wait().
     */
#if	MACH_ASSERT
    if (watchacts & WA_BOOT)
		printf("sched_thread RUNNING\n");
#endif	/* MACH_ASSERT */

    assert_wait((event_t) 0, FALSE);
    counter(c_sched_thread_block++);
    thread_block();

    while (TRUE) {
	(void) compute_mach_factor();
#if	TASK_SWAPPER
	if (task_swap_on)
		compute_vm_averages();
#endif	/* TASKS_SWAPPER */

#if	S319_INSTRUMENT
	/* #319 TEMP: report runq-lock contention every ~5s, process context. */
	{
		static unsigned int	s319_beats;

		if (++s319_beats >= 5) {
			s319_beats = 0;
			s319_dump();
		}
	}
#endif

#if	USLOCK_CENSUS
	/*
	 * #486: same cadence and the same reason as #319 above -- process
	 * context, because printing from the interrupt level this measures is
	 * what wedged the 32-CPU bring-up.
	 */
	{
		static unsigned int	uslock_beats;

		if (++uslock_beats >= 5) {
			uslock_beats = 0;
			uslock_census_report();
		}
	}
#endif

	/*
	 *	Check for stuck threads.  This can't be done off of
	 *	the callout queue because it requires operations that
	 *	can't be used from interrupt level.
	 */
	if (sched_tick & 1)
	    	do_thread_scan();

	assert_wait((event_t) 0, FALSE);
	counter(c_sched_thread_block++);
	thread_block();
    }
    /*NOTREACHED*/
}

/*
 *	do_thread_scan: scan for stuck threads.  A thread is stuck if
 *	it is runnable but its priority is so low that it has not
 *	run for several seconds.  Its priority should be higher, but
 *	won't be until it runs and calls update_priority.  The scanner
 *	finds these threads and does the updates.
 *
 *	Scanner runs in two passes.  Pass one takes the stuck threads off
 *	their run queue, on a list of its own; pass two puts each back with
 *	thread_setrun(), which brings its priority up to date first.  The run
 *	queue lock is required for the first and cannot be held during the
 *	second.  A thread on neither queue runs nowhere, so it cannot end
 *	while it is on the list, and no reference is needed.
 *
 *	NOTHING HERE SLEEPS (#1189).  Whoever holds a mutex may be one of the
 *	threads stuck: waiting for it would leave it stuck, and everyone who
 *	waits for that mutex with it.  So the list of the sets is read under
 *	its simple lock, not under all_psets_lock.
 */

/*
 *	do_runq_scan is the guts of pass 1: it moves the stuck threads of a
 *	run queue to the list.  At splsched.
 */
static void
do_runq_scan(
	run_queue_t	runq,
	queue_t		stuck)
{
	queue_t		q;
	thread_t	thread, next;
	int		pri;

	simple_lock(&runq->lock);
	for (pri = runq->low; pri <= MINPRI && runq->count > 0; pri++) {
		q = runq->runq + pri;
		for (thread = (thread_t) queue_first(q);
		     !queue_end(q, (queue_entry_t) thread); thread = next) {
			next = (thread_t) queue_next(&thread->links);
			if ((thread->state & (TH_WAIT|TH_SUSP)) != 0 ||
			    sched_tick - thread->sched_stamp <= 1)
				continue;
			remqueue(q, (queue_entry_t) thread);
			runq->count--;
			if (pri == DEPRESSPRI)
				runq->depress_count--;
			thread->runq = RUN_QUEUE_NULL;
			enqueue_tail(stuck, (queue_entry_t) thread);
		}
		if (queue_empty(q))
			clrbit(pri, runq->bitmap);
	}
	runq->low = ffsbit(runq->bitmap);
	simple_unlock(&runq->lock);
}

void
do_thread_scan(void)
{
	queue_head_t	stuck;
	thread_t	thread;
	processor_set_t	pset;
	spl_t		s;
#if	NCPUS > 1
	int		i;
#endif	/* NCPUS > 1 */

	queue_init(&stuck);

	s = splsched();
	simple_lock(&all_psets_list_lock);
	queue_iterate(&all_psets, pset, processor_set_t, all_psets)
		do_runq_scan(&pset->runq, &stuck);
	simple_unlock(&all_psets_list_lock);
#if	NCPUS > 1
	for (i = 0; i < NCPUS; i++)
		if (cpu_to_processor(i)->runq.count > 0)
			do_runq_scan(&cpu_to_processor(i)->runq, &stuck);
#endif	/* NCPUS > 1 */
	splx(s);

	while (!queue_empty(&stuck)) {
		thread = (thread_t) dequeue_head(&stuck);
		s = splsched();
		thread_lock(thread);
		thread_setrun(thread, TRUE, TAIL_Q);
		thread_unlock(thread);
		splx(s);
	}
}
		
/*
 *	Just in case someone doesn't use the macro
 */
#undef	thread_wakeup
void
thread_wakeup(
	event_t		x);

void
thread_wakeup(
	event_t		x)
{
	thread_wakeup_with_result(x, THREAD_AWAKENED);
}

void
dump_processor_set(
	processor_set_t	ps)
{
    printf("processor_set: %p\n",ps);
    printf("idle_queue: %p %p, idle_count:      0x%x\n",
	ps->idle_queue.next,ps->idle_queue.prev,ps->idle_count);
    printf("processors: %p %p, processor_count: 0x%x, empty: %x\n",
	ps->processors.next,ps->processors.prev,ps->processor_count,ps->empty);
    printf("tasks:      %p %p, task_count:      0x%x\n",
	ps->tasks.next,ps->tasks.prev,ps->task_count);
    printf("threads:    %p %p, thread_count:    0x%x\n",
	ps->threads.next,ps->threads.prev,ps->thread_count);
    printf("ref_count: 0x%x, all_psets: %p %p, active: %x\n",
	ps->ref_count, ps->all_psets.next,ps->all_psets.prev,ps->active);
    printf("pset_self: %p, pset_name_self: %p\n",ps->pset_self, ps->pset_name_self);
    printf("max_priority: 0x%x, policies: 0x%x\n",
	ps->max_priority, ps->policies);
}

#define processor_state(s) (((s)>PROCESSOR_VIDLE)?"*unknown*":states[s])

void
dump_processor(
	processor_t	p)
{
    char *states[]={"OFF_LINE","RUNNING","IDLE","DISPATCHING",
		   "ASSIGN","SHUTDOWN","VIDLE"};

    printf("processor: %p\n",p);
    printf("processor_queue: %p %p\n",
	p->processor_queue.next,p->processor_queue.prev);
    printf("state: %8s, next_thread: %p, idle_thread: %p\n",
	processor_state(p->state), p->next_thread, p->idle_thread);
    printf("slice_end: 0x%lx, slice_fresh: %x, first_quantum: %x\n",
	p->slice_end, p->slice_fresh, p->first_quantum);
    printf("processor_set: %p, processor_set_next: %p\n",
	p->processor_set, p->processor_set_next);
    printf("processors: %p %p\n", p->processors.next,p->processors.prev);
    printf("processor_self: %p, slot_num: 0x%x\n", p->processor_self, p->slot_num);
}

void
dump_run_queue_struct(
	run_queue_t	rq)
{
    char dump_buf[80];
    int i;

    for( i=0; i < NRQS; ) {
        int j;

	printf("%6s",(i==0)?"runq:":"");
	for( j=0; (j<8) && (i < NRQS); j++,i++ ) {
	    if( rq->runq[i].next == &rq->runq[i] )
		printf( " --------");
	    else
		printf(" %p",rq->runq[i].next);
	}
	printf("\n");
    }
    for( i=0; i < NRQBM; ) {
        register unsigned int mask;
	char *d=dump_buf;

	mask = ~0;
	mask ^= (mask>>1);

	do {
	    *d++ = ((rq->bitmap[i]&mask)?'r':'e');
	    mask >>=1;
	} while( mask );
	*d = '\0';
	printf("%8s%s\n",((i==0)?"bitmap:":""),dump_buf);
	i++;
    }	
    printf("low: 0x%x, count: %u\n",rq->low,rq->count);
}
 
void
dump_run_queues(
	run_queue_t	runq)
{
	register queue_t	q1;
	register int		i;
	register queue_entry_t	e;

	q1 = runq->runq;
	for (i = 0; i < NRQS; i++) {
	    if (q1->next != q1) {
		int t_cnt;

		printf("[%u]",i);
		for (t_cnt=0, e = q1->next; e != q1; e = e->next) {
		    printf("\t%p",e);
		    if( (t_cnt = (t_cnt + 1) % 4) == 0 )
			printf("\n");
		}
		if( t_cnt )
			printf("\n");
	    }
	    /* else
		printf("[%u]\t<empty>\n",i);
	     */
	    q1++;
	}
}

#if	DEBUG

void
checkrq(
	run_queue_t	rq,
	char		*msg)
{
	register queue_t	q1;
	register int		i, j;
	register queue_entry_t	e;
	register int		low;

	low = -1;
	j = 0;
	q1 = rq->runq;
	for (i = 0; i < NRQS; i++) {
	    if (q1->next == q1) {
		if (q1->prev != q1) {
		    panic("checkrq: empty at %s", msg);
	        }
	    }
	    else {
		if (low == -1)
		    low = i;
		
		for (e = q1->next; e != q1; e = e->next) {
		    j++;
		    if (e->next->prev != e)
			panic("checkrq-2 at %s", msg);
		    if (e->prev->next != e)
			panic("checkrq-3 at %s", msg);
		}
	    }
	    q1++;
	}
	if (j != rq->count)
	    panic("checkrq: count wrong at %s", msg);
	if (rq->count != 0 && low < rq->low)
	    panic("checkrq: low wrong at %s", msg);
}

void
thread_check(
	register thread_t	th,
	register run_queue_t	rq)
{
	register unsigned int 	whichq;

	whichq = th->sched_pri;
	if (whichq > MINPRI) {
		printf("thread_check: priority too high\n");
		whichq = MINPRI;
	}
	if ((th->links.next == &rq->runq[whichq]) &&
		(rq->runq[whichq].prev != (queue_entry_t)th))
			panic("thread_check");
}

#endif	/* DEBUG */

#if	MACH_KDB
#include <ddb/db_output.h>
#define	printf		kdbprintf
extern int		indent;
void			db_sched(void);

void
db_sched(void)
{
	iprintf("Scheduling Statistics:\n");
	indent += 2;
	iprintf("Thread invocations:  csw %d same %d\n",
		c_thread_invoke_csw, c_thread_invoke_same);
#if	MACH_COUNTERS
#if	FAST_IDLE
	iprintf("Fast Idle:  %s\n", fast_idle_enabled ? "ENABLED" : "disabled");
	iprintf("Thread block:  calls %d run hits %d misses %d fast rej %d\n",
		c_thread_block_calls, c_thread_block_run_hit,
		c_thread_block_run_miss, c_thread_block_fast_idle_rejected);
	iprintf("Idle thread:\n\tcall %d handoff %d block %d no_dispatch %d\n",
		c_idle_thread_loop_calls, c_idle_thread_handoff,
		c_idle_thread_block, no_dispatch_count);
	iprintf("\tfast %d thd_exits %d thd_state %d defrun %d myprocrunq %d\n",
		c_idle_thread_fast, c_idle_thread_fast_thd_exits,
		c_idle_thread_fast_thd_state_exits, c_idle_thread_fast_def_runq,
		c_idle_thread_fast_myproc_runq);
	iprintf("\tfast states:  run %d disp %d idle %d assgn %d shutdn %d\n",
		c_idle_thread_fast_proc_running,
		c_idle_thread_fast_proc_dispatch,
		c_idle_thread_fast_proc_idle,
		c_idle_thread_fast_proc_assign,
		c_idle_thread_fast_proc_shutdown);
#else	/* FAST_IDLE */
	iprintf("Thread block:  calls %d\n",
		c_thread_block_calls);
	iprintf("Idle thread:\n\thandoff %d block %d no_dispatch %d\n",
		c_idle_thread_handoff,
		c_idle_thread_block, no_dispatch_count);
#endif	/* FAST_IDLE */
	iprintf("Sched thread blocks:  %d\n", c_sched_thread_block);
#endif	/* MACH_COUNTERS */
	indent -= 2;
}
#endif	/* MACH_KDB */
