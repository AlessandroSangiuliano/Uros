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
 * Revision 2.7.3.1  92/03/03  16:20:25  jeffreyh
 * 	Changes from TRUNK
 * 	[92/02/26  11:55:18  jeffreyh]
 * 
 * Revision 2.8  92/01/03  20:14:49  dbg
 * 	Removed THREAD_SHOULD_TERMINATE (again).
 * 	[91/12/19            dbg]
 * 
 * Revision 2.7  91/05/18  14:33:14  rpd
 * 	Added recompute_priorities.
 * 	[91/03/31            rpd]
 * 
 * Revision 2.6  91/05/14  16:46:40  mrt
 * 	Correcting copyright
 * 
 * Revision 2.5  91/03/16  14:51:26  rpd
 * 	Added declarations of new functions.
 * 	[91/02/24            rpd]
 * 
 * Revision 2.4  91/02/05  17:29:09  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:17:24  mrt]
 * 
 * Revision 2.3  90/06/02  14:56:03  rpd
 * 	Updated to new scheduling technology.
 * 	[90/03/26  22:17:10  rpd]
 * 
 * Revision 2.2  90/01/11  11:44:04  dbg
 * 	Export thread_bind.
 * 	[89/12/06            dbg]
 * 
 * Revision 2.1  89/08/03  15:53:39  rwd
 * Created.
 * 
 * 29-Jun-88  David Golub (dbg) at Carnegie-Mellon University
 *	Removed THREAD_SHOULD_TERMINATE.
 *
 * 16-May-88  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Added thread_wakeup_with_result routine; thread_wakeup
 *	is a special case.
 *
 * 16-Apr-88  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Added THREAD_RESTART wait result value.
 *
 * 29-Feb-88  David Black (dlb) at Carnegie-Mellon University
 *	thread_setrun is now a real routine.
 *
 * 13-Oct-87  David Golub (dbg) at Carnegie-Mellon University
 *	Moved thread_will_wait and thread_go to sched_prim_macros.h,
 *	to avoid including thread.h everywhere.
 *
 *  5-Oct-87  David Golub (dbg) at Carnegie-Mellon University
 *	Created.  Moved thread_will_wait and thread_go here from
 *	mach_ipc.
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
 *	File:	sched_prim.h
 *	Author:	David Golub
 *
 *	Scheduling primitive definitions file
 *
 */

#ifndef	_KERN_SCHED_PRIM_H_
#define _KERN_SCHED_PRIM_H_

#include <stdint.h>			/* #1025: uint64_t */
#include <mach_ldebug.h>
#include <mach/boolean.h>
#include <mach/machine/vm_types.h>
#include <mach/kern_return.h>
#include <kern/kern_types.h>
#include <kern/lock.h>
#include <kern/waker_track.h>	/* #687: WAKER_TRACK */

/*
 *	Possible results of assert_wait - returned in
 *	current_thread()->wait_result.
 */
#define THREAD_AWAKENED		0		/* normal wakeup */
#define THREAD_TIMED_OUT	1		/* timeout expired */
#define THREAD_INTERRUPTED	2		/* interrupted by clear_wait */
#define THREAD_RESTART		3		/* restart operation entirely */

typedef	void	*event_t;			/* wait event */
typedef void (*unlock_fcn_t)(void * lock);

/*
 *	Exported interface to sched_prim.c.
 *	A few of these functions are actually defined in
 *	ipc_sched.c, for historical reasons.
 */

/* Initialize scheduler module */
extern void		sched_init(void);

/* Set timeout for current thread */
extern void		thread_set_timeout(
				int	t);	/* timeout interval in ticks */

/*
 * #1025: the current thread's wait ends `ns' from now at the latest, within
 * the precision a wait that says none gets (<kern/callout.h>).  Between
 * assert_wait() and thread_block(), as thread_set_timeout().
 */
extern void		thread_set_timeout_ns(
				uint64_t	ns);

/*
 * #1025: a thread's wait timer, its deadline `when' from now (or at `when'
 * with C_ABSOLUTE) within `precision' -- under the thread's lock, at
 * splsched() -- and its cancel, which needs neither.  The timer holds no
 * reference on the thread: thread_deallocate() drains it before the thread
 * is freed, so a run of thread_timeout() in progress ends first.
 */
extern void		thread_timer_set(
				thread_t	thread,
				uint64_t	when,
				uint64_t	precision,
				int		flags);
extern void		thread_timer_cancel(
				thread_t	thread);

/* #1025: the trap -- wait until `when', or `when' from now, within `precision' */
extern kern_return_t	urmach_wait_until(
				unsigned long long	when,
				unsigned long long	precision,
				int			flags);

/* #1025: its runs in the clock's interrupt and in a thread */
extern unsigned long	thread_timeouts_direct;
extern unsigned long	thread_timeouts_threaded;

/* The wait timer's function, in the clock's interrupt (#1025) */
extern void		thread_timeout(
				thread_t thread);

/*
 * Set up thread timeout element when thread is created.
 */
extern void		thread_timeout_setup(
				thread_t	thread);

/*
 * Prevent a thread from restarting after it blocks interruptibly
 */
extern boolean_t	thread_stop( 
				thread_t	thread);

/*
 * wait for a thread to stop
 */
extern boolean_t	thread_wait(
				thread_t	thread);

/*
 * thread_stop a thread then wait for it to stop (both of the above)
 */
extern boolean_t	thread_stop_wait(
				thread_t	thread);

/*
 * Cancel a stop and continue the thread if necessary.
 */
extern void		thread_unstop(
				thread_t	thread);

/* Declare thread will wait on a particular event */
extern void		assert_wait(
				event_t		event,
				boolean_t	interruptible);

/* Wake up locked thread directly, passing result */
extern void		clear_wait_locked(
				register thread_t	thread,
				int			result,
				boolean_t		interrupt_only);

/*
 * ── Giving back the raise assert_wait() took (#490) ──────────────────
 *
 * 🔑 ONE PLACE THAT BOTH SIDES CALL, rather than a rule at 67 call sites.
 * assert_wait() disables preemption so that the thread cannot be put to sleep
 * between declaring its wait and releasing the lock it still holds; this is
 * what gives that back, and it is called from every way out of the window --
 * thread_block_reason() when it commits, thread_run() and the futex hand-off
 * (thread_handoff_to_parked_waiter) when they switch without it (#599), and
 * clear_wait() when the wait is abandoned instead.
 *
 * ⚠️ It checks that the thread is the CURRENT one, because clear_wait() is
 * mostly called on somebody else: the level belongs to a processor, and the
 * one that owes it is the processor the waiter is on.
 *
 * On a machine with no preemption level this is nothing at all, and nothing is
 * emitted -- which is how i386's generated code stays identical.
 */
#if	MACHINE_PREEMPTION_LEVEL
extern void	assert_wait_preempt_release(
				thread_t	thread);
#else	/* !MACHINE_PREEMPTION_LEVEL */
#define		assert_wait_preempt_release(Th)	do { } while (0)
#endif	/* MACHINE_PREEMPTION_LEVEL */

#define		clear_wait(Th,Res,Iable)			\
		{	spl_t s = splsched();			\
			thread_lock(Th);			\
			clear_wait_locked(Th,Res,Iable);	\
			thread_unlock(Th);			\
			splx(s);				\
			assert_wait_preempt_release(Th);	\
		}

/*
 * #687: who ended a wait (<kern/waker_track.h>).  Every way a wait ends writes
 * it into the thread under its lock -- thread_go(), thread_wakeup_prim(),
 * clear_wait_locked(), the futex hand-off, the hot path's claim and
 * ipc_mqueue_deliver()'s direct switch -- with the caller of the function that
 * ended it; waker_say() prints it, before the panics that find a thread woken
 * with nothing delivered.  evc_signal() writes nothing: nothing calls
 * evc_init(), so nothing waits there.
 */
#if	WAKER_TRACK
#define		WAKER_NOTE(Th,Res,Ev,From)			\
		do {						\
			(Th)->woke_from = (From);		\
			(Th)->woke_event = (Ev);		\
			(Th)->woke_result = (Res);		\
			(Th)->woke_cpu = cpu_number();		\
		} while (0)
extern void	waker_say(
				thread_t	thread);
/* The hot path's claim, which has no caller to name and no call to spare. */
#define		WAKER_FROM_HOTPATH	((void *) 1)
/* ipc_mqueue_deliver()'s direct switch, the same. */
#define		WAKER_FROM_DTS		((void *) 2)
#else	/* WAKER_TRACK */
#define		WAKER_NOTE(Th,Res,Ev,From)	do { } while (0)
#endif	/* WAKER_TRACK */


/* #324 futex direct hand-off: switch straight to a fully-parked waiter */
/* Waiters the futex hand-off declined because they were swapped out (#607). */
extern unsigned int	handoff_declined_swapped;
/* Second reads of clear_wait_locked() that waited for a waker (#599). */
extern unsigned int	clear_wait_relock_waits;

extern boolean_t	thread_handoff_to_parked_waiter(
				event_t		event);

/* Wake up thread (or threads) waiting on a particular event */
extern void		thread_wakeup_prim(
				event_t		event,
				boolean_t	one_thread,
#if	MACH_LDEBUG
				int		result,
				int		debug);
#else
				int		result);
#endif


#if	NCPUS > 1
/* Bind thread to a particular processor */
extern void		thread_bind(
				thread_t	thread,
				processor_t	processor);

/* Bind the caller to the processor it is on, and answer which (#646) */
extern int		thread_bind_here(void);

#define thread_bind_locked(thread,processor)	\
		(thread)->bound_processor = (processor)

#else	/*NCPUS > 1*/
#define thread_bind(thread,processor)
#define thread_bind_here()			(0)
#define thread_bind_locked(thread,processor)
#endif	/*NCPUS > 1*/

/* #615: bound threads queued anywhere but their own processor's run queue. */
extern unsigned int	sched_bound_displaced;
extern int		sched_bound_displaced_slot;

#if	NCPUS > 1
/*
 * #356/#446/#777: the hand-off on block.  sched_rpc_handoff says whether it is
 * on, and sched_rpc_handoff_counts() what it did: the woken threads queued on
 * their waker's processor, of the waker's task and of another, and those of
 * another task the same-task fence sent to an idle processor instead.
 */
#define	SCHED_RPC_HANDOFF_OFF		0
#define	SCHED_RPC_HANDOFF_SAME_TASK	1	/* -X on i386: #356's fence */
#define	SCHED_RPC_HANDOFF_ANY_TASK	2	/* x86-64, always (#446, #777) */
extern int		sched_rpc_handoff;
extern void		sched_rpc_handoff_counts(
				unsigned long	*same_task,
				unsigned long	*other_task,
				unsigned long	*other_task_fenced);
#endif	/* NCPUS > 1 */

/*
 * #777: a lost bet undone -- the woken thread taken back off its waker's run
 * queue and dispatched the ordinary way -- where it showed.
 */
#define	SCHED_HANDOFF_UNDO_RECEIVE	0	/* the receive found a message */
#define	SCHED_HANDOFF_UNDO_RETURN	1	/* back to user, unblocked */
#define	URMACH_HANDOFF_UNDO_LEFT	2	/* it left, for another thread */
#define	URMACH_HANDOFF_UNDO_TICK	3	/* a tick found it still pending */
#define	SCHED_HANDOFF_UNDO_WHERE	4

#if	NCPUS > 1
extern boolean_t	thread_handoff_undo(
				int		where);
extern void		sched_rpc_handoff_undone(
				unsigned long	undone[SCHED_HANDOFF_UNDO_WHERE]);
#endif	/* NCPUS > 1 */

/* Select a thread to run on a particular processor */
extern thread_t		thread_select(
				processor_t	myprocessor);

/* Stop old thread and run new thread */
extern void		thread_invoke(
				thread_t	old_thread,
				thread_t	new_thread,
				int		reason);

/*
 * Where a thread that has never run begins, on its own stack: it lets go of the
 * thread it took the processor from, and calls `start'.
 */
extern void		thread_begin(
				thread_t	old_thread,
				void		(*start)(void));

/*
 * Give the processor to another thread, and come back when this one runs
 * again: once its wait has ended, if it declared one.
 */
extern void		thread_block(void);

/*
 * The same at a safe point, SAFE_* of <kern/thread.h>: a wait that
 * thread_abort_safely() may end, as whoever waits begins again.
 */
extern void		thread_block_at(
				int		safe_point);

/*
 * The same, saying what the thread is put back on a run queue for if it can
 * still run: thread_invoke()'s reason, below.
 */
extern void		thread_block_reason(
				int		safe_point,
				int		reason);

/*
 * Switch directly to a particular thread.  `reason' is what the current
 * thread is put back on a run queue for, as thread_invoke()'s: AST_QUANTUM
 * for one that gave its quantum away, to the tail; 0 for one that is only
 * stepping aside, to the head (#889).
 */
extern void		thread_run(
				int		safe_point,
				thread_t	new_thread,
				int		reason);

/* Dispatch a thread not on a run queue */
extern void		thread_dispatch(
				thread_t	thread);

/* Make thread runnable */
extern void		thread_setrun(
				thread_t	th,
				boolean_t	may_preempt,
				boolean_t	tail);

/* Compute effective priority of the specified thread */
extern void		compute_priority(
				thread_t	thread,
			        int		resched);

/* Version of compute_priority for current thread or
 * thread being manipuldated by scheduler.
 */
extern void		compute_my_priority(
				thread_t	thread);

/* Recompute priorities of all threads (done periodically) */
extern void		recompute_priorities(void);

/* Update priority of thread that has been sleeping or suspended.
 * Used to "catch up" with the system.
 */
extern void		update_priority(
				thread_t	th);

/* Idle thread loop */
extern void		idle_thread(void);

/* Scheduling thread loop */
extern void		sched_thread(void);


/*
 *	Flags for thread_setrun()
 */

#define HEAD_Q	0	/* FALSE */
#define TAIL_Q	1	/* TRUE */

/*
 *	Routines defined as macros
 */

#if	MACH_LDEBUG
#define thread_wakeup(x)						\
    	        thread_wakeup_prim((x), FALSE, THREAD_AWAKENED, FALSE)
#define thread_wakeup_with_result(x, z)					\
		thread_wakeup_prim((x), FALSE, (z), FALSE)
#define thread_wakeup_one(x)						\
		thread_wakeup_prim((x), TRUE, THREAD_AWAKENED, FALSE)
#define	thread_wakeup_debug(x)						\
		thread_wakeup_prim((x), FALSE, THREAD_AWAKENED, TRUE);
#else  /* MACH_LDEBUG */
#define thread_wakeup(x)						\
    	        thread_wakeup_prim((x), FALSE, THREAD_AWAKENED)
#define thread_wakeup_with_result(x, z)					\
		thread_wakeup_prim((x), FALSE, (z))
#define thread_wakeup_one(x)						\
		thread_wakeup_prim((x), TRUE, THREAD_AWAKENED)
#endif /* MACH_LDEBUG */

/*
 *	thread_sleep_mutex:
 *
 *	Cause the current thread to wait until the specified event
 *	occurs.  The specified mutex is unlocked before releasing
 *	the cpu.  (This is a convenient way to sleep without manually
 *	calling assert_wait).
 */

#define thread_sleep_mutex(event,lock,interruptible)			\
	MACRO_BEGIN							\
	assert_wait(event, interruptible);	/* assert event */	\
	mutex_unlock(lock);			/* release the lock */	\
	thread_block();	/* block ourselves */	\
	MACRO_END

/*
 *	thread_sleep_simple_lock:
 *
 *	Cause the current thread to wait until the specified event
 *	occurs.  The specified simple_lock is unlocked before releasing
 *	the cpu.  (This is a convenient way to sleep without manually
 *	calling assert_wait).
 */

#define thread_sleep_simple_lock(event,lock,interruptible)		\
	MACRO_BEGIN							\
	assert_wait(event, interruptible);	/* assert event */	\
	simple_unlock(lock);			/* release the lock */	\
	thread_block();	/* block ourselves */	\
	MACRO_END

/*
 *	thread_sleep_interlock:
 *
 *	Cause the current thread to wait until the specified event
 *	occurs.  The specified HW interlock is unlocked before releasing
 *	the cpu.  (This is a convenient way to sleep without manually
 *	calling assert_wait).
 */

#define thread_sleep_interlock(event,lock,interruptible)		\
	MACRO_BEGIN							\
	assert_wait(event, interruptible);	/* assert event */	\
	interlock_unlock(lock);			/* release the lock */	\
	thread_block();	/* block ourselves */	\
	MACRO_END

/*
 *	Machine-dependent code must define these functions.
 */

/* Start thread running */
extern void	thread_bootstrap_return(void);

/* Return from exception */
extern void	thread_exception_return(void);

extern thread_t	switch_context(
			thread_t	old_thread,
			thread_t	new_thread);

extern void	load_context(
			thread_t	thread);

/*
 *	These functions are either defined in kern/thread.c
 *	or are defined directly by machine-dependent code.
 */

/* Allocate a kernel stack */
extern vm_offset_t stack_alloc(void);

/* Free a kernel stack */
extern void	stack_free(
			vm_offset_t	stack);

/* Collect excess kernel stacks */
extern void	stack_collect(void);

/* Lock a thread whose kernel stack is wired, to read it: or answer FALSE */
extern boolean_t thread_stack_lock_try(
			thread_t	thread);

/*
 * The most of its kernel stack that any thread has used (STACK_USAGE); the
 * last argument is asked between two stacks whether to stop
 */
extern vm_size_t stack_deepest(
			processor_set_t	pset,
			vm_size_t	*userp,
			unsigned int	*stacksp,
			unsigned int	*unreadp,
			int		(*stop)(void));
extern vm_size_t stack_max_use;		/* a stack used more has overflowed */

#endif	/* _KERN_SCHED_PRIM_H_ */
