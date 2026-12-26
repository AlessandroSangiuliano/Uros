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
 * Revision 2.13.5.2  92/09/15  17:23:18  jeffreyh
 * 	Add argument defines for thread_halt.
 * 	[92/08/06            dlb]
 * 
 * 	Cleanup for profiling, dont include profil.h
 * 	[92/07/24            bernadat]
 * 
 * Revision 2.13.5.1  92/02/18  19:12:48  jeffreyh
 * 	Added an optional field for measuring number
 * 	of simple locks held when MACH_LOCK_MON is on.
 * 	[91/12/06            bernadat]
 * 
 * 	New fields for profiling
 * 	(Bernard Tabib & Andrei Danes @ gr.osf.org)
 * 	[91/09/16            bernadat]
 * 
 * Revision 2.13  91/08/28  11:14:53  jsb
 * 	Added ith_seqno.
 * 	[91/08/10            rpd]
 * 
 * Revision 2.12  91/07/31  17:49:44  dbg
 * 	Consolidated interruptible, swap_state, halted into state field.
 * 	Revised state machine.
 * 	[91/07/30  17:06:37  dbg]
 * 
 * Revision 2.11  91/05/18  14:34:28  rpd
 * 	Added depress_timer.
 * 	[91/03/31            rpd]
 * 
 * 	Replaced swap_privilege with stack_privilege.
 * 	[91/03/30            rpd]
 * 
 * Revision 2.10  91/05/14  16:48:57  mrt
 * 	Correcting copyright
 * 
 * Revision 2.9  91/03/16  14:52:58  rpd
 * 	Removed ith_saved.
 * 	[91/02/16            rpd]
 * 	Added save-state fields for page faults.
 * 	[91/02/05            rpd]
 * 	Added NCPUS to active_threads declaration.
 * 	Added active_stacks.
 * 	[91/01/28            rpd]
 * 	Added swap_privilege.
 * 	[91/01/18            rpd]
 * 
 * Revision 2.8  91/02/05  17:30:34  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:19:58  mrt]
 * 
 * Revision 2.7  91/01/08  15:18:11  rpd
 * 	Added saved-state fields for exceptions.
 * 	[90/12/23            rpd]
 * 	Added swap_func.
 * 	[90/11/20            rpd]
 * 
 * Revision 2.6  90/08/27  22:04:23  dbg
 * 	Remove import of thread_modes.h (unneeded).
 * 	[90/07/17            dbg]
 * 
 * Revision 2.5  90/08/07  17:59:15  rpd
 * 	Put last_processor field under NCPUS > 1.
 * 	Removed tmp_address and tmp_object fields.
 * 	[90/08/07            rpd]
 * 
 * Revision 2.4  90/06/02  14:57:07  rpd
 * 	Converted to new IPC.
 * 	[90/03/26  22:25:34  rpd]
 * 
 * Revision 2.3  90/02/22  20:04:18  dbg
 * 	Add per-thread global VM variables (tmp_address, tmp_object).
 * 		[89/04/29	mwyoung]
 * 
 * Revision 2.2  89/09/08  11:26:59  dbg
 * 	Added simple_rpc_kmsg [rfr].  Set its size to size of
 * 	small Kmsg.  Moved all IPC data structures to end of
 * 	thread structure.
 * 	[89/08/16            dbg]
 * 
 * Revision 2.6  88/10/11  10:26:00  rpd
 * 	Added ipc_data to the thread structure.
 * 	[88/10/10  08:00:16  rpd]
 * 	
 * Revision 2.5  88/08/24  02:47:53  mwyoung
 * 	Adjusted include file references.
 * 	[88/08/17  02:24:57  mwyoung]
 * 
 *  1-Sep-88  David Black (dlb) at Carnegie-Mellon University
 *	Change all usage and delta fields to unsigned to prevent
 *	negative priorities.
 *
 * 11-Aug-88  David Black (dlb) at Carnegie-Mellon University
 *	Split exit_code field into ast and halted fields.
 *	Changed thread_should_halt() macro.
 *
 *  9-Aug-88  David Black (dlb) at Carnegie-Mellon University
 *	Replaced preempt_pri field with first_quantum.
 *
 * 19-Aug-88  David Golub (dbg) at Carnegie-Mellon University
 *	Changed 'struct pcb *' to 'pcb_t' to pry this file loose from
 *	old data structures.  Removed include of 'machine/pcb.h' - the
 *	structure definition should be moved to 'machine/thread.h'.
 *
 * Revision 2.4  88/08/06  19:22:05  rpd
 * Declare external variables as "extern".
 * Added macros ipc_thread_lock(), ipc_thread_unlock().
 * 
 * Revision 2.3  88/07/17  18:55:10  mwyoung
 * .
 * 
 * Revision 2.2.1.1  88/06/28  20:53:40  mwyoung
 * Reorganized.  Added thread_t->vm_privilege.
 * 
 * Added current_task() declaration.
 * 
 *
 *  6-Jul-88  David Golub (dbg) at Carnegie-Mellon University
 *	Remove compatibility data structures.  Add per-thread timeout
 *	element.
 *
 * 21-Jun-88  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Reorganized.  Added thread_t->vm_privilege.
 *
 *  4-May-88  David Golub (dbg) at Carnegie-Mellon University
 *	Remove vax-specific field (pcb physical address).
 *
 * 19-Apr-88  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Added current_task() declaration.
 *
 *  7-Apr-88  David Black (dlb) at Carnegie-Mellon University
 *	MACH_TIME_NEW is now standard.
 *
 *  4-Mar-88  David Black (dlb) at Carnegie-Mellon University
 *	Added usage_save and preempt_pri fields.
 *
 * 19-Feb-88  David Black (dlb) at Carnegie-Mellon University
 *	Deleted unused ticks field.  Rearranged and added MACH_TIME_NEW
 *	fields for scheduler interface.  user_ticks and system_ticks are
 *	not needed under MACH_TIME_NEW.  Change wait_time to sched_stamp.
 *
 * 21-Jan-88  David Golub (dbg) at Carnegie-Mellon University
 *	Replaced swappable boolean with swap_state field.  Swap states
 *	are defined in sys/thread_swap.h.
 *
 * 17-Jan-88  David Golub (dbg) at Carnegie-Mellon University
 *	Added declarations of new routines.
 *
 * 29-Dec-87  David Golub (dbg) at Carnegie-Mellon University
 *	Added declarations of thread_halt() and thread_halt_self().
 *
 * 21-Dec-87  David Golub (dbg) at Carnegie-Mellon University
 *	Added thread_should_halt macro.
 *
 *  9-Dec-87  David Golub (dbg) at Carnegie-Mellon University
 *	Added exit_code for thread termination and interrupt.
 *	Removed ipc_message_waiting and ipc_timer_set.
 *
 *  3-Dec-87  David Black (dlb) at Carnegie-Mellon University
 *	Added ipc_kernel field to indicate when message buffer is in
 *	kernel address space.  Added exception_clear_port to cache
 *	reply port for reuse in exc rpc.
 *
 *  2-Dec-87  David Black (dlb) at Carnegie-Mellon University
 *	Removed conditionals, purged history.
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
 *	File:	thread.h
 *	Author:	Avadis Tevanian, Jr.
 *
 *	This file contains the structure definitions for threads.
 *
 */
/*
 * Copyright (c) 1993 The University of Utah and
 * the Computer Systems Laboratory (CSL).  All rights reserved.
 *
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 *
 * THE UNIVERSITY OF UTAH AND CSL ALLOW FREE USE OF THIS SOFTWARE IN ITS "AS
 * IS" CONDITION.  THE UNIVERSITY OF UTAH AND CSL DISCLAIM ANY LIABILITY OF
 * ANY KIND FOR ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 *
 * CSL requests users of this software to return to csl-dist@cs.utah.edu any
 * improvements that they make and grant CSL redistribution rights.
 *
 */

#ifndef	_KERN_THREAD_H_
#define _KERN_THREAD_H_

#include <cpus.h>
#include <hw_footprint.h>
#include <mach_host.h>
#include <mach_prof.h>
#include <mach_lock_mon.h>
#include <mach_ldebug.h>
#include <stat_time.h>
#include <uros_development.h>	/* UROS_DEVELOPMENT, or it reads as 0 */

#include <mach/port.h>
#include <mach/message.h>
#include <mach/boolean.h>
#include <mach/machine/vm_types.h>
#include <mach/vm_prot.h>
#include <mach/exception.h>
#include <mach/thread_info.h>
#include <kern/ast.h>
#include <kern/kern_types.h>
#include <kern/syscall_profile.h>	/* #411: the per-trap phase sample */
#include <kern/cpu_number.h>
#include <kern/queue.h>
#include <kern/processor.h>
#include <kern/task.h>
#include <kern/cpu_data.h>
#include <kern/time_out.h>
#include <kern/callout.h>		/* #1025: the wait's timer */
#if	STAT_TIME
#include <kern/timer.h>
#endif	/* STAT_TIME */
#include <kern/lock.h>
#include <kern/sched.h>
#include <kern/waker_track.h>	/* #687: WAKER_TRACK */
#include <vm/vm_map.h>		/* for vm_map_version_t */
#include <machine/thread.h>
#include <mach/thread_status.h>
#include <kern/thread_act.h>
#include <ipc/ipc_kmsg.h>


/*
 * A thread is one object (#1071): what the scheduler runs it by, its messages
 * and its times; and then, from `thr_acts' on, what is reached by its task and
 * by its ports, which are the registers, the suspensions, the return handlers
 * and the ports themselves.  act_setup() makes the second part as the thread is
 * made, and act_teardown() gives it back as it is freed (kern/thread_act.c).
 *
 * It has a task, the same one from its making to its end, and is on that task's
 * list until it is terminated.  It is active until then too, whether another
 * thread terminates it or it ends by itself: from there on control operations
 * on it fail, and it is freed when the last reference to it is given back
 * (kern/thread.c, "A thread's references").  It is suspended for as long as
 * suspend_count is not 0.
 *
 * It was two objects, a shuttle and an activation, so that a shuttle could run
 * on the activation of another task during an RPC, as OSF's migrating RPC did.
 * That is gone (#1053); the two have been one object since #1073, and have had
 * one name since #1074.  The user's interface keeps the other name, by which a
 * thread_act_t is a thread's port, and in the kernel MIG's stubs have it for a
 * thread_t.
 *
 * Locking: a thread has one mutex (act_lock()), which covers its ports, its
 * suspensions and its return handlers, and what the scheduler reads is under
 * thread_lock(), at splsched().  user_stop_count, suspend_count, handlers and
 * special_handler are read under either, and written under both.
 */

#define	NO_EVENT	((event_t)0)
#define	WAKING_EVENT	((event_t)~0)

typedef struct thread_shuttle {
	queue_chain_t	links;		/* current run queue links */
	run_queue_t	runq;		/* run queue p is on SEE BELOW */
	int		whichq;		/* which queue level p is on */
/*
 *	NOTE:	The runq field in the thread structure has an unusual
 *	locking protocol.  If its value is RUN_QUEUE_NULL, then it is
 *	locked by the thread_lock, but if its value is something else
 *	(i.e. a run_queue) then it is locked by that run_queue's lock.
 */

	/* Thread bookkeeping */
	queue_chain_t	pset_threads;	/* list of all shuttles in proc set */

	/* Self-preservation */
	decl_simple_lock_data(,lock)	/* scheduling lock (thread_lock()) */
	decl_simple_lock_data(,w_lock)  /* covers wake_active (wake_lock())*/
	long		ref_count;	/* the references to me, atomic: see
					   thread_reference() (#787, #1073) */
        
        vm_offset_t     kernel_stack;   /* its own, from creation to
                                           destruction (#648) */

	vm_offset_t	stack_privilege;/* reserved kernel stack */

	/* Blocking information */
	int		reason;		/* why we blocked */
	event_t		wait_event;	/* event we are waiting on */
	/*
	 * #558: WHO put this thread to sleep, not just on what.
	 *
	 * The wedges this exists for stop the machine with several threads
	 * asleep on one address and nothing saying why -- which is the gap
	 * #526 records as its own open question: "nothing in the log says who".
	 * An address names an object only if you already know its type; the
	 * return address of assert_wait's caller names the FUNCTION, and the
	 * function is the type (lock_write means a lock_t, _mutex_lock a
	 * mutex_t).  Diagnostic only: nothing reads it but the census.
	 */
	void		*wait_from;
#if	WAKER_TRACK
	/*
	 * #687: and who last ENDED one of this thread's waits, written under
	 * its lock by every way a wait ends (WAKER_NOTE in <kern/sched_prim.h>).
	 * A thread found woken with nothing delivered says here who woke it.
	 */
	void		*woke_from;	/* the waking function's caller */
	event_t		woke_event;	/* NO_EVENT: an IPC park or the like */
	int		woke_result;	/* what it gave the thread */
	int		woke_cpu;
#endif	/* WAKER_TRACK */
	kern_return_t	wait_result;	/* outcome of wait -
					   may be examined by this thread
					   WITHOUT locking */
	queue_chain_t	wait_link;	/* event's wait queue link */
	boolean_t	wake_active;	/* Someone is waiting for this
					   thread to become suspended */
	int		state;		/* Thread state: */

/*
 *	Thread states [bits or'ed]
 */
#define TH_WAIT			0x01	/* thread is queued for waiting */
#define TH_SUSP			0x02	/* thread has been asked to stop */
#define TH_RUN			0x04	/* thread is running or on runq */
#define TH_UNINT		0x08	/* thread is waiting uninteruptibly */
#define	TH_HALTED		0x10	/* thread is halted at clean point ? */

#define TH_ABORT		0x20	/* abort interruptible waits */
#define TH_SWAPPED_OUT		0x40	/* thread is swapped out */

#define TH_IDLE			0x80	/* thread is an idle thread */

#define	TH_SCHED_STATE	(TH_WAIT|TH_SUSP|TH_RUN|TH_UNINT)

/*
 * A wait declared and not yet left (#710): a wait event, or TH_WAIT on no
 * event, which is how an IPC park and a semaphore wait declare theirs.  On the
 * values the caller read, once each, so that what it reports is what it
 * tested.  A thread in that state must block on its wait or leave it before
 * it blocks on anything else: mutex_lock_assert_safe() refuses it a mutex, and
 * the page fault handlers refuse it vm_fault(), which can sleep.
 */
#define	WAIT_DECLARED(event, state) \
	((event) != NO_EVENT || ((state) & TH_WAIT) != 0)

/* These two flags will never be seen and might well be removed */
#define	TH_STACK_HANDOFF	0x0100	/* thread has no kernel stack */
#define	TH_STACK_COMING_IN	0x0200	/* thread is waiting for kernel stack */
#define	TH_STACK_STATE	(TH_STACK_HANDOFF | TH_STACK_COMING_IN)

	int		preempt;	/* Thread preemption status */
#define	TH_PREEMPTABLE		0	/* Thread is preemptable */
#define	TH_NOT_PREEMPTABLE	1	/* Thread is not preemptable */
#define	TH_PREEMPTED		2	/* Thread has been preempted */

#if	!STAT_TIME
	/*
	 * #788: the processor time it was charged, by the machine's clock, as
	 * <machine/cpu_time.h> keeps it.  Every switch writes it, so it is by
	 * the state and the priority, which every switch reads.
	 */
	int64_t		cpu_time;
#endif	/* !STAT_TIME */

#if	ETAP_EVENT_MONITOR
	int		etap_reason;	/* real reason why we blocked */
	boolean_t	etap_trace;	/* ETAP trace status */
#endif	/* ETAP_EVENT_MONITOR */


	/* Stack handoff information */
	void		(*continuation)(/* start here next time runnable */
				void);

	/* Scheduling information */
	int		priority;	/* thread's priority */
	int		max_priority;	/* maximum priority */
	int		sched_pri;	/* scheduled (computed) priority */
	int		sched_data;	/* for use by policy */
	int		policy;		/* scheduling policy */
	int		depress_priority; /* depressed from this priority */
	unsigned int	cpu_usage;	/* exp. decaying cpu usage [%cpu] */
	unsigned int	sched_usage;	/* load-weighted cpu usage [sched] */
	unsigned int	sched_stamp;	/* last time priority was updated */
	unsigned int	sleep_stamp;	/* last time in TH_WAIT state */
	int		unconsumed_quantum;	/* leftover quantum: RR/FIFO,
					   and a timesharing thread
					   that was preempted (#1189) */

	/* VM global variables */
	boolean_t	vm_privilege;	/* can use reserved memory? */
	vm_offset_t	recover;	/* page fault recovery (copyin/out) */

	/* IPC data structures */
	struct thread_shuttle *ith_next, *ith_prev;
#if	WAKER_TRACK
	/*
	 * #687: how many times this thread has been put on an IPC thread
	 * queue -- a receive's imq_threads, a blocked send's ip_blocked --
	 * and that count when it was last taken off one, each under that
	 * queue's lock (<ipc/ipc_thread.h>).  thread_go() is for the wait
	 * the thread was taken off, so the two still agree there (#700).
	 */
	unsigned int	ith_park_seq;
	unsigned int	ith_dq_seq;
	/*
	 * #940: which jump took mach_msg's hot path to its slow receive, and
	 * the msgh_id of the message it was about -- the request, or the reply
	 * it queued; how many of this thread's messages ipc_mqueue_send()
	 * destroyed at a port already dead, and the last one's msgh_id; and
	 * the port of the last send-once notification this thread made.
	 * act_test [54]'s helper waited for good on a reply port with nothing
	 * on it, and the walk could not tell a reply the kernel never made from
	 * a request destroyed whose notification never came.
	 */
	const char	*ith_slow_why;
	mach_msg_id_t	ith_slow_id;
	unsigned int	ith_sent_dead;
	mach_msg_id_t	ith_sent_dead_id;
	struct ipc_port	*ith_sonce_port;
#endif	/* WAKER_TRACK */
	mach_msg_return_t ith_state;
	mach_msg_size_t ith_msize;		/* max size for recvd msg */
	struct ipc_kmsg *ith_kmsg;		/* received message */
	mach_port_seqno_t ith_seqno;		/* seqno of recvd message */

	struct ipc_kmsg_queue ith_messages;

	decl_mutex_data(,ith_lock_data)
	mach_port_t	ith_mig_reply;	/* reply port for mig */
	struct ipc_port	*ith_rpc_reply;	/* reply port for kernel RPCs */

	/* Various bits of stashed state */
	union {
		struct {
			mach_msg_option_t option;
			mach_msg_body_t *scatter_list;
			mach_msg_size_t scatter_list_size;
			void *mqueue;		/* saved ipc_mqueue_t */
			void *msg;		/* saved user msg buffer */
			void *object;		/* saved ipc_object_t */
			mach_port_t notify;	/* saved notify port */
		} receive;
		char *other;		/* catch-all for other state */
	} saved;

	/* Timing data structures */
#if	STAT_TIME
	timer_data_t	user_timer;	/* user mode timer */
	timer_data_t	system_timer;	/* system mode timer */
	timer_save_data_t user_timer_save;  /* saved user timer value */
	timer_save_data_t system_timer_save;  /* saved sys timer val. */
#else	/* STAT_TIME */
	uint64_t	user_sampled;	/* what the ticks gave to ring 3, and */
	uint64_t	system_sampled;	/* to the kernel, in counts (#788) */
	uint64_t	cpu_time_seen;	/* what cpu_time_delta() last saw, us */
	uint64_t	user_time_told;	/* and what thread_read_times() last */
	uint64_t	system_time_told;	/* said, us */
#endif	/* STAT_TIME */
	unsigned int	cpu_delta;	/* cpu usage since last update */
	unsigned int	sched_delta;	/* weighted cpu usage since update */

	/* Time-outs */
	struct callout	timer;		/* its wait's deadline (#1025) */
	struct callout	depress_timer;	/* its depression's end (#1025) */

	/* Processor data structures */
	processor_set_t	processor_set;	/* assigned processor set */
#if	NCPUS > 1
	processor_t	bound_processor;	/* bound to processor ?*/
#endif	/* NCPUS > 1 */
#if	MACH_HOST
	boolean_t	may_assign;	/* may assignment change? */
	boolean_t	assign_active;	/* someone waiting for may_assign */
#endif	/* MACH_HOST */


#if	NCPUS > 1
	processor_t	last_processor; /* processor this last ran on */
	boolean_t	handoff_hint;	/* #356: this thread is about to block
					 * (#777: where mach_msg knows it) --
					 * thread_setrun should run its wakee
					 * on THIS cpu, not a remote idle one */
	struct thread_shuttle *handoff_target; /* #777: the one thread the hint
					 * is for, named by whoever wakes it;
					 * a name only, compared and not followed */
	struct thread_shuttle *handoff_wakee; /* #777: the thread its last hint
					 * queued on this cpu, until it blocks;
					 * a name only, looked for on the run
					 * queue and never followed otherwise */
	boolean_t	handoff_spare;	/* #777: MACH_SEND_HANDOFF's "I block
					 * next" -- one return to user before
					 * a lost bet is undone */
#if	MACH_LOCK_MON
	unsigned	lock_stack;	/* number of locks held */
#endif  /* MACH_LOCK_MON */
#endif	/* NCPUS > 1 */

	int		at_safe_point;	/* thread_abort_safely allowed */

#if	MACH_LDEBUG
	/*
	 *	Debugging:  track acquired mutexes and locks.
	 *	Because a thread can block while holding such
	 *	synchronizers, we think of the thread as
	 *	"owning" them.
	 */
#define	MUTEX_STACK_DEPTH	20
#define	LOCK_STACK_DEPTH	20
	mutex_t		*mutex_stack[MUTEX_STACK_DEPTH];
	lock_t		*lock_stack[LOCK_STACK_DEPTH];
	unsigned int	mutex_stack_index;
	unsigned int	lock_stack_index;
	unsigned	mutex_count;	/* XXX to be deleted XXX */
	boolean_t	kthread;	/* thread is a kernel thread */
#endif	/* MACH_LDEBUG */

	char		name[16];	/* User-visible thread name (NUL-terminated) */

	/*
	 * The futex word this thread is asleep on, or 0.
	 *
	 * ⚠️ Not a duplicate of wait_event, and it exists because wait_event
	 * CANNOT answer this.  A futex waits on futex_key(), which is a hash of
	 * (address space, virtual address) chosen so that distinct words almost
	 * never collide -- so it is not invertible, and a report showing five
	 * threads asleep on five different hashes says only that they are five
	 * different words.  Which word is the whole question: a thread waiting
	 * on its own death futex and one waiting on a contended mutex look
	 * identical without it.
	 *
	 * One store, on the path that is about to context switch anyway.
	 */
	vm_offset_t	futex_uaddr;

#if	MACHINE_PREEMPTION_LEVEL
	/*
	 * ── The preemption raise that assert_wait() took, and this thread
	 *    still owes back (#490) ─────────────────────────────────────────
	 *
	 * 🔴 THE WINDOW IS MACH'S OWN IDIOM.  `assert_wait(e); unlock(l);
	 * thread_block()' leaves the thread TH_WAIT and STILL HOLDING THE LOCK
	 * between the first statement and the second.  On a machine that
	 * preempts in kernel mode, an AST there finds a thread that has already
	 * declared a wait, so thread_block_reason() puts it to sleep holding the
	 * lock -- and every later taker of that lock waits for ever.
	 *
	 * 🔑 A FLAG AND NOT A COUNT, because __assert_wait() panics on a second
	 * assert: there is at most one of these outstanding per thread, and a
	 * count would invite the reader to think otherwise.
	 *
	 * ⚠️ Per THREAD while the level it owns is per PROCESSOR, and the two
	 * pair only because preemption is off between them: the thread cannot
	 * change processor while it owes this, so the raise and its release are
	 * always on the same one.
	 */
	boolean_t	wait_preempt;
#endif	/* MACHINE_PREEMPTION_LEVEL */

#if	SYSCALL_PROFILE
	/*
	 * Where this thread's Mach trap is spending its cycles (#411, for
	 * #392).
	 *
	 * ⚠️ On the thread and not on the processor.  A sample has to survive
	 * the two things this path does that the copy-on-write path never
	 * does: block, and hand off to another thread.  The thread is what goes
	 * through both.
	 *
	 * Zero-sized in every shipping build -- the field is not compiled
	 * unless the profile is.
	 */
	struct syscall_profile_thread	syscall_profile;
#endif	/* SYSCALL_PROFILE */

	/*
	 * Its link in its task's list, which it is on until it is terminated.
	 * From here to the end is what act_setup() makes and act_teardown()
	 * gives back.
	 */
	queue_chain_t	thr_acts;

	/*
	 * Whether it is in the midst of resuming or has already been resumed
	 * in a kernel-loaded task -- these flags are basically for quick
	 * access to this information.
	 */
	boolean_t	kernel_loaded;	/* running in kernel-loaded task */
	boolean_t	kernel_loading;	/* about to run kernel-loaded */

	struct MachineThrAct	mact;	/* machine-dependent state */

	decl_mutex_data(,mutex)		/* act_lock(): see above */

	struct task	*task;		/* its task, from its making to its
					   end: a reference */
	vm_map_t	map;		/* and that task's map: another */

#if	UROS_DEVELOPMENT
	/*
	 * Itself, from its making until it is freed: what a processor is about
	 * to run is asked for it (thread_switch_check(), <kern/thread_switch.h>).
	 */
	struct thread_shuttle	*itself;
#endif	/* UROS_DEVELOPMENT */

	/* Number of outstanding suspensions */
	int		suspend_count;

	/* User-visible scheduling state */
	int		user_stop_count;	/* outstanding stops */

	/*
	 * #603: page faults from ring 3 this thread had resolved, and that
	 * count when thread_suspend() last set its stop.  The stop path says
	 * how many it took between the asking and the stopping, which is the
	 * stop's own latency: a count taken from user space also holds the time
	 * before the asking, when the thread is entitled to run.
	 */
	unsigned int	user_faults;
	unsigned int	stop_asked_at;
	boolean_t	stop_asked;

#if	WAKER_TRACK
	/*
	 * #925: who last put the special handler on this thread, and who
	 * last asked it to stop.  apc_from is install_special_handler()'s
	 * caller, hold_from thread_hold()'s when the handler came that way,
	 * apc_by and stop_asked_by the thread that called, and the ticks are
	 * sched_tick then.  An AST_APC or a stop_asked found on a thread that
	 * nothing in its own task meant to stop says here where it came from.
	 * Nothing reads these but scripts/x86_64-walk-threads.py.
	 */
	void		*apc_from;
	void		*hold_from;
	thread_t	apc_by;
	unsigned int	apc_tick;
	thread_t	stop_asked_by;
	unsigned int	stop_asked_tick;
#endif	/* WAKER_TRACK */

	/* ast is needed - see ast.h */
	int		ast;

#if	THREAD_SWAPPER
	/* task swapper */
      	int		swap_state;	/* swap state (or unswappable flag)*/
	queue_chain_t	swap_queue;	/* links on swap queues */
#if	MACH_ASSERT
	boolean_t	kernel_stack_swapped_in;
					/* debug for thread swapping */
#endif	/* MACH_ASSERT */
#endif	/* THREAD_SWAPPER */

	/* This is normally true, but is set to false when the
	 * thread is terminated.
	 */
	int		active;

	/* Chain of return handlers to be called before the thread is
	 * allowed to return to user mode
	 */
	ReturnHandler	*handlers;

	/* A special ReturnHandler attached to the above chain to
	 * handle suspension and such
	 */
	ReturnHandler	special_handler;

	/* Special ports attached to this thread */
	struct ipc_port *ith_self;	/* not a right, doesn't hold ref */
	struct ipc_port *ith_sself;	/* a send right */
	struct exception_action exc_actions[EXC_TYPES_COUNT];

	/* A list of ulocks (a lock set element) currently held by the thread
	 */
	queue_head_t	held_ulocks;

	/*
	 * User-space address to zero atomically when this thread
	 * terminates — the kernel half of Linux CLONE_CHILD_CLEARTID, used
	 * by libposix-uros pthread support to wake a joiner waiting on
	 * __thread_list_lock without leaving a race window.  Set via
	 * urmach_thread_set_cleartid (trap 50); 0 means "no cleartid".
	 */
	vm_offset_t	cleartid_addr;

#if	MACH_PROF
	/* Profiling data structures */
	boolean_t	act_profiled;	/* is it being profiled? */
	boolean_t	act_profiled_own;
					/* is it being profiled on its own? */
	struct prof_data *profil_buffer;/* prof struct if either is so */
#endif	/* MACH_PROF */

} Thread_Shuttle;


/* typedef of thread_t is in kern/kern_types.h */
typedef struct thread_shuttle	*thread_shuttle_t;
#define THREAD_NULL		((thread_t) 0)
#define THREAD_SHUTTLE_NULL	((thread_shuttle_t)0)

#define	ith_wait_result		wait_result

#define	ith_option		saved.receive.option
#define ith_scatter_list	saved.receive.scatter_list
#define ith_scatter_list_size	saved.receive.scatter_list_size
#define	ith_mqueue		saved.receive.mqueue
#define	ith_msg			saved.receive.msg
#define	ith_object		saved.receive.object
#define	ith_notify		saved.receive.notify

#define ith_other		saved.other

/*
 * thread_t->at_safe_point values
 */
#define NOT_AT_SAFE_POINT		 0
#define SAFE_EXCEPTION_RETURN		-1
#define SAFE_BOOTSTRAP_RETURN		-2
#define SAFE_EXTERNAL_RECEIVE		-3
#define SAFE_THR_DEPRESS		-4
#define SAFE_SUSPENDED			-5
#define SAFE_MISCELLANEOUS		-6
#define SAFE_INTERNAL_RECEIVE		-7

/*
 * The most negative sentinel above.
 *
 * thread_block() is handed either a real continuation -- a function pointer --
 * or one of these sentinels smuggled through the same argument, and has to
 * tell them apart.  It does so by address: a sentinel sits in the last
 * SAFE_POINT_SENTINEL_MAX addresses of the address space, where no function
 * can be.
 *
 * ⚠️ Update this when a sentinel is added.  It used to be spelled out at the
 * test site as the literal 0xFFFFFFF9 -- which is (unsigned int)-7, correct
 * only for a 32-bit machine and only for as long as the list ended at -7.
 * Two facts that had to agree, written down in two places, in two forms, one
 * of which did not mention the other (#453).
 */
#define SAFE_POINT_SENTINEL_MAX		7

extern thread_act_t active_kloaded[NCPUS];	/* "" kernel-loaded acts */
extern vm_offset_t active_stacks[NCPUS];	/* active kernel stacks */
extern vm_offset_t kernel_stack[NCPUS];

#ifndef MACHINE_STACK_STASH
/*
 * MD Macro to fill up global stack state,
 * keeping the MD structure sizes + games private
 */
#define MACHINE_STACK_STASH(stack)					\
MACRO_BEGIN								\
	mp_disable_preemption();					\
	active_stacks[cpu_number()] = (stack),				\
	    kernel_stack[cpu_number()] = (stack) + KERNEL_STACK_SIZE;	\
	mp_enable_preemption();						\
MACRO_END
#endif	/* MACHINE_STACK_STASH */

/*
 *	Kernel-only routines
 */

/* Initialize thread module */
extern void		thread_init(void);

/*
 * The references to a thread, and to its activation, which is a part of it:
 * kern/thread.c says who has them.  The count is a long because that is what
 * the atomics work on, as for ipc_space (#453).
 */

/* Take a reference beside one there is, or under a lock that keeps one */
extern void		thread_reference(
				thread_t	th);

/* Take one, unless there is none left: for who walks a set's threads */
extern boolean_t	thread_ref_try(
				thread_t	th);

/* Give a reference back: it may be the last, and nothing is to be locked */
extern void		thread_deallocate(
				thread_t	th);

/* Set priority of calling thread */
extern void		thread_set_own_priority(
				int		priority);
/* Reset thread's priority */
extern kern_return_t thread_priority(
				thread_act_t	thr_act,
				int		priority,
				boolean_t	set_max);

/* Reset thread's max priority */
extern kern_return_t	thread_max_priority(
				thread_act_t	thr_act,
				processor_set_t	pset,
				int		max_priority);

/* Reset thread's max priority while holding act_lock_thread()'s lock */
extern kern_return_t	thread_max_priority_locked(
				thread_t	thread,
				processor_set_t	pset,
				int		max_priority);

/* Change a thread's policy, base priority kept, while holding
   act_lock_thread()'s lock: it takes the thread's lock alone (#787) */
extern kern_return_t	thread_policy_common(
				thread_t	thread,
				int		policy,
				int		data,
				processor_set_t	pset);

/* Set a thread's priority while holding act_lock_thread()'s lock */
extern kern_return_t	thread_priority_locked(
				thread_t	thread,
				int		priority,
				boolean_t	set_max);

/* Start a thread at specified routine */
#define thread_start(thread, start) (thread)->continuation = (start)

/* Create Kernel mode thread */
extern thread_t		kernel_thread(
				task_t	task,
				void	(*start)(void),
				void	*arg);

/* Start a thread thread_create_at() made; it may have ended on return (#1073) */
extern void		kernel_thread_start(
				thread_t	thread,
				int		priority,
				processor_t	processor);
#define	KERNEL_THREAD_TASK_PRI	(-1)	/* what its task gave it */

/* Reaps threads waiting to be destroyed */
extern void		reaper_thread(void);

/* #1025: threads freed with a timer of theirs pending or running, 0 */
extern unsigned long	threads_freed_with_a_callout;

#if	MACH_HOST
/* Preclude thread processor set assignement */
extern void		thread_freeze(
				thread_t	th);

/* Assign thread to a processor set */
extern kern_return_t	thread_doassign(
				thread_t		thread,
				processor_set_t		new_pset,
				boolean_t		release_freeze);

/* Allow thread processor set assignement */
extern void		thread_unfreeze(
				thread_t	th);

#endif	/* MACH_HOST */

/* Insure thread always has a kernel stack */
extern void		stack_privilege(
				thread_t	th);

extern void		consider_thread_collect(void);

/*
 *	Arguments to specify aggressiveness to thread halt.
 *	Can't have MUST_HALT and SAFELY at the same time.
 */
#define	THREAD_HALT_NORMAL	0
#define	THREAD_HALT_MUST_HALT	1	/* no deadlock checks */
#define	THREAD_HALT_SAFELY	2	/* result must be restartable */

/*
 *	Macro-defined routines
 */

#define	thread_lock_init(th)	simple_lock_init(&(th)->lock, ETAP_THREAD_LOCK)
#define thread_lock(th)		simple_lock(&(th)->lock)
#define thread_unlock(th)	simple_unlock(&(th)->lock)

#define thread_should_halt(thread)	\
	(!(thread)->active || \
	(thread)->ast & (AST_HALT|AST_TERMINATE))

/*
 * We consider a thread not preemptable if it is marked as either
 * suspended, waiting or halted.
 * XXX - when scheduling framework and such is done, the
 * thread state check can be eliminated
*/
#define thread_not_preemptable(thread)		\
	(((thread)->state & (TH_WAIT|TH_SUSP)) != 0)

#define	thread_lock_pair(ta,tb)					\
{								\
	if (ta < tb) {						\
		thread_lock (ta);				\
		thread_lock (tb);				\
	} else {						\
		thread_lock (tb);				\
		thread_lock (ta);				\
	}							\
}

#define	thread_unlock_pair(ta,tb)				\
{								\
	if (ta < tb) {						\
		thread_unlock (tb);				\
		thread_unlock (ta);				\
	} else {						\
		thread_unlock (ta);				\
		thread_unlock (tb);				\
	}							\
}

/*
 * A thread has one mutex, its activation's (act_lock()).  These take it by the
 * activation or by the thread, with nothing of the thread's locked, and answer
 * with the other of the two.
 *
 * It was two, one in each object (#1073): the second was tried, and when
 * somebody had it the first was let go of and the caller slept a while and
 * began again.
 */
static __inline__ thread_t
act_lock_thread(thread_act_t thr_act)
{
	act_lock(thr_act);
	return(thr_act);
}

static __inline__ void
act_unlock_thread(thread_act_t thr_act)
{
	act_unlock(thr_act);
}

static __inline__ thread_act_t
thread_lock_act(thread_t thread)
{
	act_lock(thread);
	return(thread);
}

static __inline__ void
thread_unlock_act(thread_t thread)
{
	act_unlock(thread);
}

/*
 * Lock to cover wake_active only; like thread_lock(), is taken
 * at splsched().  Used to avoid calling into scheduler with a
 * thread_lock() held.  Precedes thread_lock() (and other scheduling-
 * related locks) in the system lock ordering.
 */
#define wake_lock_init(th)	simple_lock_init(&(th)->w_lock,ETAP_THREAD_WAKE)
#define wake_lock(th)		simple_lock(&(th)->w_lock)
#define wake_unlock(th)		simple_unlock(&(th)->w_lock)

#define current_act()						\
	(current_thread() ? current_thread() : THR_ACT_NULL)
#define current_act_fast()	(current_thread())

/*
 * The kernel stack the current thread runs on, which is its own.
 *
 * A thread's kernel stack is allocated with the thread and freed with it on
 * both targets (i386/pcb.c, x86_64/thread/machine.c); no target hands one to
 * another thread, and the thread swapper unwires it where it is.  This used to
 * read active_stacks[cpu_number()], which only i386's context switch keeps up:
 * on x86-64 it answered 0 (#648).
 */
static __inline__ vm_offset_t current_stack(void);
static __inline__ vm_offset_t
current_stack(void)
{
	return current_thread()->kernel_stack;
}

/* These should be safe if only called in running task context */
#define	current_task()		(current_act_fast()->task)
#define	current_map()		(current_act_fast()->map)
#define	current_space()		(current_task()->itk_space)

extern void		pcb_module_init(void);
extern void		pcb_init(
				thread_act_t		thr_act);
extern void		pcb_terminate(
				thread_act_t		thr_act);
extern void		pcb_collect(
				thread_act_t		thr_act);
extern void		pcb_user_to_kernel(
				thread_act_t		thr_act);
extern kern_return_t	thread_setstatus(
				thread_act_t		thr_act,
				int			flavor,
				thread_state_t		tstate,
				mach_msg_type_number_t	count);
extern kern_return_t	thread_getstatus(
				thread_act_t		thr_act,
				int			flavor,
				thread_state_t		tstate,
				mach_msg_type_number_t	*count);
extern void		thread_user_to_kernel(
				thread_t		thread);

/* This routine now used only internally */
extern kern_return_t	Thread_info(
				thread_t		thread,
				thread_act_t		thr_act,
				thread_flavor_t		flavor,
				thread_info_t		thread_info_out,
				mach_msg_type_number_t	*thread_info_count);

/* The right to the new thread's port, made before it runs (#936). */
extern kern_return_t	thread_create_running_port(
				task_t			parent_task,
				int			flavor,
				thread_state_t		new_state,
				mach_msg_type_number_t	new_state_count,
				thread_act_t		*child_act,
				struct ipc_port		**child_port);
/*
 * Create a thread and let it run as two steps (#422).
 *
 * thread_create() does both and returns a thread that may ALREADY be running
 * on another processor -- so a caller with something to configure first (a
 * continuation of its own, something for the thread to read out of `saved')
 * has no window in which to do it.  These two give it one.
 */
extern kern_return_t	thread_create_unstarted(
				task_t		task,
				thread_act_t	*new_act,
				thread_t	*new_thread);

extern void		thread_start_created(
				thread_act_t	thr_act,
				thread_t	thread);

extern kern_return_t	thread_create_at(
				task_t			parent_task,
				thread_t		*child_thread,
				void			(*start_pos)(void));
extern void		thread_terminate_self(void);

/* Machine-dependent routines */
extern void thread_machine_init(void);
extern void thread_machine_set_current(
				thread_t		thread );
extern kern_return_t	thread_machine_create(
				thread_t thread,
				thread_act_t thr_act,
				void (*start_pos)(void));
extern void		thread_set_syscall_return(
				thread_t		thread,
				kern_return_t		retval);
extern void		thread_machine_destroy(
				thread_t thread );
extern void		thread_machine_flush(
				thread_act_t thr_act);

#endif	/* _KERN_THREAD_H_ */
