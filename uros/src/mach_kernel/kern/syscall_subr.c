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
 * Revision 2.10.3.1  92/03/28  10:10:31  jeffreyh
 * 	Pick up changes from MK71
 * 	[92/03/20  13:17:45  jeffreyh]
 * 
 * Revision 2.11  92/02/19  16:06:53  elf
 * 	Change calls to compute_priority.
 * 	[92/01/19            rwd]
 * 	Changed thread_depress_priority to not schedule a timeout when
 * 	time is 0.
 * 	[92/01/10            rwd]
 * 
 * Revision 2.10  91/07/31  17:48:19  dbg
 * 	Fix timeout race.
 * 	[91/07/30  17:05:37  dbg]
 * 
 * Revision 2.9  91/05/18  14:33:47  rpd
 * 	Changed to use thread->depress_timer.
 * 	[91/03/31            rpd]
 * 
 * Revision 2.8  91/05/14  16:47:24  mrt
 * 	Correcting copyright
 * 
 * Revision 2.7  91/05/08  12:48:54  dbg
 * 	Add volatile declarations.
 * 	Removed history for non-existent routines.
 * 	[91/04/26  14:43:58  dbg]
 * 
 * Revision 2.6  91/03/16  14:51:54  rpd
 * 	Renamed ipc_thread_will_wait_with_timeout
 * 	to thread_will_wait_with_timeout.
 * 	[91/02/17            rpd]
 * 	Added swtch_continue, swtch_pri_continue, thread_switch_continue.
 * 	[91/01/17            rpd]
 * 
 * Revision 2.5  91/02/05  17:29:34  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:18:14  mrt]
 * 
 * Revision 2.4  91/01/08  15:17:15  rpd
 * 	Added continuation argument to thread_run.
 * 	[90/12/11            rpd]
 * 	Added continuation argument to thread_block.
 * 	[90/12/08            rpd]
 * 
 * Revision 2.3  90/11/05  14:31:36  rpd
 * 	Restored missing multiprocessor untimeout failure code.
 * 	[90/10/29            rpd]
 * 
 * Revision 2.2  90/06/02  14:56:17  rpd
 * 	Updated to new scheduling technology.
 * 	[90/03/26  22:19:48  rpd]
 * 
 * Revision 2.1  89/08/03  15:52:39  rwd
 * Created.
 * 
 *  3-Aug-88  David Golub (dbg) at Carnegie-Mellon University
 *	Removed all non-MACH code.
 *
 *  6-Dec-87  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Removed old history.
 *
 * 19-Jun-87  David Black (dlb) at Carnegie-Mellon University
 *	MACH_TT: boolean for swtch and swtch_pri is now whether there is
 *	other work that the kernel could run instead of this thread.
 *
 *  7-May-87  David Black (dlb) at Carnegie-Mellon University
 *	New versions of swtch and swtch_pri for MACH_TT.  Both return a
 *	boolean indicating whether a context switch was done.  Documented.
 *
 * 31-Jul-86  Rick Rashid (rfr) at Carnegie-Mellon University
 *	Changed TPswtch_pri to set p_pri to 127 to make sure looping
 *	processes which want to simply reschedule do not monopolize the
 *	cpu.
 *
 *  3-Jul-86  Fil Alleva (faa) at Carnegie-Mellon University
 *	Added TPswtch_pri().  [Added to Mach, 20-jul-86, mwyoung.]
 *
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

#include <cpus.h>

#include <mach/boolean.h>
#include <mach/thread_switch.h>
#include <ipc/ipc_port.h>
#include <ipc/ipc_space.h>
#include <kern/counters.h>
#include <kern/etap_macros.h>
#include <kern/ipc_kobject.h>
#include <kern/processor.h>
#include <kern/sched.h>
#include <kern/sched_prim.h>
#include <kern/ipc_sched.h>
#include <kern/spl.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/time_out.h>
#include <kern/ast.h>
#include <mach/policy.h>

#include <kern/syscall_subr.h>
#include <mach/mach_host_server.h>
#include <mach/mach_syscalls.h>

/* Forwards */
void	thread_depress_priority(
		thread_t		thread,
		mach_msg_timeout_t	depress_time);

/*
 *	swtch and swtch_pri both attempt to context switch (logic in
 *	thread_block no-ops the context switch if nothing would happen).
 *	A boolean is returned that indicates whether there is anything
 *	else runnable.
 *
 *	This boolean can be used by a thread waiting on a
 *	lock or condition:  If FALSE is returned, the thread is justified
 *	in becoming a resource hog by continuing to spin because there's
 *	nothing else useful that the processor could do.  If TRUE is
 *	returned, the thread should make one more check on the
 *	lock and then be a good citizen and really suspend.
 */

boolean_t
swtch(void)
{
	register processor_t	myprocessor;
	boolean_t		retval;

#if	NCPUS > 1
	mp_disable_preemption();
	myprocessor = current_processor();
	if (myprocessor->runq.count == 0 &&
	    myprocessor->processor_set->runq.count == 0) {
		mp_enable_preemption();
		return(FALSE);
	}
	mp_enable_preemption();
#endif	/* NCPUS > 1 */

	counter(c_swtch_block++);
	thread_block((void (*)(void))0);
	mp_disable_preemption();
	myprocessor = current_processor();
	retval = (
#if	NCPUS > 1
	       myprocessor->runq.count > 0 ||
#endif	/*NCPUS > 1*/
	       myprocessor->processor_set->runq.count > 0);
	mp_enable_preemption();
	return retval;
}


boolean_t
swtch_pri(
	  int pri)
{
	register thread_t	thread = current_thread();
	register processor_t	myprocessor;
	boolean_t		retval;

#ifdef	lint
	pri++;
#endif	/* lint */

#if	NCPUS > 1
	mp_disable_preemption();
	myprocessor = current_processor();
	if (myprocessor->runq.count == 0 &&
	    myprocessor->processor_set->runq.count == 0) {
		mp_enable_preemption();
		return(FALSE);
	}
	mp_enable_preemption();
#endif	/* NCPUS > 1 */

	/*
	 *	XXX need to think about depression duration.
	 *	XXX currently using min quantum -- in milliseconds, which is
	 *	what thread_depress_priority() takes: min_quantum is ticks,
	 *	ten of them, and given as it was it depressed for one (#787).
	 */
	thread_depress_priority(thread, min_quantum * 1000 / hz);

	counter(c_swtch_pri_block++);
	thread_block((void (*)(void))0);

	if (thread->depress_priority != -1)
		(void) thread_depress_abort(thread->top_act);
	mp_disable_preemption();
	myprocessor = current_processor();
	retval = (
#if	NCPUS > 1
	       myprocessor->runq.count > 0 ||
#endif	/*NCPUS > 1*/
	       myprocessor->processor_set->runq.count > 0);
	mp_enable_preemption();
	return retval;
}

extern int hz;

/*
 *	thread_switch:
 *
 *	Context switch.  User may supply thread hint.
 *
 *	Fixed priority threads that call this get what they asked for
 *	even if that violates priority order.
 */
kern_return_t
syscall_thread_switch(
	mach_port_t		thread_name,
	int			option,
	mach_msg_timeout_t	option_time)
{
    register thread_t		cur_thread = current_thread();
    register processor_t	myprocessor;
    ipc_port_t			port;
    int				did_handoff = 0;

    /*
     *	Process option.
     */
    switch (option) {
	case SWITCH_OPTION_NONE:
	    /*
	     *	Nothing to do.
	     */
	    break;

	case SWITCH_OPTION_DEPRESS:
	case SWITCH_OPTION_IDLE:
	    /*
	     *	Depress priority or go idle for a given time.
	     */
	    thread_depress_priority(cur_thread, option_time);
	    break;

	case SWITCH_OPTION_WAIT:
	    /*
	     * #599: declared below, once the hint is dealt with.  The hint
	     * path takes the space's lock, the port's mutex and the
	     * activation's lock, any of which can sleep, and a thread that
	     * sleeps with its own wait declared loses it to the lock's wakeup
	     * -- and, with the preemption level that declaration now raises,
	     * raises it a second time and gives it back once.
	     */
	    break;

	default:
	    return(KERN_INVALID_ARGUMENT);
    }
    
    /*
     *	Check and use thr_act hint if appropriate.
     */
    if ((thread_name != 0) &&
	(ipc_port_translate_send(cur_thread->top_act->task->itk_space,
				 thread_name, &port) == KERN_SUCCESS)) {
	    register thread_act_t thr_act;

	    /*
	     *	Get corresponding thread.
	     *
	     * #889: the port comes locked, and the order is act_lock(), then
	     * ip_lock().  A thread that held the port here while it waited for
	     * the activation, and one going the other way, in mach_thread_self()
	     * or thread_terminate(), slept for ever.  convert_port_to_act()
	     * asks whether the port is a live thread's, and leaves nothing
	     * locked and a reference on the activation.
	     */
	    ip_reference(port);
	    ip_unlock(port);
	    thr_act = convert_port_to_act(port);
	    ipc_port_release(port);

	    if (thr_act != THR_ACT_NULL) {
			register thread_t thread;
			register int s;

			/*
			 *	Check if the thread is in the right pset. Then
			 *	pull it off its run queue.  If it
			 *	doesn't come, then it's not eligible.
			 */
			thread = act_lock_thread(thr_act);
			if (thread) {
				s = splsched();
				thread_lock(thread);
				/*
				 * #787: and not bound, asked before rem_runq(),
				 * which takes a thread off any queue -- another
				 * processor's local one included -- for
				 * thread_run() to run it wherever this thread is
				 * by then.  Not even one bound to this processor:
				 * this thread can be moved between the splx()
				 * below and thread_run(), and nothing holds it
				 * here.  The class of #615; a bound hint gets the
				 * plain block below instead.
				 */
				if (thread &&
					(thread->processor_set == cur_thread->processor_set) &&
					(thread->bound_processor == PROCESSOR_NULL) &&
					(rem_runq(thread) != RUN_QUEUE_NULL)) {
					/*
					 *	Hah, got it!!
					 */
					thread_unlock(thread);
					splx(s);
					/*
					 * With the lock held, so as not to sleep
					 * on it with a thread off every queue.
					 * Not the last: a thread holds its own.
					 */
					act_locked_act_deallocate(thr_act);
					act_unlock_thread(thr_act);
					/* XXX thread might disappear on us now? */
					if ( (thread->policy == POLICY_FIFO) ||
						 (thread->policy == POLICY_RR) ) {
						mp_disable_preemption();
						myprocessor = current_processor();
						myprocessor->quantum = thread->unconsumed_quantum;
						myprocessor->first_quantum = TRUE;
						mp_enable_preemption();
					}
					counter(c_thread_switch_handoff++);
					if (option == SWITCH_OPTION_WAIT)
						thread_will_wait_with_timeout(
							cur_thread, option_time);
					/*
					 * 🔴 AST_QUANTUM, so that this thread goes
					 * to the TAIL of its run queue, as the
					 * thread_block_reason() below puts it when
					 * there is no hint (#889).  It gave the rest
					 * of its quantum away; with reason 0,
					 * thread_dispatch() took it for a thread
					 * preempted by a better one and put it at the
					 * HEAD.  At one processor a thread that hands
					 * off to a spinner in a loop was then always
					 * the next to run when the spinner's quantum
					 * ended, and every other thread at its
					 * priority waited for ever: act_test [48],
					 * whose killer never came back to end the
					 * spinner, stopped a boot of entry 37 at
					 * -smp 1 under TCG for 20 minutes.
					 */
					thread_run((void(*)(void))SAFE_THR_DEPRESS,
						   thread, AST_QUANTUM);

					did_handoff = 1;
				} else {
				thread_unlock(thread);
				splx(s);
				}
			}
			if (!did_handoff) {
				act_unlock_thread(thr_act);
				act_deallocate(thr_act);
			}
	    }
    }

    /*
     *	No handoff hint supplied, or hint was wrong.  Call thread_block() in
     *	hopes of running something else.  If nothing else is runnable,
     *	thread_block will detect this.  WARNING: thread_switch with no
     *	option will not do anything useful if the thread calling it is the
     *	highest priority thread (can easily happen with a collection
     *	of timesharing threads).
     */
    if (!did_handoff) {
    if (option == SWITCH_OPTION_WAIT)
	thread_will_wait_with_timeout(cur_thread, option_time);
    mp_disable_preemption();
    myprocessor = current_processor();
#if	NCPUS > 1
    /*
     * #460: the "nothing else is runnable, so don't bother blocking"
     * shortcut is only sound while THIS thread is still runnable.
     *
     * SWITCH_OPTION_WAIT has just called thread_will_wait_with_timeout(),
     * which sets TH_WAIT and arms the timer.  Skipping the block then
     * returns to user space with TH_WAIT still set -- and the
     * reset_timeout_check() a few lines below immediately disarms the timer
     * that was the only thing left to wake it.  The thread keeps running,
     * marked asleep, until the first AST after that: i386_astintr ->
     * ast_taken -> thread_block_reason then parks it for good, with
     * wait_event == NO_EVENT and no continuation, so nothing can ever wake
     * it again.
     *
     * That is the late wedge of #460.  It struck at a different test every
     * time because the park happens wherever the next AST lands, not where
     * the thread_switch was: kernel242_test calls this once in
     * wait_for_quiet_boot() and was then found blocked -- with its main
     * thread alive and TH_WAIT set -- somewhere in the tests that followed.
     *
     * So take the shortcut only when the caller did not ask to wait.
     */
    if (option == SWITCH_OPTION_WAIT ||
	myprocessor->processor_set->runq.count > 0 ||
	myprocessor->runq.count > 0)
#endif	/* NCPUS > 1 */
    {
	counter(c_thread_switch_block++);
	myprocessor->first_quantum = FALSE;
	mp_enable_preemption();
	thread_block_reason((void (*)(void))SAFE_THR_DEPRESS, AST_QUANTUM);
    }
#if	NCPUS > 1
    else {
	mp_enable_preemption();
    }
#endif	/* NCPUS > 1 */

    }
    if (option == SWITCH_OPTION_WAIT)
	thread_timer_cancel(cur_thread);

    /*
     *  Restore depressed priority unless we just did a SWITCH_OPTION_IDLE.
     */
    if (cur_thread->depress_priority != -1) {
	if (option != SWITCH_OPTION_IDLE)
	    (void) thread_depress_abort(cur_thread->top_act);
    } else {
	if (option == SWITCH_OPTION_IDLE)
	    return(KERN_ABORTED);
    }
    return(KERN_SUCCESS);
}

/*
 *	thread_depress_priority
 *
 *	Depress thread's priority to lowest possible for specified period.
 *	Intended for use when thread wants a lock but doesn't know which
 *	other thread is holding it.  As with thread_switch, fixed
 *	priority threads get exactly what they asked for.  Users access
 *	this by the SWITCH_OPTION_DEPRESS option to thread_switch.  A Time
 *      of zero will result in no timeout being scheduled.
 */
void
thread_depress_priority(
	register thread_t	thread,
	mach_msg_timeout_t	depress_time)
{
    uint64_t	ns;
    spl_t	s;

    /* #1025: the milliseconds as nanoseconds, no longer ticks and one more */
    ns = (uint64_t) depress_time * 1000000;

    s = splsched();
    thread_lock(thread);

    /*
     *	If thread is already depressed, override previous depression.
     */
    (void) callout_stop(&thread->depress_timer);

    /*
     * If we haven't already saved the priority to be restored
     * (depress_priority), then save it (this case can happen when a thread
     * does a SWITCH_OPTION_IDLE).
     */
    if (thread->depress_priority < 0)
      thread->depress_priority = thread->priority;

    /* Set the thread's priority to the DEPRESSPRI so that it runs last. */
    thread->priority = DEPRESSPRI;
    assert(thread->runq == RUN_QUEUE_NULL);
    thread->sched_pri = DEPRESSPRI;
    /*
     * #1025: on this processor's callout queue, its end run by the
     * processor's softclock thread: it gives a priority back and makes no
     * thread runnable, so it is not one for the clock's interrupt.
     */
    if (ns != 0)
	(void) callout_reset_on(&thread->depress_timer, ns, 0,
				(callout_func_t *) thread_depress_timeout,
				thread, cpu_number(), 0);

    thread_unlock(thread);

    ETAP_PROBE_DATA(ETAP_P_DEPRESSION, EVENT_BEGIN, thread, 0, 0);

    splx(s);
}	

/*
 *	thread_depress_timeout:
 *
 *	Timeout routine for priority depression.
 */
void
thread_depress_timeout(
	register thread_t thread)
{
    spl_t s;
    etap_data_t	probe_data;


    ETAP_DATA_LOAD(probe_data[0], 0);
    ETAP_PROBE_DATA(ETAP_P_DEPRESSION,
		    EVENT_END,
		    thread,
		    &probe_data,
		    ETAP_DATA_ENTRY);

    s = splsched();
    thread_lock(thread);

    /*
     * #1025: FreeBSD's idiom for a callout without a lock of its own, as
     * thread_timeout() has it: set again since it fired (pending) is a later
     * depression's, and stopped (not active) is one an abort ended.
     */
    if (callout_pending(&thread->depress_timer) ||
	!callout_active(&thread->depress_timer)) {
	thread_unlock(thread);
	splx(s);
	return;
    }
    callout_deactivate(&thread->depress_timer);

    /*
     *	If we lose a race with thread_depress_abort,
     *	then depress_priority might be -1.
     */

    if (thread->depress_priority >= 0) {
	/*
	 * Don't reschedule immediately the thread since the currently
	 * scheduled ones may own resources that it may want to acquire.
	 */
	thread->priority = thread->depress_priority;
	thread->depress_priority = -1;
	compute_priority(thread, FALSE);

    } else if (thread->depress_priority == -2) {
	/* Thread was temporarily undepressed by thread_suspend, to
	 * be redepressed in special_handler as it blocks.  We need to
	 * prevent special_handler from redepressing it, since depression
	 * has timed out:
	 */
	thread->depress_priority = -1;
    }

    thread_unlock(thread);
    /*
     * #1025: no reference to give back.  #787 section 11 had this timer hold
     * one, so that a thread terminated as its depression ran out was not
     * freed before this ran; thread_deallocate() now drains the timer before
     * the thread is freed, which keeps the same promise without one.
     */
    splx(s);
}

/*
 *	thread_depress_abort:
 *
 *	Prematurely abort priority depression if there is one.
 */
kern_return_t
thread_depress_abort(
	register thread_act_t	thr_act)
{
    kern_return_t		kr;
    thread_t			thread;

    if (thr_act == THR_ACT_NULL)
	return(KERN_INVALID_ARGUMENT);
    thread = act_lock_thread(thr_act);

    /* if activation is terminating, this operation is not meaningful */
    if (!thr_act->active) {
	act_unlock_thread(thr_act);
	return(KERN_TERMINATED);
    }

    if (thread == THREAD_NULL) {
	act_unlock_thread(thr_act);
	return(KERN_INVALID_ARGUMENT);
    }

    kr = thread_depress_abort_fast(thread);
    act_unlock_thread(thr_act);
    return(kr);
}

/*
 * Actually abort depressed priority of thread.
 *
 * Called with all thread-related locks for thread held (see
 * act_lock_thread()).
 */
kern_return_t
thread_depress_abort_fast(
    thread_t			thread)
{
    spl_t			s;
    etap_data_t			probe_data;
    kern_return_t 		kr = KERN_SUCCESS;


    ETAP_DATA_LOAD(probe_data[0], 1);
    ETAP_PROBE_DATA(ETAP_P_DEPRESSION,
		    EVENT_END,
		    thread,
		    &probe_data,
		    ETAP_DATA_ENTRY);

    /*
     *	Only restore priority if thread is depressed.
     */
    s = splsched();
    thread_lock(thread);
    if (thread->depress_priority >= 0) {
	(void) callout_stop(&thread->depress_timer);
	thread->priority = thread->depress_priority;
	thread->depress_priority = -1;
	compute_priority(thread, TRUE);
    } else if (thread->depress_priority == -2) {
	(void) callout_stop(&thread->depress_timer);
	thread->depress_priority = -1;
	compute_priority(thread, TRUE);
    } else
	kr = KERN_NOT_DEPRESSED;
    thread_unlock(thread);
    splx(s);

    return (kr);
}

/*
 *	mach_null
 *
 *	No-op system call.  Returns immediately.
 *	Used to measure the raw cost of a kernel trap (SYSENTER/SYSEXIT
 *	round-trip) without any kernel work.
 *  Used by ipc_bench to measure the cost of a null syscall.
 */
kern_return_t
mach_null(void)
{
	return KERN_SUCCESS;
}

/*
 *	mach_print
 *
 *	Display a null-terminated character string on the kernel console.
 *	This system call is a debugging/benchmarking tool that bypasses
 *	the IPC subsystem entirely.
 *  Used by ipc_bench to measure the cost of a syscall that does some work 
 *  in the kernel (printing a string) without IPC overhead.
 */
/*
 * ⚠️ COPIED IN, not walked in place.
 *
 * This was `printf("%s", s)' with a pointer the USER supplied, which means the
 * kernel walks a string in a task's address space while printf already holds
 * the console lock.  When that page is not resident the fault arrives inside
 * printf, and the fault handler wants to block -- with the lock held.  The
 * machine goes quiet, with no report, because the thing that would report it is
 * what is stuck.
 *
 * It survived on i386 because its one caller is ipc_bench, whose string has
 * been touched by the program long before it asks the kernel to print it.  The
 * first caller that had not touched it was the x86-64 boot image (#411), which
 * hands over a string in a page it has only ever executed near.
 *
 * So the copy happens outside the lock, and can fault there safely.  Bounded,
 * because the length is the caller's to choose and an unbounded copy of a
 * user string is an unbounded amount of kernel stack; and terminated by hand,
 * because copyinstr() fills the buffer without promising a NUL when the string
 * is longer than it.
 *
 * A refused copy says so rather than printing nothing: an address the task does
 * not own is a fact about the caller, and silence would read as a print that
 * happened and had nothing to say.
 *
 * ── An empty string is not a refused copy ─────────────────────────────
 *
 * 🔥 That last paragraph was right and its test was wrong.  One condition
 * covered three different things --
 *
 *	if (rc != 0 || got == 0 || buf[0] == 0)
 *		printf("mach_print: could not read the string at %p ...")
 *
 * -- and only the first of them is a refused copy.  The other two are a
 * caller that asked to print nothing, which is a legal thing to ask and which
 * the kernel answered with a line saying it could not read a string it had
 * just read successfully.  `copyinstr=0' is printed IN that line and means it
 * worked.
 *
 * One i386 boot produced 16390 of them, all at the same address, filling the
 * log after the suites had finished and giving the run the appearance of
 * being busy.  Earlier logs have it too -- 5959 on 14/08, 21 on 09/08 -- so
 * it has been growing quietly for as long as anyone kept a log.
 *
 * An empty string prints as nothing.  That is not silence standing in for a
 * report; it is the report.
 *
 * ⚠️ And the refusal now names the TASK, because the address alone never
 * identified anybody: every task has its own space, so 0x08095bcc is four
 * different places in four programs, and working out which one it was meant
 * reading the symbol tables of every image in the bundle and still guessing.
 * The kernel has current_task() in its hand while it prints.
 *
 * The bound is MACH_PRINT_MAX from <mach/mach_syscalls.h>, the header the
 * libraries read too, so a caller that splits a long string splits it at the
 * size this copies (#510).
 */
void
mach_print(const char *s)
{
	char		buf[MACH_PRINT_MAX];
	vm_size_t	got = 0;
	boolean_t	rc;

	rc = copyinstr(s, buf, sizeof buf, &got);
	buf[sizeof buf - 1] = 0;

	/*
	 * Longer than the trap carries (#763).  That is a length and not an
	 * address the kernel could not read, which is what the line below said
	 * of it on x86-64: the first part goes out, and says where it was cut.
	 */
	if (rc != 0 && got == sizeof buf) {
		printf("%s [mach_print: cut at %lu bytes]\n", buf,
		       (unsigned long) (sizeof buf - 1));
		return;
	}

	if (rc != 0) {
		printf("mach_print: could not read the string at %p "
		       "(copyinstr=%d, %lu bytes) -- task %p, thread \"%s\"\n",
		       s, (int) rc, (unsigned long) got,
		       (void *) current_task(), current_thread()->name);
		return;
	}

	/*
	 * Nothing to print, so nothing is printed.  Deliberately not counted
	 * or announced: a caller is entitled to hand over an empty string, and
	 * a kernel that remarked on it would be back where this started.
	 */
	if (got == 0 || buf[0] == 0)
		return;

	printf("%s", buf);
}

/*
 *	mach_thread_set_name
 *
 *	Copy a NUL-terminated name (max 16 bytes including NUL) from
 *	user space into the current thread's shuttle.  Visible in DDB.
 */
kern_return_t
mach_thread_set_name(const char *name)
{
	thread_t	thread = current_thread();
	char		buf[sizeof thread->name];
	vm_size_t	got = 0;

	/*
	 * 🔴 copyinstr, and it was a plain dereference until #425.
	 *
	 * `name' is a pointer chosen in ring 3.  The loop that was here read
	 * it a byte at a time straight out of the kernel:
	 *
	 *	for (i = 0; i < 15 && name[i] != '\0'; i++)
	 *		thread->name[i] = name[i];
	 *
	 * On i386 that works, which is why it was written and why it survived.
	 * On x86-64 it cannot: this kernel enables SMAP (CR4.SMAP, #468), and
	 * SMAP is precisely the processor refusing kernel loads from user
	 * pages outside a stac/clac window.  The copy routines open that
	 * window; nothing else may.  pthread_test stopped on arm 16 of 23 with
	 * every processor idle, and no line printed, because the first
	 * statement of the arm was this trap.
	 *
	 * 🔑 mach_print(), thirty lines up in this same file, takes the same
	 * kind of argument and has always used copyinstr.  The pattern was
	 * here; this one function did not follow it.
	 *
	 * ⚠️ And it is not only about faulting.  A user pointer read without
	 * copyin is also unchecked: nothing said the address belonged to the
	 * caller.  copyinstr answers both at once, which is why it is the
	 * whole fix rather than a stac/clac pair around the old loop.
	 */
	if (copyinstr(name, buf, sizeof buf, &got) != 0 && got != sizeof buf)
		return KERN_INVALID_ADDRESS;

	/*
	 * A name longer than the field is cut to its fifteen characters
	 * (#763), as pthread_setname_np() cuts it before calling and as
	 * crt0 counts on.  copyinstr() refuses a string that has not ended
	 * within the buffer, on both targets, and says so with got equal to
	 * the buffer: a length, answered with the cut.  KERN_INVALID_ADDRESS
	 * stays for an address it could not read -- x86-64 gave it to a long
	 * name too, and crt0's thread went unnamed.
	 */

	buf[sizeof buf - 1] = '\0';
	bcopy(buf, thread->name, sizeof thread->name);
	return KERN_SUCCESS;
}
