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
/* This file was formerly named kern/act.c; history is below:
 *
 * Revision 1.1.2.16  1994/02/26  17:38:36  bolinger
 * 	Add profiling initialization/finalization to activation
 * 	functions.
 * 	[1994/02/26  17:35:50  bolinger]
 *
 * Revision 1.1.2.15  1994/02/09  00:42:33  dwm
 * 	Put a variety of debugging code under MACH_ASSERT,
 * 	to enhance PROD performance a bit.
 * 	Promote switch_ktss() to act_machine_switch_pcb().
 * 	[1994/02/09  00:35:10  dwm]
 * 
 * Revision 1.1.2.14  1994/02/04  18:02:13  bolinger
 * 	Merge up to colo_shared.
 * 	[1994/02/04  17:58:20  bolinger]
 * 
 * 	Update AST context in act_attach() (as well as in act_detach());
 * 	check explicitly for null activation in user-callable interface
 * 	functions.  [dwm]
 * 	[1994/02/04  15:35:15  bolinger]
 * 
 * Revision 1.1.2.13  1994/02/04  03:46:08  condict
 * 	Return error in thread_terminate, if act is NULL.
 * 	[1994/02/04  03:41:40  condict]
 * 
 * 	Optimize act_attach/detach by removing act references.
 * 	Also, put if MACH_ASSERT around debugging code.
 * 	[1994/02/02  22:11:17  condict]
 * 
 * Revision 1.1.2.12  1994/02/02  18:58:52  bolinger
 * 	Add fix from Dave to check ast's in new current activation in
 * 	act_detach().  [dwm]
 * 	[1994/02/02  18:58:25  bolinger]
 * 
 * Revision 1.1.2.11  1994/01/31  16:30:07  bolinger
 * 	Make "pushing" and "popping" activations look more like
 * 	context switches (add pmap and kernel TSS manipulations).
 * 	[1994/01/31  16:29:47  bolinger]
 * 
 * Revision 1.1.2.10  1994/01/26  17:34:45  dwm
 * 	Change back to active_threads[] as root of current_*() access.
 * 	[1994/01/26  17:31:17  dwm]
 * 
 * Revision 1.1.2.9  1994/01/26  15:47:19  bolinger
 * 	Merge up to colo_shared.
 * 	[1994/01/25  22:57:40  bolinger]
 * 
 * 	Fix "kernel_loaded" handling for nested activations.  Update
 * 	kernel's cached idea of current kernel stack when necessary
 * 	in switching activations.
 * 	[1994/01/25  18:51:09  bolinger]
 * 
 * Revision 1.1.2.8  1994/01/25  18:38:01  dwm
 * 	move ast indicator into act from thread.
 * 	[1994/01/25  18:36:54  dwm]
 * 
 * Revision 1.1.2.7  1994/01/22  03:39:26  bolinger
 * 	Check for waiters (and awaken) when adding a thread to a
 * 	thread pool.
 * 	[1994/01/22  03:31:43  bolinger]
 * 
 * Revision 1.1.2.6  1994/01/21  23:45:35  dwm
 * 	Thread_pools are now embedded directly in ports/psets.
 * 	[1994/01/21  23:43:39  dwm]
 * 
 * Revision 1.1.2.5  1994/01/17  18:08:45  dwm
 * 	Tweak tracing code; nudge suspended act if it's terminated.
 * 	[1994/01/17  16:06:42  dwm]
 * 
 * Revision 1.1.2.4  1994/01/14  19:08:22  bolinger
 * 	In act_detach(), call thread_pool_wakeup() if anyone's waiting
 * 	for activations from the current pool.
 * 	[1994/01/14  19:07:57  bolinger]
 * 
 * Revision 1.1.2.2  1994/01/14  18:27:04  dwm
 * 	Coloc: clean up nudge() since we don't use kernel acts.
 * 	rearrange act_[gs]et_state to properly decide whether to
 * 	use blocking or non-blocking method, so (eg) signals work.
 * 	This need review if we start using kernel acts.
 * 	Comment out act_yank until it's both needed and finished.
 * 	[1994/01/14  17:59:20  dwm]
 * 
 * Revision 1.1.2.1  1994/01/12  17:53:07  dwm
 * 	Coloc: initial restructuring to follow Utah model.
 * 	removed MACH_IPC_COMPAT, added debug printf control, minor changes.
 * 	Some "in progress" code from Utah left in place for now.
 * 	[1994/01/12  17:15:16  dwm]
 */
/*
 * Copyright (c) 1993 The University of Utah and
 * the Center for Software Science (CSS).  All rights reserved.
 *
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 *
 * THE UNIVERSITY OF UTAH AND CSS ALLOW FREE USE OF THIS SOFTWARE IN ITS "AS
 * IS" CONDITION.  THE UNIVERSITY OF UTAH AND CSS DISCLAIM ANY LIABILITY OF
 * ANY KIND FOR ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 *
 * CSS requests users of this software to return to css-dist@cs.utah.edu any
 * improvements that they make and grant CSS redistribution rights.
 *
 *	Author:	Bryan Ford, University of Utah CSS
 *
 *	Thread_Activation management routines
 */

#include <cpus.h>
#include <task_swapper.h>
#include <mach/kern_return.h>
#include <kern/etap_macros.h>
#include <kern/mach_param.h>
#include <kern/zalloc.h>
#include <kern/thread.h>
#include <kern/thread_swap.h>
#include <kern/task.h>
#include <kern/task_swap.h>
#include <kern/thread_act.h>
#include <kern/thread_switch.h>		/* #1072 */
#include <kern/misc_protos.h>
#include <kern/assert.h>
#include <kern/exception.h>
#include <kern/ipc_mig.h>
#include <kern/ipc_tt.h>
#include <kern/profile.h>
#include <kern/machine.h>
#include <kern/spl.h>
#include <kern/syscall_subr.h>
#include <kern/sync_lock.h>
#include <ipc/mach_msg.h>
#include <mach_prof.h>
#include <mach/rpc.h>

/*
 * Debugging printf control
 */
#if	MACH_ASSERT
unsigned int	watchacts =	  0 /* WA_ALL */
				    ;	/* Do-it-yourself & patchable */
#endif

/*
 * Track the number of times we need to swapin a thread to deallocate it.
 */
int act_free_swapin = 0;
extern boolean_t thread_swap_unwire_stack;

/*
 * Forward declarations for functions local to this file.
 */
kern_return_t	act_abort( thread_t );
void		special_handler(ReturnHandler *, thread_t);
void		nudge(thread_t);
kern_return_t	act_set_state_locked(thread_t, int,
					thread_state_t,
					mach_msg_type_number_t);
kern_return_t	act_get_state_locked(thread_t, int,
					thread_state_t,
					mach_msg_type_number_t *);
void		act_set_apc(thread_t);
void		act_clr_apc(thread_t);
void		act_user_to_kernel(thread_t);
void		act_ulock_release_all(thread_t thread);

void		install_special_handler_locked(thread_t);

/*
 * Thread interfaces accessed via a thread_activation:
 */

/*
 * Terminate a thread.  Called with nothing locked.
 * Returns same way.
 */
kern_return_t
thread_terminate(
	register thread_t	thread)
{
	task_t		task;
	kern_return_t	ret = KERN_INVALID_ARGUMENT;
#if	NCPUS > 1
	boolean_t	held;
#endif	/* NCPUS > 1 */

	if (thread == THREAD_NULL)
		return(ret);

#if	THREAD_SWAPPER
	thread_swap_disable(thread);
#endif	/* THREAD_SWAPPER */

	thread_mutex_lock(thread);

#if	NCPUS > 1
	/* 
	 * Make sure this thread enters the kernel
	 */
	if (thread != current_thread()) {
		thread_hold(thread);
		thread_mutex_unlock(thread);
		if (!thread_stop_wait(thread)) {
			ret = KERN_ABORTED;
			thread_mutex_lock(thread);
			thread_release(thread);
			thread_mutex_unlock(thread);
			return (ret);
		}
		held = TRUE;
		thread_mutex_lock(thread);
	} else {
		held = FALSE;
	}
#endif	/* NCPUS > 1 */

	/*
	 * Lock task containing target.
	 * Use mutex_try to respect lock ordering.
	 */

	task = thread->task;
	if (!mutex_try(&task->lock)) {
		thread_mutex_unlock(thread);
		task_lock(task);
		thread_mutex_lock(thread);
	}
		

	if (!thread->active) {
		thread_mutex_unlock(thread);
		task_unlock(task);
		ret = KERN_TERMINATED;
	} else {

	/*
	 *	urmach: kernel half of Linux CLONE_CHILD_CLEARTID — if the
	 *	thread registered a cleartid address (libposix-uros sets it
	 *	per pthread, via urmach_thread_set_cleartid), zero it now
	 *	while the thread is still active and its task's vm_map is
	 *	live.  Restricted to self-termination: copyout uses
	 *	current_thread()->task, so terminating a peer in the same
	 *	task is fine but cross-task kill is not — matching Linux,
	 *	which only clears the tid when the owning thread exits.
	 *	Best-effort: a faulting copyout (e.g. stack already unmapped)
	 *	just drops the wake, mirroring the kernel-side futex queue
	 *	losing a wake on a vanished waiter address.
	 */
	if (thread->cleartid_addr != 0 &&
	    current_task() == task) {
		unsigned int zero = 0;
		(void) copyout((char *)&zero,
		               (char *)thread->cleartid_addr,
		               sizeof(zero));
		thread->cleartid_addr = 0;
	}

	/*
	 *	Break IPC control over the thread.
	 */
	ipc_thr_act_disable_act_locked(thread);

	act_disable_task_locked(thread);

	ret = act_abort(thread);
	thread_mutex_unlock(thread);

	task_unlock(task);
	} /* if (!thread->active) else */

#if	NCPUS > 1
	if (held) {
		thread_unstop(thread);
		thread_mutex_lock(thread);
		thread_release(thread);
		thread_mutex_unlock(thread);
	}
#endif	/* NCPUS > 1 */
	return(ret);
}

/*
 *	thread_hold:
 *
 *	Suspend execution of the specified thread.
 *	This is a recursive-style suspension of the thread, a count of
 *	suspends is maintained.
 *
 *	Called with thread_mutex_lock()'s lock held.  Returns same way.
 *
 * 🔴 THE AST FIRST, AND THEN THE COUNT (#1203).
 *
 * The kernel preempts between the two.  They came the other way round, and a
 * thread that had the processor there, asked to stop by its count and told by
 * nothing, went back to ring 3 until whoever was asking had it again: at one
 * processor return_ast_check() said WRONG of it, as of a stop that was lost.
 * One that finds its AST there goes into special_handler(), and waits for the
 * mutex that is held here before it reads the count.
 */
void
thread_hold(
	register thread_t	thread)
{
	boolean_t	first = thread->suspend_count == 0;

	if (first)
		install_special_handler(thread);
	thread->suspend_count++;
	if (first) {
#if	WAKER_TRACK
		thread->hold_from = __builtin_return_address(0);	/* #925 */
#endif
		nudge(thread);
	}
}

/*
 * Decrement a thread's internal suspension count, and set it runnable
 * when the count falls to zero.
 *
 * Called with thread_mutex_lock()'s lock held.
 */
void
thread_release(
	register thread_t	thread)
{
	if( thread->suspend_count &&
		(--thread->suspend_count == 0) )
		nudge( thread );
}

kern_return_t
thread_suspend(
	register thread_t	thread)
{
	boolean_t	first;

	if (thread == THREAD_NULL) {
		return(KERN_INVALID_ARGUMENT);
	}
	thread_mutex_lock(thread);
	if (!thread->active) {
		thread_mutex_unlock(thread);
		return(KERN_TERMINATED);
	}
	first = thread->user_stop_count == 0 && thread->suspend_count == 0;
	if (first)
		install_special_handler(thread);	/* as thread_hold() */
	if (thread->user_stop_count++ == 0)
		thread->suspend_count++;
	if (first) {
		/*
		 * #603: the faults it has resolved so far, noted once the stop
		 * is SET -- install_special_handler() has put AST_APC on the
		 * thread, which its next return to ring 3 propagates -- and
		 * under the thread's mutex, which special_handler() takes
		 * before it reads the note, so the stop cannot be judged
		 * against a note not yet written.
		 *
		 * ⚠️ It was noted before the set, and then the count also held
		 * whatever kept this thread between the note and the set: once
		 * 21 faults in a boot under KVM at -smp 4 whose thread_info()
		 * yardstick had 14 (#626's merge test), where after the set the
		 * thread stops at its next fault.  What the set-then-note order
		 * can miss is the fault in progress when the set lands.
		 */
		thread->stop_asked_at = thread->user_faults;
		thread->stop_asked = TRUE;
#if	WAKER_TRACK
		thread->stop_asked_by = current_thread();	/* #925 */
		thread->stop_asked_tick = sched_tick;
#endif
		if (thread != current_thread()) {
			nudge(thread);
			thread_mutex_unlock(thread);
			(void)thread_wait(thread);
		}
		else {
			/*
			 * No need to wait for target thread
			 */
			thread_mutex_unlock(thread);
		}
	}
	else {
		/*
		 * Thread is already suspended
		 */
		thread_mutex_unlock(thread);
	}
	return(KERN_SUCCESS);
}

kern_return_t
thread_resume(
	register thread_t	thread)
{
	register kern_return_t	ret;
	task_t			started = TASK_NULL;
	spl_t			s;

	if (thread == THREAD_NULL)
		return(KERN_INVALID_ARGUMENT);
	thread_mutex_lock(thread);
	ret = KERN_SUCCESS;

	if (thread->active) {
		if (thread->user_stop_count > 0) {
			/*
			 * #1205: the first thread of its task to be let go, and
			 * before it is: the task ends with its maker no more.
			 */
			if (thread->user_stop_count == 1)
				started = task_leave_maker(thread->task);
		    	if( --thread->user_stop_count == 0 ) {
				--thread->suspend_count;
				nudge( thread );
			}
		}
		else
			ret = KERN_FAILURE;
	}
	else
		ret = KERN_TERMINATED;
	thread_mutex_unlock( thread );
	/* Here, as a task's lock comes before its threads' mutexes. */
	task_deallocate(started);
	return ret;
}

/*
 * Already locked: thread_mutex_lock()'s lock.
 */
kern_return_t
act_abort( thread_t thread )
{
	spl_t			spl;
	etap_data_t		probe_data;

	/*
	 * mark the thread for abort,
	 * update the suspend count,
	 * always install the special handler
	 */
	install_special_handler(thread);

	ETAP_DATA_LOAD(probe_data[0], thread);
	ETAP_DATA_LOAD(probe_data[1], thread);
	ETAP_PROBE_DATA(ETAP_P_ACT_ABORT,
			0,
			current_thread(),
			&probe_data,
			ETAP_DATA_ENTRY*2);

	spl = splsched();
	thread_lock( thread );

	/*
	 * The thread has to be marked for abort and ripped out of any wait.
	 */
	thread->state |= TH_ABORT;
	thread_unlock(thread);
	install_special_handler(thread);
	nudge( thread );

	/*
	 * if it's waiting, clear it.
	 */
	if( thread->state & TH_WAIT )
		clear_wait(thread, THREAD_INTERRUPTED, TRUE);
	splx(spl);
	return KERN_SUCCESS;
}
	
kern_return_t
thread_abort(
	register thread_t	thread)
{
	int		ret;

	if (thread == THREAD_NULL || thread == current_thread())
		return (KERN_INVALID_ARGUMENT);
	/*
	 *	Lock the target thread and the current thread now,
	 *	in case thread_halt() ends up being called below.
	 */
	thread_mutex_lock(thread);
	if (!thread->active) {
		thread_mutex_unlock(thread);
		return(KERN_TERMINATED);
	}

	ret = act_abort( thread );
	thread_mutex_unlock( thread );
	return ret;
}

kern_return_t
thread_abort_safely(
	register thread_t	thread)
{
	boolean_t		r;
	spl_t			spl;

	if (thread == THREAD_NULL || thread == current_thread())
		return(KERN_INVALID_ARGUMENT);

	thread_mutex_lock(thread);
	if (!thread->active) {
		thread_mutex_unlock(thread);
		return(KERN_TERMINATED);
	}

	/*
	 * Stop it, and see if it is in a wait that can be interrupted and
	 * restarted: if so, clear the wait.  Where it is can only be read
	 * once it is stopped.
	 */
	thread_hold(thread);
	thread_mutex_unlock(thread);
	r = thread_stop_wait(thread);
	thread_mutex_lock(thread);
	if (!r) {
		thread_release(thread);
		thread_mutex_unlock(thread);
		return(KERN_ABORTED);
	}

	spl = splsched();
	thread_lock(thread);
	
	if( (thread->state&(TH_RUN|TH_UNINT|TH_WAIT)) == TH_WAIT ){
	    switch( thread->at_safe_point ) {
		    case SAFE_INTERNAL_RECEIVE:
			/* never abortable */
			break;
		    case SAFE_EXTERNAL_RECEIVE:
			if (!mach_msg_interruptible(thread))
			    break;
			/* fall through if interruptible */
		    case SAFE_SUSPENDED:
		    case SAFE_THR_DEPRESS:
		    case SAFE_MISCELLANEOUS:
			/*
			 * It's an interruptible wait, clear it, then
			 * let the thread go and return successfully.
			 */
			thread_unlock(thread);
			splx(spl);
			clear_wait(thread, THREAD_INTERRUPTED, TRUE);
			thread_unstop(thread);
			thread_release(thread);
			thread_mutex_unlock(thread);
			return KERN_SUCCESS;
		    default:
			    /* break; */ ;
	    }
	}
	/*
	 * if not stopped at a safepoint, just let it go and return failure.
	 */
	thread_unlock(thread);
	splx(spl);
	thread_unstop(thread);
	thread_release(thread);
	thread_mutex_unlock(thread);
	return KERN_FAILURE;
}

/*** backward compatibility hacks ***/
#include <mach/thread_info.h>
#include <mach/thread_special_ports.h>
#include <ipc/ipc_port.h>
#include <mach/mach_server.h>
#include <mach/mach_host_server.h>	/* #448: interface against implementation */

kern_return_t
thread_info(
	thread_t		thread,
	thread_flavor_t		flavor,
	thread_info_t		thread_info_out,
	mach_msg_type_number_t	*thread_info_count)
{
	kern_return_t	kr;

	if (thread == THREAD_NULL)
		return (KERN_INVALID_ARGUMENT);
	thread_mutex_lock(thread);
	if (!thread->active) {
		thread_mutex_unlock(thread);
		return(KERN_TERMINATED);
	}
	kr = Thread_info(thread, flavor, thread_info_out, thread_info_count);
	thread_mutex_unlock(thread);
	return (kr);
}

/*
 *	Routine:	thread_get_special_port [kernel call]
 *	Purpose:
 *		Clones a send right for one of the thread's
 *		special ports.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		Extracted a send right.
 *		KERN_INVALID_ARGUMENT	The thread is null.
 *		KERN_FAILURE		The thread is dead, or has given its
 *					rights back (#1217).
 *		KERN_INVALID_ARGUMENT	Invalid special port.
 */

kern_return_t
thread_get_special_port(
	thread_t	thread,
	int		which,
	ipc_port_t	*portp)
{
	ipc_port_t	*whichp;
	ipc_port_t	port;

#if	MACH_ASSERT
	if (watchacts & WA_PORT)
	    printf("thread_get_special_port(thread=%p, which=%x port@%p=%p\n",
		thread, which, portp, (portp ? *portp : 0));
#endif	/* MACH_ASSERT */

	if (!thread)
		return KERN_INVALID_ARGUMENT;
 	thread_mutex_lock(thread);
	switch (which) {
		case THREAD_KERNEL_PORT:
			whichp = &thread->ith_sself;
			break;

		default:
			thread_mutex_unlock(thread);
			return KERN_INVALID_ARGUMENT;
	}

	if (!thread_has_its_rights(thread)) {
		thread_mutex_unlock(thread);
		return KERN_FAILURE;
	}

	port = ipc_port_copy_send(*whichp);
	thread_mutex_unlock(thread);

	*portp = port;
	return KERN_SUCCESS;
}

/*
 *	Routine:	thread_set_special_port [kernel call]
 *	Purpose:
 *		Changes one of the thread's special ports,
 *		setting it to the supplied send right.
 *
 *		THREAD_KERNEL_PORT is the port that the thread is told is its
 *		own, ith_sself, as itk_sself is a task's (#1218).  This wrote
 *		ith_self, the kernel's pointer to the port that stands for the
 *		thread, and no right: a port of the caller's choosing was taken
 *		for that one, and disabled and destroyed at the thread's end,
 *		whoever received from it.
 *	Conditions:
 *		Nothing locked.  If successful, consumes
 *		the supplied send right.
 *	Returns:
 *		KERN_SUCCESS		Changed the special port.
 *		KERN_INVALID_ARGUMENT	The thread is null.
 *		KERN_FAILURE		The thread is dead, or has given its
 *					rights back (#1217).
 *		KERN_INVALID_ARGUMENT	Invalid special port.
 */

kern_return_t
thread_set_special_port(
	thread_t	thread,
	int		which,
	ipc_port_t	port)
{
	ipc_port_t	*whichp;
	ipc_port_t	old;

#if	MACH_ASSERT
	if (watchacts & WA_PORT)
		printf("thread_set_special_port(thread=%p,which=%x,port=%p\n",
			thread, which, port);
#endif	/* MACH_ASSERT */

	if (thread == 0)
		return KERN_INVALID_ARGUMENT;

	thread_mutex_lock(thread);
	switch (which) {
		case THREAD_KERNEL_PORT:
			whichp = &thread->ith_sself;
			break;

		default:
			thread_mutex_unlock(thread);
			return KERN_INVALID_ARGUMENT;
	}

	if (!thread_has_its_rights(thread)) {
		thread_mutex_unlock(thread);
		return KERN_FAILURE;
	}

	old = *whichp;
	*whichp = port;
	thread_mutex_unlock(thread);

	if (IP_VALID(old))
		ipc_port_release_send(old);
	return KERN_SUCCESS;
}

/*
 *  A thread's state is read while the thread is stopped.  If the caller is
 *  aborted before it is, KERN_ABORTED: the state read then was that of a thread
 *  which could be running, told as good, and the stop let go of was somebody
 *  else's or nobody's (#1192).
 */
kern_return_t
thread_get_state(
	register thread_t	thread,
	int			flavor,
	thread_state_t		state,	/* pointer to OUT array */
	mach_msg_type_number_t	*state_count)	/*IN/OUT*/
{
	kern_return_t		ret;
	boolean_t		stopped;

	if (thread == THREAD_NULL || thread == current_thread())
		return (KERN_INVALID_ARGUMENT);

	thread_mutex_lock(thread);
	if (!thread->active) {
		thread_mutex_unlock(thread);
		return(KERN_TERMINATED);
	}

	thread_hold(thread);
	thread_mutex_unlock(thread);
	stopped = thread_stop_wait(thread);
	thread_mutex_lock(thread);
	if (stopped) {
		ret = act_machine_get_state(thread, flavor,
					state, state_count);
		thread_unstop(thread);
	} else
		ret = KERN_ABORTED;
	thread_release(thread);
	thread_mutex_unlock(thread);

	return(ret);
}

/*
 *	Change thread's machine-dependent state.  Called with nothing
 *	locked.  Returns same way.
 */
kern_return_t
thread_set_state(
	register thread_t	thread,
	int			flavor,
	thread_state_t		state,
	mach_msg_type_number_t	state_count)
{
	kern_return_t		ret;
	boolean_t		stopped;

	if (thread == THREAD_NULL || thread == current_thread())
		return (KERN_INVALID_ARGUMENT);
	/*
	 * Stopped, and KERN_ABORTED if it was not, as thread_get_state().
	 */

	thread_mutex_lock(thread);
	if (!thread->active) {
		thread_mutex_unlock(thread);
		return(KERN_TERMINATED);
	}

	thread_hold(thread);
	thread_mutex_unlock(thread);
	stopped = thread_stop_wait(thread);
	thread_mutex_lock(thread);
	if (stopped) {
		ret = act_machine_set_state(thread, flavor,
					state, state_count);
		thread_unstop(thread);
	} else
		ret = KERN_ABORTED;
	thread_release(thread);
	thread_mutex_unlock(thread);

	return(ret);
}

/*
 * Kernel-internal "thread" interfaces used outside this file:
 */


/*
 *	thread_setstatus:
 *
 *	Set the status of the specified thread.
 *	Called with (and returns with) no locks held.
 */
kern_return_t
thread_setstatus(
	thread_t		thread,
	int			flavor,
	thread_state_t		tstate,
	mach_msg_type_number_t	count)
{
	kern_return_t		kr;

	thread_mutex_lock(thread);
	kr = act_machine_set_state(thread, flavor, tstate, count);
	thread_mutex_unlock(thread);
	return(kr);
}

/*
 *	thread_getstatus:
 *
 *	Get the status of the specified thread.
 */
kern_return_t
thread_getstatus(
	thread_t		thread,
	int			flavor,
	thread_state_t		tstate,
	mach_msg_type_number_t	*count)
{
	kern_return_t		kr;

	thread_mutex_lock(thread);
	kr = act_machine_get_state(thread, flavor, tstate, count);
	thread_mutex_unlock(thread);
	return(kr);
}

/*
 * Kernel-internal thread interfaces used outside this file:
 */

/*
 * act_setup	- Set up what a thread being made in a task has of its task's,
 *		  its ports and its return handlers
 *
 * thread_create_in()'s: all of that is zero, as it is in the thread's template;
 * what the scheduler runs the thread by, with its locks, is set up; and nobody
 * else knows of the thread.  act_teardown() gives back what this takes.
 */
void
act_setup(thread_t thread, task_t task)
{
	vm_map_t map;

#if	MACH_ASSERT
	if (watchacts & WA_ACT_LNK)
		printf("act_setup(thread=%p,task=%p)\n", thread, task);
#endif	/* MACH_ASSERT */

	thread_mutex_init(thread);

	/* Latch onto the task.  */
	thread->task = task;
	task_reference(task);
	thread->active = 1;
#if	UROS_DEVELOPMENT
	thread->itself = thread;	/* thread_switch_check() */
#endif	/* UROS_DEVELOPMENT */
#if	THREAD_SWAPPER
	thread->swap_state = TH_SW_IN;
#if	MACH_ASSERT
	thread->kernel_stack_swapped_in = TRUE;
#endif	/* MACH_ASSERT */
#endif	/* THREAD_SWAPPER */

	/* special_handler will always be last on the returnhandlers list.  */
	thread->special_handler.handler = special_handler;

#if	MACH_PROF
	thread->act_profiled = FALSE;
	thread->act_profiled_own = FALSE;
	thread->profil_buffer = NULLPROFDATA;
#endif

	/* Initialize the held_ulocks queue as empty */
	queue_init(&thread->held_ulocks);

	/* Inherit the profiling status of the parent task */
	act_prof_init(thread, task);

	ipc_thr_act_init(task, thread);
	act_machine_create(task, thread);

	/*
	 * If the thread is made in a kernel-loaded task, alter its saved
	 * state to so indicate
	 */
	if (task->kernel_loaded)
		act_user_to_kernel(thread);

	/*
	 * 🔴 NOT ON THE TASK'S LIST YET (#935).  thread_create_in() puts it
	 * there under the task's lock, once the thread is whole and the task
	 * is seen to be still active: task_info(TASK_THREAD_TIMES_INFO) and
	 * task_assign() walk that list and follow what they find.
	 */

	/* Cache the task's map and take a reference to it */
	thread->map = task->map;

	/* Inline vm_map_reference cause we don't want to increment res_count */
	map = task->map;
	mutex_lock(&map->s_lock);
#if	TASK_SWAPPER
	assert(map->res_count > 0);
	assert(map->ref_count >= map->res_count);
#endif	/* TASK_SWAPPER */
	map->ref_count++;
	mutex_unlock(&map->s_lock);
}

/*
 * act_teardown	- Give back what act_setup() took, and what the thread has
 *		  taken since
 *
 * thread_free()'s, once nobody has a reference to the thread, with nothing
 * locked: the last reference to the task may be this one's.
 */
#if	MACH_ASSERT
int	dangerous_bzero = 1;	/* paranoia & safety */
#endif

void
act_teardown(thread_t thread)
{
	vm_map_t	map;

#if	MACH_ASSERT
	if (watchacts & WA_EXIT)
		printf("act_teardown(%p) thr=%p tsk=%p(%d)%sactive\n",
			thread, thread, thread->task,
			thread->task ? thread->task->ref_count : 0,
			thread->active ? " " : " !");
#endif	/* MACH_ASSERT */

#if	THREAD_SWAPPER
	thread_swap_disable(thread);
	assert(thread->kernel_stack_swapped_in);
#endif	/* THREAD_SWAPPER */

	assert(!thread->active);

	act_machine_destroy(thread);
	ipc_thr_act_disable(thread);
	ipc_thr_act_terminate(thread);

	act_prof_deallocate(thread);

	/*
	 * Drop the cached map reference.
	 * Inline version of vm_map_deallocate() because we
	 * don't want to decrement the map's residence count here.
	 */
	map = thread->map;
	mutex_lock(&map->s_lock);
#if	TASK_SWAPPER
	assert(map->res_count >= 0);
	assert(map->ref_count > map->res_count);
#endif	/* TASK_SWAPPER */
	/* the task must still have a reference on the map */
	if (--map->ref_count == 0)
		panic("thread_deallocate: released last reference on map");
	mutex_unlock(&map->s_lock);

	/* Drop the task reference.  */
	task_deallocate(thread->task);

#if	MACH_ASSERT
	/*
	 * dangerous if we're still using it!  What the scheduler had of it
	 * stays: thread_switch_wrong() says it, and thread_free() has the
	 * kernel stack to give back.
	 */
	if (dangerous_bzero)
		bzero((char *) &thread->task_threads,
		      (char *) (thread + 1) - (char *) &thread->task_threads);
#endif	/* MACH_ASSERT */
#if	UROS_DEVELOPMENT
	thread->itself = THREAD_NULL;	/* no thread any more: thread_switch_check() */
#endif	/* UROS_DEVELOPMENT */
}

#if	UROS_DEVELOPMENT
/*
 * What thread_switch_check() (kern/thread_switch.h) found, said with what it
 * read (#1072).
 */
void
thread_switch_wrong(
	thread_t	thread)
{
	panic("a processor is switching to %p, which is no thread, or one that "
	      "was freed: it says that it is %p -- state 0x%x, ref_count %ld, "
	      "active %d (#1073)", thread, thread->itself, thread->state,
	      thread->ref_count, thread->active);
}
#endif	/* UROS_DEVELOPMENT */

/*
 * install_special_handler
 *	Install the special returnhandler that handles suspension and
 *	termination, if it hasn't been installed already.
 *
 * Already locked: thread_mutex_lock()'s lock, but not the
 * thread's scheduling lock (thread_lock()).
 */
void
install_special_handler(
	thread_t	thread)
{
	spl_t		spl;

#if	MACH_ASSERT
	if (watchacts & WA_ACT_HDLR)
	    printf("act_%p: install_special_hdlr(%p)\n",current_thread(),thread);
#endif	/* MACH_ASSERT */

	spl = splsched();
	thread_lock(thread);
#if	WAKER_TRACK
	/* #925: thread_hold() writes its own caller after this. */
	thread->apc_from = __builtin_return_address(0);
	thread->hold_from = 0;
	thread->apc_by = current_thread();
	thread->apc_tick = sched_tick;
#endif
	install_special_handler_locked(thread);
	act_set_apc(thread);
	thread_unlock(thread);
	splx(spl);
}

/*
 * install_special_handler_locked
 *	Do the work of installing the special_handler.
 *
 * Already locked: thread_mutex_lock()'s lock, plus the
 * thread's scheduling lock (thread_lock()).
 */
void
install_special_handler_locked(
	thread_t	thread)
{
	ReturnHandler	**rh;

	/* The work handler must always be the last ReturnHandler on the list,
	   because it can do tricky things like end the thread.  */
	for (rh = &thread->handlers; *rh; rh = &(*rh)->next)
		/* */ ;
	if (rh != &thread->special_handler.next) {
		*rh = &thread->special_handler;
	}
	/*
	 * Temporarily undepress, so target has
	 * a chance to do locking required to
	 * block itself in special_handler().
	 */
	if (thread->depress_priority >= 0) {
		thread->priority = thread->depress_priority;
		/* Use special value -2 to indicate need
		 * to redepress priority in special_handler
		 * as thread blocks
		 */
		thread->depress_priority = -2;
		compute_priority(thread, FALSE);
	}
	act_set_apc(thread);
}

/*
 * Thread control support routines internal to this file:
 */

/*
 * act_execute_returnhandlers()	- does just what the name says
 *
 * This is called by system-dependent code when it detects that
 * thread->handlers is non-null while returning into user mode.
 */
void act_execute_returnhandlers(
	void)
{
	spl_t		s;
	thread_t	thread = current_thread();

#if	MACH_ASSERT
	if (watchacts & WA_ACT_HDLR)
		printf("execute_rtn_hdlrs: thread=%p\n", thread);
#endif	/* MACH_ASSERT */

	s = splsched();
	act_clr_apc(thread);
	spllo();
	while (1) {
		ReturnHandler *rh;

		/* Grab the next returnhandler */
		thread_mutex_lock(thread);
		(void)splsched();
		thread_lock(thread);
		rh = thread->handlers;
		if (!rh) {
			thread_unlock(thread);
			splx(s);
			thread_mutex_unlock(thread);
			return;
		}
		thread->handlers = rh->next;
		thread_unlock(thread);
		spllo();
		thread_mutex_unlock(thread);

#if	MACH_ASSERT
		if (watchacts & WA_ACT_HDLR)
		    printf( (rh == &thread->special_handler) ?
			"\tspecial_handler\n" : "\thandler=%p\n",
				    rh->handler);
#endif	/* MACH_ASSERT */

		/* Execute it */
		(*rh->handler)(rh, thread);
	}
}

/*
 * special_handler	- handles suspension, termination.  Called
 * with nothing locked.  Returns (if it returns) the same way.
 */

/*
 * #603: page faults from ring 3 a thread may resolve between thread_suspend()
 * asking it to stop and the stop: the one in progress, and one more if the
 * asking landed after its return had looked.
 */
#define	SUSPEND_LATE_FAULTS	2

void
special_handler(
	ReturnHandler	*rh,
	thread_t	thread)
{
	spl_t		s;

	thread_mutex_lock(thread);
#if	MACH_ASSERT
	if (watchacts & WA_ACT_HDLR)
	    printf("\t\tspecial_handler(thread=%p(%ld))\n", thread,
				thread->ref_count);
#endif	/* MACH_ASSERT */

	s = splsched();

	/*
	 * If someone has terminated this thread, it ends here.
	 *
	 * Every blocking crossing arrives here: exception_raise() waiting for
	 * a debugger's reply, a user thread asleep in mach_msg, a device
	 * read.  All of them are reachable from ring 3 by a task holding a
	 * thread port, so this is what a user program can ask for on purpose
	 * (#475).
	 */
	if (!thread->active) {
		splx(s);
		thread_mutex_unlock(thread);
		thread_terminate_self();
		/*NOTREACHED*/
		panic("special_handler: a thread came back from its own end (#475)");
	}

	thread_lock(thread);
	thread->state &= ~TH_ABORT;	/* clear any aborts */
	thread_unlock(thread);
	splx(s);

	/*
	 * If we're suspended, go to sleep and wait for someone to wake us up.
	 */
	if (thread->suspend_count) {
		/*
		 * 🔑 #603: how long the STOP took, counted in page faults from
		 * ring 3 since thread_suspend() asked for it.  A thread that
		 * lives in faults takes the stop at the next one's return
		 * (trap_take_ast), so a count past a few is a return that did
		 * not look.  What a count from user space adds on top of this
		 * -- the time before the asking -- is the asker's, not the
		 * stop's, and this line keeps the two apart.
		 */
		if (thread->stop_asked) {
			unsigned int	late = thread->user_faults -
					       thread->stop_asked_at;

			thread->stop_asked = FALSE;
			if (late > SUSPEND_LATE_FAULTS)
				printf("thread_suspend: thread %p resolved "
				       "%u page faults from ring 3 between the "
				       "stop being asked and the stop -- WRONG "
				       "(#603)\n", thread, late);
		}
		if( thread->handlers == NULL ) {
			assert_wait((event_t)&thread->suspend_count, TRUE);
			thread_mutex_unlock(thread);
			thread_block_at(SAFE_SUSPENDED);
			thread_mutex_lock(thread);
		}

		/*
		 * If we're still (or again) suspended, go to sleep again
		 * after executing any new handlers that may have appeared.
		 */
		if (thread->suspend_count)
			install_special_handler(thread);
	}

	/*
	 * Not suspended, or no longer: the depression that
	 * install_special_handler() put aside, for us to get here soon, is
	 * restored.  Also if we were let go before we got here, and had no need
	 * to sleep (#1192): a thread stopped in a call, for its state to be
	 * read, went on at its full priority for the rest of its depression.
	 */
	if (thread->suspend_count == 0) {
		s = splsched();
		thread_lock(thread);
		if (thread->depress_priority == -2) {
			thread->depress_priority = thread->priority;
			thread->priority = DEPRESSPRI;
			thread->sched_pri = DEPRESSPRI;
		}
		thread_unlock(thread);
		splx(s);
	}

	thread_mutex_unlock(thread);
}

/*
 * Try to nudge a thread into executing its returnhandler chain.
 * Ensures that the thread will execute its returnhandlers
 * before it next executes any of its user-level code.
 *
 * ⚠️ "Next" counts from when its processor hears of it (#925).  A thread in
 * user mode on another processor runs on until the interrupt act_set_apc()
 * sends there arrives -- and until #925 nothing was sent, so it ran on until
 * that processor's tick.
 *
 * Called with the thread's mutex held.  Returns same way.
 */
void
nudge(thread_t	thread)
{
#if	MACH_ASSERT
	if (watchacts & WA_ACT_HDLR)
	    printf("\tthread %p: nudge(%p)\n", current_thread(), thread);
#endif	/* MACH_ASSERT */

	/*
	 * If it's suspended, wake it up.
	 * This should nudge it even on another CPU.
	 */
	thread_wakeup((event_t)&thread->suspend_count);

	/*
	 * #361: the wakeup above only reaches a thread that is
	 * already parked in TH_WAIT on &suspend_count.  An embryo
	 * that gets resumed BEFORE it ever ran its park (still in
	 * pure TH_SUSP, never executed a user instruction) is deaf
	 * to it, and nothing ever retries: bootstrap's main thread,
	 * ush and a dozen kernel threads were lost this way on every
	 * boot (12/1002 resumes measured).  On the release side
	 * (count just hit zero) run the thread_unstop() path too:
	 * for a stopped-but-never-parked thread it clears TH_SUSP
	 * and setruns it -- the missing start; it is a no-op when
	 * TH_SUSP is clear and does the normal release/wake_active
	 * dance when the thread is parked.  Hold-side nudges keep
	 * count > 0 and are unaffected.
	 */
	if (thread->suspend_count == 0)
		thread_unstop(thread);
}

/*
 * Update a thread that belongs to a task created via kernel_task_create().
 */
void
act_user_to_kernel(
	thread_t	thread)
{
	pcb_user_to_kernel(thread);
	thread->kernel_loading = TRUE;
}

/*
 * Already locked: thread->task, and thread_mutex_lock()'s lock
 *
 * Take a thread off its task's list, and prepare it to terminate
 * itself.
 */
kern_return_t
act_disable_task_locked(
	thread_t	thread)
{
	task_t		task = thread->task;

#if	MUTEX_OWNER_TRACK
	/* #414: the comment above was a promise, and one caller did not keep it */
	assert(thread->mutex.own_thr == (vm_offset_t) current_thread());
#endif	/* MUTEX_OWNER_TRACK */

#if	MACH_ASSERT
	if (watchacts & WA_EXIT) {
		printf("thread %p: act_disable_tl(thread=%p(%ld))%sactive task=%p(%d)\n",
			       current_thread(), thread, thread->ref_count,
			       (thread->active ? " " : " !"),
			       thread->task, thread->task? thread->task->ref_count : 0);
		(void) dump_act(thread);
	}
#endif	/* MACH_ASSERT */
	if (thread->task_threads.next) {
		/* Unlink the thread from the task's list of threads,
		 * so it doesn't appear in calls to task_threads and such.
		 * The thread still keeps its ref on the task, however.
		 */
		mutex_lock(&task->thread_list_lock);
		queue_remove(&task->threads, thread, thread_t, task_threads);
		thread->task_threads.next = 0;

		task->thread_count--;

#if	THREAD_SWAPPER
		/*
		 * Thread is supposed to be unswappable by now...
		 */
		assert(thread->swap_state == TH_SW_UNSWAPPABLE ||
		       !thread_swap_unwire_stack);
#endif	/* THREAD_SWAPPER */
		task->res_thread_count--;
		mutex_unlock(&task->thread_list_lock);

		/* This will allow no more control ops on this thread. */
		thread->active = 0;

		/* Clean-up any ulocks that are still owned by the thread
		 * (acquired but not released or handed-off).
		 */
		act_ulock_release_all(thread);

		/* When the special_handler gets executed,
		 * it will see the terminated condition and exit
		 * immediately.
		 */
		install_special_handler(thread);

		/* If the target happens to be suspended,
		 * give it a nudge so it can exit.
		 */
		if (thread->suspend_count)
			nudge(thread);
	}

	return(KERN_SUCCESS);
}

typedef struct GetSetState {
	struct ReturnHandler rh;
	int flavor;
	void *state;
	int *pcount;
	int result;
} GetSetState;

/* Local Forward decls */
kern_return_t get_set_state(
			thread_t thread, int flavor,
			thread_state_t state, int *pcount,
			void (*handler)(ReturnHandler *rh, thread_t thread));
void get_state_handler(ReturnHandler *rh, thread_t thread);
void set_state_handler(ReturnHandler *rh, thread_t thread);

/*
 * get_set_state(thread ...)
 *
 * General code to install g/set_state handler.
 * Called with the thread's mutex held, which it lets go of.
 */
kern_return_t
get_set_state(thread_t thread, int flavor, thread_state_t state, int *pcount,
			void (*handler)(ReturnHandler *rh, thread_t thread))
{
	GetSetState gss;
	spl_t s;

	/* Initialize a small parameter structure */
	gss.rh.handler = handler;
	gss.flavor = flavor;
	gss.state = state;
	gss.pcount = pcount;
	gss.result = KERN_ABORTED;	/* iff wait below is interrupted */

	/* Add it to the thread's return handler list */
	gss.rh.next = thread->handlers;
	thread->handlers = &gss.rh;

	/*
	 * Under the thread's lock, as act_set_apc() is called everywhere else:
	 * it is what makes the processor that function reads the right one.
	 */
	s = splsched();
	thread_lock(thread);
	act_set_apc(thread);
	thread_unlock(thread);
	splx(s);

#if	MACH_ASSERT
	if (watchacts & WA_ACT_HDLR) {
	    printf("thread %p: get_set_state(thread=%p flv=%x state=%p ptr@%p=%x)",
		    current_thread(), thread, flavor, state,
		    pcount, (pcount ? *pcount : 0));
	    printf((handler == get_state_handler ? "get_state_hdlr\n" :
		    (handler == set_state_handler ? "set_state_hdlr\n" :
			"hndler=%p\n")), handler); 
	}
#endif	/* MACH_ASSERT */

	assert(thread != current_thread());
	for (;;) {
		nudge(thread);
		/*
		 * Wait must be interruptible to avoid deadlock (e.g.) with
		 * task_suspend() when caller and target of get_set_state()
		 * are in same task.
		 */
		assert_wait((event_t)&gss, TRUE);
		thread_mutex_unlock(thread);
		thread_block();	/* block self */
		if (gss.result != KERN_ABORTED)
			break;
		if (current_thread()->handlers)
			act_execute_returnhandlers();
		thread_mutex_lock(thread);
	}

#if	MACH_ASSERT
	if (watchacts & WA_ACT_HDLR)
	    printf("thread %p: get_set_state returns %x\n",
			    current_thread(), gss.result);
#endif	/* MACH_ASSERT */

	return gss.result;
}

void
set_state_handler(ReturnHandler *rh, thread_t thread)
{
	GetSetState *gss = (GetSetState*)rh;

#if	MACH_ASSERT
	if (watchacts & WA_ACT_HDLR)
		printf("thread %p: set_state_handler(rh=%p,thread=%p)\n",
			current_thread(), rh, thread);
#endif	/* MACH_ASSERT */

	gss->result = act_machine_set_state(thread, gss->flavor,
						gss->state, *gss->pcount);
	thread_wakeup((event_t)gss);
}

void
get_state_handler(ReturnHandler *rh, thread_t thread)
{
	GetSetState *gss = (GetSetState*)rh;

#if	MACH_ASSERT
	if (watchacts & WA_ACT_HDLR)
		printf("thread %p: get_state_handler(rh=%p,thread=%p)\n",
			current_thread(), rh, thread);
#endif	/* MACH_ASSERT */

	gss->result = act_machine_get_state(thread, gss->flavor,
			gss->state, 
			(mach_msg_type_number_t *) gss->pcount);
	thread_wakeup((event_t)gss);
}

kern_return_t
act_get_state_locked(thread_t thread, int flavor, thread_state_t state,
					mach_msg_type_number_t *pcount)
{
#if	MACH_ASSERT
    if (watchacts & WA_ACT_HDLR)
	printf("thread %p: act_get_state_L(thread=%p,flav=%x,st=%p,pcnt@%p=%x)\n",
		current_thread(), thread, flavor, state, pcount,
		(pcount? *pcount : 0));
#endif	/* MACH_ASSERT */

    return(get_set_state(thread, flavor, state, (int*)pcount, get_state_handler));
}

kern_return_t
act_set_state_locked(thread_t thread, int flavor, thread_state_t state,
					mach_msg_type_number_t count)
{
#if	MACH_ASSERT
    if (watchacts & WA_ACT_HDLR)
	printf("thread %p: act_set_state_L(thread=%p,flav=%x,st=%p,pcnt@%x=%x)\n",
		current_thread(), thread, flavor, state, count, count);
#endif	/* MACH_ASSERT */

    return(get_set_state(thread, flavor, state, (int*)&count, set_state_handler));
}

kern_return_t
act_set_state(thread_t thread, int flavor, thread_state_t state,
					mach_msg_type_number_t count)
{
    if (thread == THREAD_NULL || thread == current_thread())
	    return(KERN_INVALID_ARGUMENT);

    thread_mutex_lock(thread);
    return(act_set_state_locked(thread, flavor, state, count));
}

kern_return_t
act_get_state(thread_t thread, int flavor, thread_state_t state,
					mach_msg_type_number_t *pcount)
{
    if (thread == THREAD_NULL || thread == current_thread())
	    return(KERN_INVALID_ARGUMENT);

    thread_mutex_lock(thread);
    return(act_get_state_locked(thread, flavor, state, pcount));
}

/*
 * These two should be called at splsched()
 * Set/clear indicator to run APC (layered on ASTs)
 *
 * 🔴 AND THE SETTING REACHES THE PROCESSOR THE THREAD RUNS ON (#925).
 *
 * The bit goes into the thread, and a return to user mode reads its own
 * processor's need_ast[], so the bit means nothing to a running thread until
 * something copies it across: ast_propagate() below for the caller itself,
 * ast_check() on the processor of any other.  Nothing asked that
 * processor, so only its tick did, every 10 ms.  A thread running in user mode
 * there ran on with the stop pending, and an abort was answered by its next
 * wait, whenever that came, ending at once with KERN_SUCCESS: act_test [56],
 * at four processors, 300 rounds in 300.  cause_ast_check() asks, as
 * thread_wait() does.
 *
 * ⚠️ With the thread's lock held, which is what makes last_processor the
 * right processor: thread_invoke() writes it under that lock before
 * ast_context() reads the thread's bits, so a switch-in either comes after
 * this and reads the bit, or came before and is the processor asked.  Not this
 * processor: a thread that last ran here and is not its caller is on a run
 * queue, and its switch-in reads the bit.
 */
void
act_set_apc(thread_t thread)
{
#if	NCPUS > 1
	processor_t	processor;
#endif	/* NCPUS > 1 */

	thread_ast_set(thread, AST_APC);
	if (thread == current_thread()) {
		mp_disable_preemption();
		ast_propagate(thread, cpu_number());
		mp_enable_preemption();
		return;
	}
#if	NCPUS > 1
	if (!(thread->state & TH_RUN))
		return;
	processor = thread->last_processor;
	if (processor != PROCESSOR_NULL && processor != current_processor())
		cause_ast_check(processor);
#endif	/* NCPUS > 1 */
}

void
act_clr_apc(thread_t thread)
{
	thread_ast_clear(thread, AST_APC);
}

void
act_ulock_release_all(thread_t thread)
{
	ulock_t	ulock;

	while (!queue_empty(&thread->held_ulocks)) {
		ulock = (ulock_t) queue_first(&thread->held_ulocks);
		(void) lock_make_unstable(ulock, thread);
		(void) lock_release_internal(ulock, thread);
	}
}
