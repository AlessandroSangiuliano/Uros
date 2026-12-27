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
 * Revision 2.16.5.3  92/09/15  17:22:54  jeffreyh
 * 	Deadlock fix: Don't hold task lock across pset lock in task_create.
 * 	[92/09/03            dlb]
 * 	Cleanup for profiling.
 * 	[92/07/24            bernadat]
 * 
 * Revision 2.16.5.2  92/05/27  00:46:20  jeffreyh
 * 	Added system calls within MCMSG ifdefs
 * 	[regnier@ssd.intel.com]
 * 
 * Revision 2.16.5.1  92/02/18  19:11:19  jeffreyh
 * 	Fixed Profiling code. [emcmanus@gr.osf.org]
 * 
 * Revision 2.14.2.1  91/09/26  04:48:26  bernadat
 * 	Task profiling fields initialization
 * 	(Bernard Tabib & Andrei Danes @ gr.osf.org)
 * 	[91/09/16            bernadat]
 * 
 * Revision 2.16  91/12/11  08:42:30  jsb
 * 	Fixed assert_wait/thread_wakeup rendezvous in task_assign.
 * 	[91/11/26            rpd]
 * 
 * Revision 2.15  91/11/15  14:11:59  rpd
 * 	NORMA_TASK: initialize new child_node field in task upon creation.
 * 	[91/09/23  09:20:23  jsb]
 * 
 * Revision 2.14  91/06/25  10:29:32  rpd
 * 	Updated convert_thread_to_port usage.
 * 	[91/05/27            rpd]
 * 
 * Revision 2.13  91/06/17  15:47:19  jsb
 * 	Added norma_task hooks. See norma/kern_task.c for code.
 * 	[91/06/17  10:53:30  jsb]
 * 
 * Revision 2.12  91/05/14  16:48:05  mrt
 * 	Correcting copyright
 * 
 * Revision 2.11  91/03/16  14:52:24  rpd
 * 	Can't use thread_dowait on the current thread now.
 * 	[91/01/20            rpd]
 * 
 * Revision 2.10  91/02/05  17:29:55  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:19:00  mrt]
 * 
 * Revision 2.9  91/01/08  15:17:44  rpd
 * 	Added consider_task_collect, task_collect_scan.
 * 	[91/01/03            rpd]
 * 	Added continuation argument to thread_block.
 * 	[90/12/08            rpd]
 * 
 * Revision 2.8  90/10/25  14:45:26  rwd
 * 	From OSF: Add thread_block() to loop that forcibly terminates
 * 	threads in task_terminate() to fix livelock.  Also hold
 * 	reference to thread when calling thread_force_terminate().
 * 	[90/10/19            rpd]
 * 
 * Revision 2.7  90/06/19  22:59:41  rpd
 * 	Fixed task_info to return the correct base_priority.
 * 	[90/06/18            rpd]
 * 
 * Revision 2.6  90/06/02  14:56:40  rpd
 * 	Moved trap versions of kernel calls to kern/ipc_mig.c.
 * 	[90/05/31            rpd]
 * 
 * 	Removed references to kernel_vm_space, keep_wired_memory.
 * 	[90/04/29            rpd]
 * 	Converted to new IPC and scheduling technology.
 * 	[90/03/26  22:22:19  rpd]
 * 
 * Revision 2.5  90/05/29  18:36:51  rwd
 * 	Added trap versions of task routines from rfr.
 * 	[90/04/20            rwd]
 * 	Add TASK_THREAD_TIMES_INFO flavor to task_info, to get times for
 * 	all live threads.
 * 	[90/04/03            dbg]
 * 
 * 	Use kmem_alloc_wired instead of vm_allocate in task_threads.
 * 	[90/03/28            dbg]
 * 
 * Revision 2.4  90/05/03  15:46:58  dbg
 * 	Add TASK_THREAD_TIMES_INFO flavor to task_info, to get times for
 * 	all live threads.
 * 	[90/04/03            dbg]
 * 
 * 	Use kmem_alloc_wired instead of vm_allocate in task_threads.
 * 	[90/03/28            dbg]
 * 
 * Revision 2.3  90/01/11  11:44:17  dbg
 * 	Removed task_halt (unused).  De-linted.
 * 	[89/12/12            dbg]
 * 
 * Revision 2.2  89/09/08  11:26:37  dbg
 * 	Initialize keep_wired_memory in task_create.
 * 	[89/07/17            dbg]
 * 
 * 19-May-89  David Golub (dbg) at Carnegie-Mellon University
 *	Changed task_info to check for kernel_task, not first_task.
 *
 * 19-Oct-88  David Golub (dbg) at Carnegie-Mellon University
 *	Moved all syscall_emulation routine calls here.  Removed
 *	all non-MACH data structures.  Added routine to create
 *	new tasks running in the kernel.  Changed kernel_task
 *	creation to create it as a normal task.
 *
 * Revision 2.6  88/10/11  10:21:38  rpd
 * 	Changed includes to the new style.
 * 	Rewrote task_threads; the old version could return
 * 	an inconsistent picture of the task.
 * 	[88/10/05  10:28:13  rpd]
 * 
 * Revision 2.5  88/08/06  18:25:53  rpd
 * Changed to use ipc_task_lock/ipc_task_unlock macros.
 * Eliminated use of kern/mach_ipc_defs.h.
 * Enable kernel_task for IPC access.  (See hack in task_by_unix_pid to
 * allow a user to get the kernel_task's port.)
 * Made kernel_task's ref_count > 0, so that task_reference/task_deallocate
 * works on it.  (Previously the task_deallocate would try to destroy it.)
 * 
 * Revision 2.4  88/07/20  16:40:17  rpd
 * Removed task_ports (replaced by port_names).
 * Didn't leave xxx form, because it wasn't implemented.
 * 
 * Revision 2.3  88/07/17  17:55:52  mwyoung
 * Split up uses of task.kernel_only field.  Condensed history.
 * 
 * Revision 2.2.1.1  88/06/28  20:46:20  mwyoung
 * Split up uses of task.kernel_only field.  Condensed history.
 * 
 * 21-Jun-88  Michael Young (mwyoung) at Carnegie-Mellon University.
 *	Split up uses of task.kernel_only field.
 *
 * 21-Jun-88  David Golub (dbg) at Carnegie-Mellon University
 *	Loop in task_terminate to terminate threads was incorrect; if
 *	another component of the system had a reference to the thread,
 *	the thread would remain in the thread_list for the task, and the
 *	loop would never terminate.  Rewrote it to run down the list
 *	like task_hold.  Thread_create terminates new thread if
 *	task_terminate occurs simultaneously.
 *
 * 27-Jan-88  Douglas Orr (dorr) at Carnegie-Mellon University
 *	Init user space library structures.
 *
 * 21-Jan-88  David Golub (dbg) at Carnegie-Mellon University
 *	Task_create no longer returns the data port.  Task_status and
 *	task_set_notify are obsolete (use task_{get,set}_special_port).
 *
 * 21-Jan-88  Karl Hauth (hauth) at Carnegie-Mellon University
 *	task_info(kernel_task, ...) now looks explicitly in the
 *	kernel_map, so it actually returns useful numbers.
 *
 * 17-Jan-88  David Golub (dbg) at Carnegie-Mellon University
 *	Added new task interfaces: task_suspend, task_resume,
 *	task_info, task_get_special_port, task_set_special_port.
 *	Old interfaces remain (temporarily) for binary
 *	compatibility, prefixed with 'xxx_'.
 *
 * 29-Dec-87  David Golub (dbg) at Carnegie-Mellon University
 *	Delinted.
 *
 * 23-Dec-87  David Golub (dbg) at Carnegie-Mellon University
 *	Added task_halt to halt all threads in a task.
 *
 * 15-Dec-87  David Golub (dbg) at Carnegie-Mellon University
 *	Check for null task pointer in task_reference and
 *	task_deallocate.
 *
 *  9-Dec-87  David Golub (dbg) at Carnegie-Mellon University
 *	Removed extra thread reference from task_terminate for new thread
 *	termination code.
 *
 *  8-Dec-87  David Black (dlb) at Carnegie-Mellon University
 *	Added call to ipc_task_disable.
 *
 *  3-Dec-87  David Black (dlb) at Carnegie-Mellon University
 *	Implemented better task termination base on task active field:
 *		1.  task_terminate sets active field to false.
 *		2.  All but the most simple task operations check the
 *			active field and abort if it is false.
 *		3.  task_{hold, dowait, release} now return kern_return_t's.
 *		4.  task_dowait has a second parameter to ignore active
 *			field if called from task_terminate.
 *	Task terminate acquires extra reference to current thread before
 *	terminating it (see thread_terminate()).
 *
 * 19-Nov-87  Avadis Tevanian (avie) at Carnegie-Mellon University
 *	Eliminated TT conditionals.
 *
 * 13-Oct-87  David Black (dlb) at Carnegie-Mellon University
 *	Use counts for suspend and resume primitives.
 *
 * 13-Oct-87  David Golub (dbg) at Carnegie-Mellon University
 *	Added port reference counting to task_set_notify.
 *
 *  5-Oct-87  David Golub (dbg) at Carnegie-Mellon University
 *	Completely replaced old scheduling state machine.
 *
 * 14-Sep-87  Michael Young (mwyoung) at Carnegie-Mellon University
 *	De-linted.
 *
 * 25-Aug-87  Robert Baron (rvb) at Carnegie-Mellon University
 *	Must initialize the kernel_task->lock (at least on the Sequent)
 *
 *  6-Aug-87  David Golub (dbg) at Carnegie-Mellon University
 *	Moved ipc_task_terminate to task_terminate, to shut down other
 *	threads that are manipulating the task via its task_port.
 *	Changed task_terminate to terminate all threads in the task.
 *
 * 29-Jul-87  David Golub (dbg) at Carnegie-Mellon University
 *	Fix task_suspend not to hold the task if the task has been
 *	resumed.  Change task_hold/task_wait so that if the current
 *	thread is in the task, it is not held until after all of the
 *	other threads in the task have stopped.  Make task_terminate be
 *	able to terminate the current task.
 *
 *  9-Jul-87  Karl Hauth (hauth) at Carnegie-Mellon University
 *	Modified task_statistics to reflect changes in the structure.
 *
 * 10-Jun-87  Karl Hauth (hauth) at Carnegie-Mellon University
 *	Added code to fill in the task_statistics structure with
 *	zeros and to make mig happier by returning something.
 *
 *  1-Jun-87  Avadis Tevanian (avie) at Carnegie-Mellon University
 *	Added task_statistics stub.
 *
 * 27-Apr-87  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Move ipc_task_init into task_create; it *should* return
 *	the data port (with a reference) at some point.
 *
 * 20-Apr-87  David Black (dlb) at Carnegie-Mellon University
 *	Fixed task_suspend to ignore multiple suspends.
 *	Fixed task_dowait to work if current thread is in the affected task.
 *
 * 24-Feb-87  Avadis Tevanian (avie) at Carnegie-Mellon University
 *	Rewrote task_suspend/task_hold and added task_wait for new user
 *	synchronization paradigm.
 *
 * 10-Feb-87  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Add task.kernel_only initialization.
 *
 * 31-Jan-87  Avadis Tevanian (avie) at Carnegie-Mellon University
 *	Merged in my changes for real thread implementation.
 *
 *  7-Nov-86  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Fixed up stubs for eventual task calls.
 *
 * 30-Sep-86  Avadis Tevanian (avie) at Carnegie-Mellon University
 *	Make floating u-area work, add all_task list management.
 *
 * 26-Sep-86  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Added argument to ipc_task_init to get parent.
 *
 *  1-Aug-86  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Added initialization for Mach IPC.
 *
 * 20-Jul-86  Michael Young (mwyoung) at Carnegie-Mellon University
 *	Added kernel_task.
 */
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990,1989,1988 Carnegie Mellon University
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
 *	File:	kern/task.c
 *	Author:	Avadis Tevanian, Jr., Michael Wayne Young, David Golub,
 *		David Black
 *
 *	Task management primitives implementation.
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

#include <mach_kdb.h>
#include <mach_host.h>
#include <mach_prof.h>
#include <fast_tas.h>
#include <task_swapper.h>
#include <platforms.h>

#include <mach/boolean.h>
#include <mach/machine/vm_types.h>
#include <mach/vm_param.h>
#include <mach/task_info.h>
#include <mach/task_special_ports.h>
#include <mach/mach_types.h>
#include <ipc/ipc_space.h>
#include <ipc/ipc_entry.h>
#include <kern/mach_param.h>
#include <kern/misc_protos.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/cpu_time.h>		/* #788: thread_read_times */
#include <kern/zalloc.h>
#include <kern/kalloc.h>
#if	MACH_RT
#include <kern/rtalloc.h>
#endif	/* MACH_RT */
#include <kern/processor.h>
#include <kern/sched_prim.h>	/* for thread_wakeup */
#include <kern/ipc_tt.h>
#include <kern/ledger.h>
#include <kern/host.h>
#include <vm/vm_kern.h>		/* for kernel_map, ipc_kernel_map */
#include <kern/profile.h>
#include <kern/assert.h>
#include <kern/sync_lock.h>
#include <kern/sync_sema.h>
#include <device/device_master.h>	/* #513: a dying task's devices */
#include <kern/cap.h>			/* #1007: and its revocations */
#if	MACH_KDB
#include <ddb/db_sym.h>
#endif	/* MACH_KDB */

#if	TASK_SWAPPER
#include <kern/task_swap.h>
#endif	/* TASK_SWAPPER */

/*
 * Exported interfaces
 */

#include <mach/mach_server.h>
#include <mach/mach_host_server.h>
#include <mach/urmach_identity.h>	/* #747: URMACH_IDENTITY_TASK_BIT */

task_t	kernel_task;
zone_t	task_zone;

/*
 * ── Each task's identity (#747) ───────────────────────────────────────
 *
 * 🔴 A TASK'S SECURITY TOKEN TOLD NOBODY APART.  It was inherited from the
 * parent, and a task with none got DEFAULT_USER_SECURITY_TOKEN, so every user
 * task in the system had the same one -- and the trailer of a message a task
 * sent did not carry it anyway (ipc_kmsg_get()).  A capability could not be
 * issued to a task, because nothing could tell a task from another.
 *
 * 🔑 So every task is given one of its own when it is made, from a counter that
 * is never reused, and nothing inherits it or sets it afterwards: see
 * <mach/urmach_identity.h>.  The kernel task keeps the kernel's own,
 * KERNEL_SECURITY_TOKEN, which is what the kernel stamps on what it sends.
 */
decl_simple_lock_data(static, task_identity_lock)
static uint64_t	task_identity_next = 1;

static security_token_t
task_identity_new(void)
{
	security_token_t	t;
	uint64_t		id;

	simple_lock(&task_identity_lock);
	id = task_identity_next++;
	simple_unlock(&task_identity_lock);
	id |= URMACH_IDENTITY_TASK_BIT;
	t.val[0] = (unsigned int)id;
	t.val[1] = (unsigned int)(id >> 32);
	return t;
}

/*
 * ── A task that nobody has started ends with the one that made it (#1205) ──
 *
 * 🔴 IT STAYED FOR GOOD.  A program makes a task first and lets a thread of it
 * go last, with calls of its own, and until then nobody but the maker answers
 * for it: it has no pid yet, or it has one and will never run.  A maker that
 * ended in between -- a SIGKILL is enough, or an execve() in another thread of
 * a process that forks -- left it, with its memory, until the machine went
 * down.
 *
 * So a task that a program makes (task_create()) is on a list of its maker's
 * until a thread of it is let go (thread_resume()), and task_terminate() ends
 * what is on the list of the task that it ends.  The maker is the task whose
 * thread asked, and not the one that it asked to have the new one made after.
 *
 * task_unstarted_lock is for the lists and for `maker', which goes from a task
 * to null once and never back: found null without the lock, it is null.  A task
 * on a list has a reference for it, which goes to whoever takes it off, and a
 * task that is no longer active gets none: one that was being made meanwhile
 * is refused there (task_made_by()).
 */
decl_simple_lock_data(static, task_unstarted_lock)

/* Forwards */

static boolean_t task_made_by(
			task_t		task,
			task_t		maker);
static void	task_end_unstarted(
			task_t		task);
static void	task_end_made_by(
			task_t		maker);
static void	task_end_locked(
			task_t		task);
kern_return_t	task_hold_locked(
			task_t		task);
void		task_wait_locked(
			task_t		task);
kern_return_t	task_release(
			task_t		task);
void		task_collect_scan(void);
void		task_act_iterate(
			task_t		 task,
			kern_return_t	(*func)(thread_t inc));
void		task_free(
			task_t		task );
void		task_synchronizer_destroy_all(
			task_t		task);

kern_return_t	task_set_ledger(
			task_t		task,
			ledger_t	wired,
			ledger_t	paged);

void
task_init(void)
{
	task_zone = zinit(
			sizeof(struct task),
			TASK_MAX * sizeof(struct task),
			TASK_CHUNK * sizeof(struct task),
			"tasks");

	ipc_task_rights_init();		/* #927: before the first task */
	simple_lock_init(&task_identity_lock, ETAP_NO_TRACE);	/* #747 */
	simple_lock_init(&task_unstarted_lock, ETAP_NO_TRACE);	/* #1205 */
	eml_init();

	/*
	 * Create the kernel task as the first task.
	 * Task_create_local must assign to kernel_task as a side effect,
	 * for other initialization. (:-()
	 */
	if (task_create_local(TASK_NULL,
		FALSE, FALSE, &kernel_task) != KERN_SUCCESS)
		panic("task_init\n");
	vm_map_deallocate(kernel_task->map);
	kernel_task->map = kernel_map;
	kernel_task->sec_token = KERNEL_SECURITY_TOKEN;	/* #747 */
	kernel_task->itk_space->is_identity = 0;	/* no task to derive to */

#if	MACH_ASSERT
	if (watchacts & WA_TASK)
	    printf("task_init: kernel_task = %p map=%p\n",
				kernel_task, kernel_map);
#endif	/* MACH_ASSERT */
}

#if	MACH_HOST
void
task_freeze(
	task_t task)
{
	task_lock(task);
	/*
	 *	If may_assign is false, task is already being assigned,
	 *	wait for that to finish.
	 */
	while (task->may_assign == FALSE) {
		task->assign_active = TRUE;
		thread_sleep_mutex((event_t) &task->assign_active,
					&task->lock, TRUE);
		task_lock(task);
	}
	task->may_assign = FALSE;
	task_unlock(task);

	return;
}

void
task_unfreeze_locked(
	task_t task)
{
	assert(task->may_assign == FALSE);
	task->may_assign = TRUE;
	if (task->assign_active == TRUE) {
		task->assign_active = FALSE;
		thread_wakeup((event_t)&task->assign_active);
	}
}

void
task_unfreeze(
	task_t task)
{
	task_lock(task);
	task_unfreeze_locked(task);
	task_unlock(task);

	return;
}
#endif	/* MACH_HOST */

/*
 * Create a task running in the kernel address space.  It may
 * have its own map of size mem_size and may have ipc privileges.
 */
kern_return_t
kernel_task_create(
	task_t			parent_task,
	host_t			host,
	vm_offset_t		map_base,
	vm_size_t		map_size,
	task_t			*child_task)
{
#ifdef	__x86_64__
	/*
	 * x86-64 has no collocation and no kernel-loaded tasks (#453): a thread
	 * created in a kernel-loaded task panics in pcb_user_to_kernel().  Refuse
	 * to create one at all, so that neither syscall_kernel_task_create() nor
	 * the mach.defs kernel_task_create RPC can reach that panic -- from ring 3
	 * or from anywhere else (#752).  The panic stays the last-resort guard it
	 * was: this removes the path to it, not the guard.
	 */
	(void) parent_task;
	(void) host;
	(void) map_base;
	(void) map_size;
	(void) child_task;
	return KERN_NOT_SUPPORTED;
#else	/* __x86_64__ */
	kern_return_t		retval;
	task_t			new_task;
	vm_map_t		old_map;

	/*
	 * #752: the privileged host port is the authority for making a task in
	 * the kernel's address space.  Without it, refuse.  The trap resolves it
	 * with port_name_to_host_priv() and the mach.defs RPC with
	 * convert_port_to_host_priv(), so both paths are gated the same way, and
	 * only the holders of host_priv_self (bootstrap and the servers it seeds)
	 * pass.  x86-64 refuses above, having no kernel-loaded task at all (#453).
	 */
	if (host == HOST_NULL)
		return KERN_NO_ACCESS;

	/*
	 * Create the task.
	 */
	if ((retval = task_create_local(parent_task, FALSE, TRUE, &new_task))
		!= KERN_SUCCESS)
		return (retval);

	/*
	 * Task_create_local creates the task with a user-space map.
	 * We attempt to replace the map and free it afterwards; else
	 * task_deallocate will free it (can NOT set map to null before
	 * task_deallocate, this impersonates a norma placeholder task).
	 * _Mark the memory as pageable_ -- this is what we
	 * want for images (like servers) loaded into the kernel.
	 */
	if (map_size == 0) {
		vm_map_deallocate(new_task->map);
		new_task->map = kernel_map;
		*child_task = new_task;
	} else {
		old_map = new_task->map;
		if ((retval = kmem_suballoc(kernel_map, &map_base,
					    map_size, TRUE, FALSE,
					    &new_task->map)) != KERN_SUCCESS) {
			/*
			 * No diagnostic (#551).  The address is one the caller
			 * chose, the caller gets KERN_INVALID_ADDRESS for it,
			 * and the line that used to be printed here cost 9.6
			 * million cycles of polled UART under printf_lock --
			 * askable from ring 3, as often as anyone liked.
			 *
			 * New task created with ref count of 2 -- decrement by
			 * one to force task deletion.
			 */
			--new_task->ref_count;
			task_deallocate(new_task);
			return (retval);
		}
		vm_map_deallocate(old_map);
		*child_task = new_task;
	}

#if	MACH_KDB
	/*
	 * The following code is a KLUDGE to clone the osf1_server's symbol
	 * table with offset addresses for this (first) INKserver.
	 */
	if (db_symtab_cloneeXXX("unix")) {
		db_clone_symtabXXX("unix", "inks", map_base);
	} else if (db_symtab_cloneeXXX("startup")) {
		db_clone_symtabXXX("startup", "inks", map_base);
	} else {
		db_install_inks(map_base);
	}
#endif	/* MACH_KDB */

	return (KERN_SUCCESS);
#endif	/* __x86_64__ */
}

kern_return_t
task_create(
	task_t			parent_task,
        ledger_port_array_t	ledger_ports,
        mach_msg_type_number_t	num_ledger_ports,
	boolean_t		inherit_memory,
	task_t			*child_task)		/* OUT */
{
        kern_return_t sts;
#ifdef	lint
	ledger_ports++;
	num_ledger_ports++;
#endif	/* lint */
	
        
	if (parent_task == TASK_NULL)
		return(KERN_INVALID_ARGUMENT);

	sts = task_create_local(parent_task, inherit_memory, FALSE, child_task);
	if (sts == KERN_SUCCESS && !task_made_by(*child_task, current_task())) {
		/* The caller is being ended: nobody is there to be told of it. */
		task_end_unstarted(*child_task);
		task_deallocate(*child_task);
		*child_task = TASK_NULL;
		sts = KERN_TERMINATED;
	}

        return(sts);
}

/*
 * `task' goes on the list of `maker', which has just made it.  FALSE if that one
 * is no longer active: its list has been emptied, or will be, and this one is
 * the caller's to end.
 */
static boolean_t
task_made_by(
	task_t	task,
	task_t	maker)
{
	boolean_t	made;

	task_reference(task);			/* the list's */
	simple_lock(&task_unstarted_lock);
	made = maker->active;
	if (made) {
		task->maker = maker;
		queue_enter(&maker->unstarted, task, task_t, maker_tasks);
	}
	simple_unlock(&task_unstarted_lock);
	if (!made)
		task_deallocate(task);
	return made;
}

/*
 * The task leaves its maker's list, if it is still on it: a thread of it is
 * about to be let go, or it ends.  Answers the task, with the list's reference
 * to it for the caller to give back with nothing locked, or TASK_NULL.
 */
task_t
task_leave_maker(
	task_t	task)
{
	task_t	maker;

	if (task->maker == TASK_NULL)
		return TASK_NULL;
	simple_lock(&task_unstarted_lock);
	maker = task->maker;
	if (maker != TASK_NULL) {
		queue_remove(&maker->unstarted, task, task_t, maker_tasks);
		task->maker = TASK_NULL;
	}
	simple_unlock(&task_unstarted_lock);
	return maker != TASK_NULL ? task : TASK_NULL;
}

/* The end of what `maker', which is no longer active, had made and nobody had
 * started.  Nothing locked. */
static void
task_end_made_by(
	task_t	maker)
{
	task_t	task;

	for (;;) {
		simple_lock(&task_unstarted_lock);
		if (queue_empty(&maker->unstarted)) {
			simple_unlock(&task_unstarted_lock);
			return;
		}
		queue_remove_first(&maker->unstarted, task, task_t,
				   maker_tasks);
		task->maker = TASK_NULL;
		simple_unlock(&task_unstarted_lock);
		task_end_unstarted(task);
		task_deallocate(task);
	}
}

/*
 * The end of a task that nobody has started, as its maker ends.  Not by
 * task_terminate(), which refuses a thread whose own task is being ended, as
 * that of a maker that ends itself is: two tasks that end each other would wait
 * for each other's threads.  No thread of this one has run a program, so none
 * can be ending the maker, and it has made no task of its own.
 */
static void
task_end_unstarted(
	task_t	task)
{
#if	TASK_SWAPPER
	task_swapin(task, TRUE);	/* as task_terminate() does */
#endif	/* TASK_SWAPPER */
	task_lock(task);
	if (!task->active) {
		task_unlock(task);	/* another is ending it */
		return;
	}
	task_hold_locked(task);
	task->active = FALSE;
	task_end_locked(task);
}


kern_return_t
task_create_security_token(
	task_t		parent_task,
        host_t		host_security,
        security_token_t sec_token,
        ledger_port_array_t	ledger_ports,
        mach_msg_type_number_t	num_ledger_ports,
	boolean_t	inherit_memory,
	task_t		*child_task)		/* OUT */
{
	/*
	 * #747: a task made with a security token of the caller's choosing is a
	 * task with somebody else's identity, which task_set_security_token()
	 * refuses -- and refused here before the task is made, not after.
	 */
	(void)parent_task;
	(void)host_security;
	(void)sec_token;
	(void)ledger_ports;
	(void)num_ledger_ports;
	(void)inherit_memory;
	(void)child_task;
	return(KERN_NO_ACCESS);
}

kern_return_t
task_create_local(
	task_t		parent_task,
	boolean_t	inherit_memory,
	boolean_t	kernel_loaded,
	task_t		*child_task)		/* OUT */
{
	register task_t	new_task;
	register processor_set_t	pset;

	new_task = (task_t) zalloc(task_zone);
	if (new_task == TASK_NULL) {
		return(KERN_RESOURCE_SHORTAGE);
	}

	/*
	 * Its rights before anything else is made: those of its parent, which
	 * can be ending, are all that this can be refused (#1217).
	 */
	new_task->kernel_loaded = kernel_loaded;	/* its space is told */
	if (!ipc_task_init(new_task, parent_task)) {
		zfree(task_zone, (vm_offset_t) new_task);
		return(KERN_TERMINATED);
	}

	/* one ref for just being alive; one for our caller */
	new_task->ref_count = 2;

	if (inherit_memory)
		new_task->map = vm_map_fork(parent_task->map);
	else
		new_task->map = vm_map_create(pmap_create(0),
					round_page(VM_MIN_ADDRESS),
					trunc_page(VM_MAX_ADDRESS), TRUE);

	mutex_init(&new_task->lock, ETAP_THREAD_TASK_NEW);
	queue_init(&new_task->subsystem_list);
	queue_init(&new_task->threads);
	mutex_init(&new_task->thread_list_lock, ETAP_THREAD_ACT_LIST);
	new_task->suspend_count = 0;
	new_task->thread_count = 0;
	new_task->user_stop_count = 0;
	new_task->maker = TASK_NULL;		/* task_create() has one (#1205) */
	queue_init(&new_task->unstarted);
	new_task->active = TRUE;
	new_task->user_data = 0;
	/* #963: born with no name -- a fork's child does not take its parent's */
	bzero(new_task->name, sizeof new_task->name);

	new_task->res_thread_count = 0;	/* used unconditionally */
#if	TASK_SWAPPER
	new_task->swap_state = TASK_SW_IN;
	new_task->swap_flags = 0;
	new_task->swap_ast_waiting = 0;
	new_task->swap_stamp = sched_tick;
	new_task->swap_rss = 0;
	new_task->swap_nswap = 0;
#endif	/* TASK_SWAPPER */

	queue_init(&new_task->semaphore_list);
	queue_init(&new_task->lock_set_list);
	new_task->semaphores_owned = 0;
	new_task->lock_sets_owned = 0;

#if	MACH_HOST
	new_task->may_assign = TRUE;
	new_task->assign_active = FALSE;
#endif	/* MACH_HOST */
	eml_task_reference(new_task, parent_task);

	new_task->total_user_time.seconds = 0;
	new_task->total_user_time.microseconds = 0;
	new_task->total_system_time.seconds = 0;
	new_task->total_system_time.microseconds = 0;

	task_prof_init(new_task);

	if (parent_task != TASK_NULL) {
#if	MACH_HOST
		/*
		 * Freeze the parent, so that parent_task->processor_set
		 * cannot change.
		 */
		task_freeze(parent_task);
#endif	/* MACH_HOST */
		pset = parent_task->processor_set;
		if (!pset->active)
			pset = &default_pset;
		new_task->priority = parent_task->priority;
		new_task->max_priority = parent_task->max_priority;
		new_task->sched_data = parent_task->sched_data;
		new_task->policy = parent_task->policy;
                new_task->wired_ledger_port = ledger_copy(
			convert_port_to_ledger(parent_task->wired_ledger_port));
                new_task->paged_ledger_port = ledger_copy(
			convert_port_to_ledger(parent_task->paged_ledger_port));
	}
	else {
		pset = &default_pset;
		new_task->priority = BASEPRI_USER;
                new_task->max_priority = BASEPRI_USER;
                new_task->sched_data = 0;
                new_task->policy = POLICY_TIMESHARE;
                new_task->wired_ledger_port = ledger_copy(root_wired_ledger);
                new_task->paged_ledger_port = ledger_copy(root_paged_ledger);
	}
	new_task->sec_token = task_identity_new();	/* #747: its own */
	new_task->itk_space->is_identity = urmach_identity_of(new_task->sec_token);
	pset_lock(pset);
	pset_add_task(pset, new_task);
	pset_unlock(pset);
#if	MACH_HOST
	if (parent_task != TASK_NULL)
		task_unfreeze(parent_task);
#endif	/* MACH_HOST */

#if	FAST_TAS
 	if (inherit_memory) {
 		new_task->fast_tas_base = parent_task->fast_tas_base;
 		new_task->fast_tas_end  = parent_task->fast_tas_end;
 	} else {
 		new_task->fast_tas_base = (vm_offset_t)0;
 		new_task->fast_tas_end  = (vm_offset_t)0;
 	}
#endif	/* FAST_TAS */

	ipc_task_enable(new_task);


#if	TASK_SWAPPER
	task_swapout_eligible(new_task);
#endif	/* TASK_SWAPPER */

#if	MACH_ASSERT
	if (watchacts & WA_TASK)
	    printf("*** task_create_local(par=%p inh=%x) == %p\n",
			parent_task, inherit_memory, new_task);
#endif	/* MACH_ASSERT */

	*child_task = new_task;
	return(KERN_SUCCESS);
}

/*
 *	task_free:
 *
 *	Called by task_deallocate when the task's reference count drops to zero.
 *	Task is locked.
 */
void
task_free( register task_t	task )
{
	register processor_set_t pset;


#if	MACH_ASSERT
	assert(task != 0);
	assert(task->maker == TASK_NULL && queue_empty(&task->unstarted));
	if (watchacts & (WA_EXIT|WA_TASK))
	    printf("task_free(%p(%d)) map ref %d\n", task, task->ref_count,
			task->map->ref_count);
#endif	/* MACH_ASSERT */

#if	TASK_SWAPPER
	/* task_terminate guarantees that this task is off the list */
	assert((task->swap_state & TASK_SW_ELIGIBLE) == 0);
#endif	/* TASK_SWAPPER */

	eml_task_deallocate(task);

	/*
	 * Temporarily restore the reference we dropped above, then
	 * freeze the task so that the task->processor_set field
	 * cannot change. In the !MACH_HOST case, the logic can be
	 * simplified, since the default_pset is the only pset.
	 */
	++task->ref_count;
	task_unlock(task);
#if	MACH_HOST
	task_freeze(task);
#endif	/* MACH_HOST */
	
	pset = task->processor_set;
	pset_lock(pset);
	task_lock(task);
	if (--task->ref_count > 0) {
		/*
		 * A new reference appeared (probably from the pset).
		 * Back out. Must unfreeze inline since we'already
		 * dropped our reference.
		 */
#if	MACH_HOST
		task_unfreeze_locked(task);
#endif	/* MACH_HOST */
		task_unlock(task);
		pset_unlock(pset);
		return;
	}
	ipc_port_release_send(task->wired_ledger_port);
	ipc_port_release_send(task->paged_ledger_port);
	pset_remove_task(pset,task);
	task_unlock(task);
	pset_unlock(pset);
	pset_deallocate(pset);
	if (task->kernel_loaded)
	    vm_map_remove(kernel_map, task->map->min_offset,
			  task->map->max_offset, VM_MAP_NO_FLAGS);
	vm_map_deallocate(task->map);
	is_release(task->itk_space);
	task_prof_deallocate(task);
	zfree(task_zone, (vm_offset_t) task);
}

/*
 * task_act_iterate
 *
 * Ignores returncodes from called function.
 * Already locked: Task
 */
void
task_act_iterate(task_t task, kern_return_t (*func)(thread_t inc))
{
	thread_t inc, ninc;
#if	MACH_ASSERT
	int c1 = task->thread_count, c2 = 0;
	if (watchacts & WA_TASK)
	    printf("\ttask_act_iterate(task=%p, func=%p)\n", task, func);
#endif	/* MACH_ASSERT */

	/* During iteration, find the next one _before_ calling the function,
	   because the function might remove the thread from the task.  */
	for (inc  = (thread_t)queue_first(&task->threads);
	     inc != (thread_t)&task->threads;
	     inc  = ninc) {
		ninc = (thread_t)queue_next(&inc->task_threads);
#if MACH_ASSERT
		c2++;
#endif
		(void) (*func)(inc);
	}

#if MACH_ASSERT
	if (c1 != c2) {
		printf("task_act_iterate: thr_act_count %d not %d\n", c1, c2);
		/* Recount in case above (*func)() changed list */
		for (c2 = 0, inc  = (thread_t)queue_first(&task->threads);
			     inc != (thread_t)&task->threads; inc  = ninc) {
		    ninc = (thread_t)queue_next(&inc->task_threads);
		    c2++;
		}
		printf("\t reset thr_act_count to %d\n",
					task->thread_count = c2);
	}
#endif
}

void
task_deallocate( task_t task )
{
	if (task != TASK_NULL) {
	    int x;
	    task_lock(task);
	    x = --task->ref_count;
	    if (x == 0)
		task_free(task);	/* unlocks task */
	    else
		task_unlock(task);
	}
}

void
task_reference( register task_t task )
{
	if (task != TASK_NULL) {
	    task_lock(task);
	    task->ref_count++;
	    task_unlock(task);
	}
}

/*
 *	task_terminate:
 *
 *	Terminate the specified task.  See comments on thread_terminate
 *	(kern/thread.c) about problems with terminating the "current task."
 */
kern_return_t
task_terminate(
	register task_t	task)
{
	register thread_t	cur_thread;
	register queue_head_t	*list;
	register task_t		cur_task;

	if (task == TASK_NULL)
		return(KERN_INVALID_ARGUMENT);

	assert(task != kernel_task);

	list = &task->threads;
	cur_task = current_task();
	cur_thread = current_thread();

#if	TASK_SWAPPER
	/*
	 *	If task is not resident (swapped out, or being swapped
	 *	out), we want to bring it back in (this can block).
	 *	NOTE: The only way that this can happen in the current
	 *	system is if the task is swapped while it has a thread
	 *	in exit(), and the thread does not hit a clean point
	 *	to swap itself before getting here.  
	 *	Terminating other tasks is another way to this code, but
	 *	it is not yet fully supported.
	 *	The task_swapin is unconditional.  It used to be done
	 *	only if the task is not resident.  Swapping in a
	 *	resident task will prevent it from being swapped out 
	 *	while it terminates.
	 */
	task_swapin(task, TRUE);	/* TRUE means make it unswappable */
#endif	/* TASK_SWAPPER */

	/*
	 *	Deactivate task so that it can't be terminated again,
	 *	and so lengthy operations in progress will abort.
	 *
	 *	If the current thread is in this task, remove it from
	 *	the task's thread list to keep the thread-termination
	 *	loop simple.
	 */
	if (task == cur_task) {
		task_lock(task);
		if (!task->active) {
			/*
			 *	Task is already being terminated.
			 */
			task_unlock(task);
			thread_block();
			return(KERN_FAILURE);
		}

		task_hold_locked(task);

		task->active = FALSE;

		/*
		 *	Make sure current thread is not being terminated.
		 */
		mutex_lock(&task->thread_list_lock);
		thread_mutex_lock(cur_thread);
		if (!cur_thread->active) {
			thread_mutex_unlock(cur_thread);
			mutex_unlock(&task->thread_list_lock);
			task_unlock(task);
			thread_terminate(cur_thread);
			return(KERN_FAILURE);
		}

		/*
		 * make sure that this thread is the last one in the list
		 */
		queue_remove(list, cur_thread, thread_t, task_threads);
		queue_enter(list, cur_thread, thread_t, task_threads);
		thread_mutex_unlock(cur_thread);
		mutex_unlock(&task->thread_list_lock);

		/*
		 *	Shut down this thread's ipc now because it must
		 *	be left alone to terminate the task.
		 */
		ipc_thr_act_disable(cur_thread);
		ipc_thr_act_terminate(cur_thread);
	}
	else {
		/*
		 *	Lock both current and victim task to check for
		 *	potential deadlock.
		 */
		if (task < cur_task) {
			task_lock(task);
			task_lock(cur_task);
		}
		else {
			task_lock(cur_task);
			task_lock(task);
		}
		/*
		 *	Check if current thread or task is being terminated.
		 *
		 *	#380: do NOT thread_mutex_lock(cur_thread) here.  With
		 *	BOTH task locks held it would nest that thread's lock under
		 *	the victim's task lock; against the concurrent teardown of the
		 *	victim's own threads that deadlocked intermittently, when a
		 *	thread had two locks and this tried for the second for ever
		 *	(the SMP task_terminate hang hit by proc's SIGKILL and by the
		 *	reboot sweep, #379).  We only need
		 *	to bail if our own task/thread is itself being torn down:
		 *	cur_task->active is stable under the task_lock(cur_task) we
		 *	already hold, and the current thread is by definition running,
		 *	so a plain read of cur_thread->active suffices for this
		 *	best-effort guard -- no lock nesting required.
		 */
		if ((!cur_task->active) || (!cur_thread->active)) {
			/*
			 * Current task or thread is being terminated.
			 */
			task_unlock(task);
			task_unlock(cur_task);
			return(KERN_FAILURE);
		}
		task_unlock(cur_task);

		if (!task->active) {
			/*
			 *	Task is already being terminated.
			 */
			task_unlock(task);
			thread_block();
			return(KERN_FAILURE);
		}
		task_hold_locked(task);
		task->active = FALSE;
	}
	task_end_locked(task);

	return(KERN_SUCCESS);
}

/*
 *	The end of a task that is locked, held (task_hold_locked()) and no
 *	longer active.  It is not locked any more when this returns, and the
 *	reference that it had for being active is gone.
 */
static void
task_end_locked(
	task_t	task)
{
	register queue_head_t	*list = &task->threads;
	register thread_t	thread;

	/*
	 *	Prevent further execution of the task.  ipc_task_disable
	 *	prevents further task operations via the task port.
	 *	If this is the current task, the current thread will
	 *	be left running.
	 */
	ipc_task_disable(task);
	task_wait_locked(task);

	/*
	 *	#1205: off its maker's list, if nobody has started it; and what
	 *	it had made itself and nobody has started ends here, before the
	 *	task's port becomes a dead name (ipc_task_terminate(), below):
	 *	who learns of the maker's end by that has had the ends of these.
	 *
	 *	Before the threads go, because one that ends its own task is
	 *	aborted in the loop, and after that no wait of its lasts.
	 */
	task_unlock(task);
	task_deallocate(task_leave_maker(task));
	task_end_made_by(task);
	task_lock(task);

	/*
	 *	Terminate each thread in the task.  Depending on the
	 *	state of the thread, this can mean a number of things.
	 *	However, we just call thread_terminate(), which
	 *	takes care of all cases (see that code for details).
	 *
         *      The task_port is closed down, so no more thread_create
         *      operations can be done.  Thread_terminate closes the
         *      thread port for each thread; when that is done, the
         *      thread will eventually disappear.  Thus the loop will
         *      terminate.
	 *	Need to call thread_block() inside loop because some
         *      other thread (e.g., the reaper) may have to run to get rid
         *      of all references to the thread; it won't vanish from
         *      the task's thread list until the last one is gone.
         */
        while (!queue_empty(list)) {
                thread = (thread_t) queue_first(list);
                thread_reference(thread);
                task_unlock(task);
                thread_terminate(thread);
                thread_deallocate(thread);
                task_lock(task);
        }
        task_unlock(task);

	/*
	 *	Give back the hardware this task was driving (#513).
	 *
	 *	🔴 HERE, AND NOT ON THE FREE PATH.  device_master holds a reference
	 *	on the task for every DMA region it recorded, so this task's count
	 *	cannot reach zero until this call has run: a hook in task_free()
	 *	would be waiting for an event only the hook itself can cause.
	 *
	 *	🔑 And here rather than earlier: none of the task's threads is on
	 *	a processor any more, and its vm_map is still alive for the
	 *	buffer mappings to be taken down through.  #1210: one can be
	 *	asleep inside a device RPC, though, and go on with it when it
	 *	wakes up, after all this -- or another task be inside one that
	 *	names this.  What such a call would write down for a task that
	 *	is not active any more is refused (task_has_ended(),
	 *	device/device_master.c).
	 *
	 *	🔑 ABOVE ipc_task_terminate(), AND THAT ORDER IS OBSERVABLE.  The
	 *	task port becomes a dead name in there, so every dead-name
	 *	notification in the system -- bootstrap's, and the HAL's for a
	 *	driver port -- is delivered AFTER this has run.  Anyone who learns
	 *	of the death that way is therefore guaranteed the devices are
	 *	already back, with no handshake needed to say so.
	 */
	device_master_task_terminating(task);

	/*
	 *	#1007: and the revocations of the tokens it owned, which nobody
	 *	can present again.  Here too, above ipc_task_terminate(): cap_server
	 *	learns of the death from a dead-name notification, and what it
	 *	revokes then finds the owner gone and is given no entry (kern/cap.c).
	 */
	cap_task_terminating(task);

	/*
	 *	Destroy all synchronizers owned by the task.
	 */
	task_synchronizer_destroy_all(task);

	/*
	 *	Shut down IPC.
	 */
	ipc_task_terminate(task);

	/*
	 *	Deallocate the task's reference to itself.
	 */
	task_deallocate(task);
}

/*
 *	task_hold_locked:
 *
 *	Suspend execution of the specified task.
 *	This is a recursive-style suspension of the task, a count of
 *	suspends is maintained.
 *
 * 	CONDITIONS: the task is locked.
 */
kern_return_t
task_hold_locked(
	register task_t	task)
{
	register queue_head_t	*list;
	register thread_t	thread, cur_thread;

	cur_thread = current_thread();

	if (!task->active) {
		return(KERN_FAILURE);
	}

	task->suspend_count++;

	/*
	 *	Iterate through all the threads and hold them.
	 *	Do not hold the current thread if it is within the
	 *	task.
	 */
	list = &task->threads;
	thread = (thread_t) queue_first(list);
	while (!queue_end(list, (queue_entry_t) thread)) {
		/*
		 * #344: guard against a corrupted list of threads.  Terminating
		 * a task whose kernel structures were scribbled (e.g. a task
		 * that crashed with a wild user jump left task->threads.next at
		 * a near-NULL garbage value) made thread_mutex_lock() fault on
		 * the bogus thread at IF=0 and panic the kernel -- one bad task
		 * must not take the whole system down.  A thread must be at a
		 * pointer-aligned kernel VA; if it isn't, bail loudly instead of
		 * faulting.
		 */
		if ((vm_offset_t) thread < VM_MIN_KERNEL_ADDRESS ||
		    ((vm_offset_t) thread & (sizeof(vm_offset_t) - 1))) {
			printf("task_hold_locked: corrupt threads in task %p "
			       "(thread=%p) -- aborting hold\n",
			       (void *)task, (void *)thread);
			break;
		}
		thread_mutex_lock(thread);
		thread_hold(thread);
		thread_mutex_unlock(thread);
		thread = (thread_t) queue_next(&thread->task_threads);
	}
	return(KERN_SUCCESS);
}


kern_return_t
task_release(
	register task_t	task)
{
	register queue_head_t	*list;
	register thread_t	thread, next;

	task_lock(task);
	if (!task->active) {
		task_unlock(task);
		return(KERN_FAILURE);
	}

	task->suspend_count--;

	/*
	 *	Iterate through all the threads and release them.
	 */
	list = &task->threads;
	thread = (thread_t) queue_first(list);
	while (!queue_end(list, (queue_entry_t) thread)) {
		next = (thread_t) queue_next(&thread->task_threads);
		thread_mutex_lock(thread);
		thread_release(thread);
		thread_mutex_unlock(thread);
		thread = next;
	}
	task_unlock(task);
	return(KERN_SUCCESS);
}

kern_return_t
task_threads(
	task_t			task,
	thread_act_port_array_t	*thread_list,
	mach_msg_type_number_t	*count)
{
	unsigned int		actual;	/* this many threads */
	thread_t		thread;
	thread_t		*threads;
	int			i, j;
	boolean_t rt = FALSE; /* ### This boolean is FALSE, because there
			       * currently exists no mechanism to determine
			       * whether or not the reply port is an RT port
			       */


	vm_size_t size, size_needed;
	vm_offset_t addr = 0;

	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	size = 0; addr = 0;

	for (;;) {
		task_lock(task);
		if (!task->active) {
			task_unlock(task);
			if (size != 0)
				KFREE(addr, size, rt);
			return KERN_FAILURE;
		}

		actual = task->thread_count;

		/* do we have the memory we need? */
		/*
		 * One POINTER per thread, not one name (#415): the array is
		 * filled with thread_t and then converted in place to
		 * ipc_port_t, both of which are wider than a name here.  The
		 * count is the caller's task's thread count.
		 */
		size_needed = ipc_port_array_size(actual);
		if (size_needed <= size)
			break;

		/* unlock the task and allocate more memory */
		task_unlock(task);

		if (size != 0)
			KFREE(addr, size, rt);

		assert(size_needed > 0);
		size = size_needed;

		addr = KALLOC(size, rt);
		if (addr == 0)
			return KERN_RESOURCE_SHORTAGE;
	}

	/* OK, have memory and the task is locked & active */
	threads = (thread_t *) addr;

	for (i = j = 0, thread = (thread_t) queue_first(&task->threads);
	     i < actual;
	     i++, thread = (thread_t) queue_next(&thread->task_threads)) {
		thread_reference(thread);
		threads[j++] = thread;
	}
	assert(queue_end(&task->threads, (queue_entry_t) thread));
	actual = j;

	/* can unlock task now that we've got the thread refs */
	task_unlock(task);

	if (actual == 0) {
		/* no threads, so return null pointer and deallocate memory */

		*thread_list = 0;
		*count = 0;

		if (size != 0)
			KFREE(addr, size, rt);
	} else {
		/* if we allocated too much, must copy */

		if (size_needed < size) {
			vm_offset_t newaddr;

			newaddr = KALLOC(size_needed, rt);
			if (newaddr == 0) {
				for (i = 0; i < actual; i++)
					thread_deallocate(threads[i]);
				KFREE(addr, size, rt);
				return KERN_RESOURCE_SHORTAGE;
			}

			bcopy((char *) addr, (char *) newaddr, size_needed);
			KFREE(addr, size, rt);
			threads = (thread_t *) newaddr;
		}

		*thread_list = (mach_port_t *) threads;
		*count = actual;

		/* do the conversion that Mig should handle */

		for (i = 0; i < actual; i++)
			((ipc_port_t *) threads)[i] =
				convert_thread_to_port(threads[i]);
	}

	return KERN_SUCCESS;
}

kern_return_t
task_suspend(
	register task_t		task)
{
	if (task == TASK_NULL)
		return (KERN_INVALID_ARGUMENT);

	task_lock(task);
	if (!task->active) {
		task_unlock(task);
		return (KERN_FAILURE);
	}
	if ((task->user_stop_count)++ > 0) {
		/*
		 *	If the stop count was positive, the task is
		 *	already stopped and we can exit.
		 */
		task_unlock(task);
		return (KERN_SUCCESS);
	}

	/*
	 *	Hold all of the threads in the task, and wait for
	 *	them to stop.  If the current thread is within
	 *	this task, hold it separately so that all of the
	 *	other threads can stop first.
	 */
	if (task_hold_locked(task) != KERN_SUCCESS) {
		task_unlock(task);
		return (KERN_FAILURE);
	}

	task_wait_locked(task);
	task_unlock(task);
	return (KERN_SUCCESS);
}

/*
 * Wait for all threads in task to stop.  Called with task locked, and returns
 * so; the lock is let go of and taken again on the way.
 *
 * 🔴 THE REFERENCE TAKEN HERE GOES WITH THE TASK UNLOCKED (#414).
 *
 * It keeps a thread for as long as this waits for it, and it can be the last
 * there is: a thread that dies meanwhile takes itself off the list, and the
 * reaper, woken by the same switch that wakes this thread, gives up the dead
 * one's own.  If the reaper is first, thread_deallocate() goes on to
 * free the thread, and that to task_deallocate(), which takes the lock this
 * thread has.  It slept on its own mutex for ever, and the reaper slept behind
 * it in the task's next task_deallocate(), so that no thread of any task was
 * freed again in that boot, and nothing said so.  task_terminate() comes here,
 * and task_suspend() too.
 */
void
task_wait_locked(
	register task_t		task)
{
	register queue_head_t	*list;
	register thread_t	thread, refd_thread, last_thread;
	register thread_t	cur_thr;

	cur_thr = current_thread();
	/*
	 *	Iterate through all the thread's and wait for them to
	 *	stop.  Do not wait for the current thread if it is within
	 *	the task.
	 */
	list = &task->threads;
	refd_thread = THREAD_NULL;
	while (1) {
		thread = (thread_t) queue_first(list);
		while (!queue_end(list, (queue_entry_t) thread)) {
			/*
			 * #344: same guard as task_hold_locked.  Terminating a task
			 * whose threads list was scribbled with user-register garbage
			 * (head = a user VA like 0x080985b4) made thread_mutex_lock()
			 * mutex_lock a near-NULL address (cr2=0x1f3) and panic at IF=0.
			 * A thread must be at a pointer-aligned kernel VA; bail loudly.
			 */
			if ((vm_offset_t) thread < VM_MIN_KERNEL_ADDRESS ||
			    ((vm_offset_t) thread & (sizeof(vm_offset_t) - 1))) {
				printf("task_wait_locked: corrupt threads in task %p "
				       "(thread=%p) -- aborting wait\n",
				       (void *)task, (void *)thread);
				/*
				 * Point thread at the list sentinel so BOTH this inner
				 * loop and the outer while(1) see queue_end() and stop;
				 * a bare break would re-enter the outer loop on the same
				 * corrupt head and spin forever.
				 */
				thread = (thread_t) list;
				break;
			}
			thread_mutex_lock(thread);
			if (thread != cur_thr) {
				last_thread = refd_thread;
				refd_thread = thread;
				thread_reference(thread);
				thread_mutex_unlock(thread);
				task_unlock(task);
				thread_deallocate(last_thread);
				(void)thread_wait(thread);
				task_lock(task);
				thread_mutex_lock(thread);
				if (!thread->active) {
					thread_mutex_unlock(thread);
					break;
				}
			}
			thread_mutex_unlock(thread);
			thread = (thread_t) queue_next(&thread->task_threads);
		}
	    	if (queue_end(list, (queue_entry_t)thread))
			break;
	}
	if (refd_thread != THREAD_NULL) {
		task_unlock(task);
		thread_deallocate(refd_thread);
		task_lock(task);
	}
}

kern_return_t 
task_resume(register task_t task)
{
	register boolean_t	release;

	if (task == TASK_NULL)
		return(KERN_INVALID_ARGUMENT);

	release = FALSE;
	task_lock(task);
	if (!task->active) {
		task_unlock(task);
		return(KERN_FAILURE);
	}
	if (task->user_stop_count > 0) {
		if (--(task->user_stop_count) == 0)
	    		release = TRUE;
	}
	else {
		task_unlock(task);
		return(KERN_FAILURE);
	}
	task_unlock(task);

	/*
	 *	Release the task if necessary.
	 */
	if (release)
		return(task_release(task));

	return(KERN_SUCCESS);
}

kern_return_t
task_set_security_token(
        task_t		task,
        host_t		host_security,
        security_token_t sec_token)
{
	/*
	 * 🔴 #747: A TASK'S IDENTITY IS NOT SET, BY ANYBODY.  The security token
	 * is the identity the kernel gave the task when it made it, stamped on
	 * every message the task sends, and capabilities are issued to it: a
	 * holder of the host security port that could set it could make a task
	 * any other task, and hold that task's capabilities.  Nothing in the
	 * tree called this.
	 */
	(void)task;
	(void)host_security;
	(void)sec_token;
	return(KERN_NO_ACCESS);
}

/*
 * Utility routine to set a ledger
 */
kern_return_t
task_set_ledger(
        task_t		task,
        ledger_t	wired,
        ledger_t	paged)
{
	if (task == TASK_NULL)
		return(KERN_INVALID_ARGUMENT);

        task_lock(task);
        if (wired) {
                ipc_port_release_send(task->wired_ledger_port);
                task->wired_ledger_port = ledger_copy(wired);
        }                
        if (paged) {
                ipc_port_release_send(task->paged_ledger_port);
                task->paged_ledger_port = ledger_copy(paged);
        }                
        task_unlock(task);

        return(KERN_SUCCESS);
}

kern_return_t
task_set_info(
	task_t		task,
	task_flavor_t	flavor,
	task_info_t	task_info_in,		/* pointer to IN array */
	mach_msg_type_number_t	task_info_count)
{
	vm_map_t		map;

	if (task == TASK_NULL)
		return(KERN_INVALID_ARGUMENT);

	switch (flavor) {
	    case TASK_USER_DATA:
	    {
		register task_user_data_t	user_data;

		if (task_info_count < TASK_USER_DATA_COUNT) {
		    return (KERN_INVALID_ARGUMENT);
		}

		user_data = (task_user_data_t)task_info_in;
		task->user_data = user_data->user_data;
		break;
	    }
	    default:
		return (KERN_INVALID_ARGUMENT);
	}
	return (KERN_SUCCESS);
}

/*
 * #963: is the name in the `count' bytes at `name' one a task may carry?  The
 * name is the bytes up to the first NUL, or all of them if there is none:
 * at most URMACH_TASK_NAME_MAX - 1, each a printable ASCII character.  Its
 * length in *len if so.  Only the bytes the sender sent are read -- MIG has
 * checked `count' against the message's size, and nothing past it is the
 * sender's.  Nothing longer is cut: two devices cut to the same characters
 * could not be told apart.  Nothing that does not print gets into a log line
 * that names the task.
 */
static boolean_t
task_name_valid(
	const char		*name,
	mach_msg_type_number_t	count,
	vm_size_t		*len)
{
	vm_size_t	n;

	for (n = 0; n < count && name[n] != '\0'; n++) {
		unsigned char c = (unsigned char) name[n];

		if (c < 0x20 || c > 0x7e)
			return FALSE;
	}
	if (n > URMACH_TASK_NAME_MAX - 1)
		return FALSE;
	*len = n;
	return TRUE;
}

/*
 * #963: name `task', or take its name away with an empty one.  Whoever holds
 * the task's port may: the task itself, or whoever made it -- the HAL, for a
 * driver task (#964).  KERN_INVALID_ARGUMENT for a name task_name_valid()
 * refuses, and the old name stays.
 */
kern_return_t
urmach_task_set_name(
	task_t			task,
	urmach_task_name_t	name,
	mach_msg_type_number_t	nameCnt)
{
	char		buf[URMACH_TASK_NAME_MAX];
	vm_size_t	len;

	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;
	if (!task_name_valid(name, nameCnt, &len))
		return KERN_INVALID_ARGUMENT;
	bzero(buf, sizeof buf);
	bcopy(name, buf, len);
	task_lock(task);
	bcopy(buf, task->name, sizeof task->name);
	task_unlock(task);
	return KERN_SUCCESS;
}

/*
 * #963: `task''s name and its terminator, read whole under the task's lock
 * -- "" for none.  *nameCnt says on the way in how much room the caller
 * gave, and on the way out how much was written; room for less than the name
 * and its terminator is KERN_INVALID_ARGUMENT, with nothing written.
 */
kern_return_t
urmach_task_get_name(
	task_t			task,
	urmach_task_name_t	name,
	mach_msg_type_number_t	*nameCnt)
{
	char		buf[URMACH_TASK_NAME_MAX];
	vm_size_t	len;

	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;
	task_lock(task);
	bcopy(task->name, buf, sizeof buf);
	task_unlock(task);
	buf[URMACH_TASK_NAME_MAX - 1] = '\0';
	len = strlen(buf) + 1;
	if (*nameCnt < len)
		return KERN_INVALID_ARGUMENT;
	bcopy(buf, name, len);
	*nameCnt = (mach_msg_type_number_t) len;
	return KERN_SUCCESS;
}

/*
 * #963: `task''s name into `buf' (URMACH_TASK_NAME_MAX bytes) for a message
 * that names the task, and TRUE; "-" and FALSE for a task with none.  With no
 * lock taken, since the messages that call it are printed under locks of
 * their own, or at a fault.  A rename at that moment can show part of each
 * name -- each printable, as the field never holds anything else -- and the
 * copy is terminated whatever it read.
 */
boolean_t
task_name_for_message(
	task_t		task,
	char		*buf)
{
	if (task != TASK_NULL)
		bcopy(task->name, buf, URMACH_TASK_NAME_MAX);
	if (task == TASK_NULL || buf[0] == '\0') {
		buf[0] = '-';
		buf[1] = '\0';
		return FALSE;
	}
	buf[URMACH_TASK_NAME_MAX - 1] = '\0';
	return TRUE;
}

kern_return_t
task_info(
	task_t			task,
	task_flavor_t		flavor,
	task_info_t		task_info_out,
	mach_msg_type_number_t	*task_info_count)
{
	thread_t	thread;
	vm_map_t	map;

	if (task == TASK_NULL)
		return(KERN_INVALID_ARGUMENT);

	switch (flavor) {
	    case TASK_USER_DATA:
	    {
		register task_user_data_t	user_data;

		if (*task_info_count < TASK_USER_DATA_COUNT) {
		    return (KERN_INVALID_ARGUMENT);
		}

		user_data = (task_user_data_t)task_info_out;
		user_data->user_data = task->user_data;
		*task_info_count = TASK_USER_DATA_COUNT;
		break;
	    }

	    case TASK_BASIC_INFO:
	    {
		register task_basic_info_t	basic_info;

		if (*task_info_count < TASK_BASIC_INFO_COUNT) {
		    return(KERN_INVALID_ARGUMENT);
		}

		basic_info = (task_basic_info_t) task_info_out;

		/*
		 * #851: the structure has holes on x86-64, 8 bytes, and what
		 * it is written into is a kalloc() reply or the kernel stack.
		 */
		bzero((char *) basic_info, sizeof (*basic_info));

		map = (task == kernel_task) ? kernel_map : task->map;

		basic_info->virtual_size  = map->size;
		basic_info->resident_size = pmap_resident_count(map->pmap)
						   * PAGE_SIZE;

		task_lock(task);
		basic_info->policy = task->policy;
		basic_info->suspend_count = task->user_stop_count;
		basic_info->user_time.seconds
				= task->total_user_time.seconds;
		basic_info->user_time.microseconds
				= task->total_user_time.microseconds;
		basic_info->system_time.seconds
				= task->total_system_time.seconds;
		basic_info->system_time.microseconds 
				= task->total_system_time.microseconds;
		task_unlock(task);

		*task_info_count = TASK_BASIC_INFO_COUNT;
		break;
	    }

	    case TASK_THREAD_TIMES_INFO:
	    {
		register task_thread_times_info_t times_info;

		if (*task_info_count < TASK_THREAD_TIMES_INFO_COUNT) {
		    return (KERN_INVALID_ARGUMENT);
		}

		times_info = (task_thread_times_info_t) task_info_out;
		times_info->user_time.seconds = 0;
		times_info->user_time.microseconds = 0;
		times_info->system_time.seconds = 0;
		times_info->system_time.microseconds = 0;

		task_lock(task);
		queue_iterate(&task->threads, thread,
			      thread_t, task_threads)
		{
		    time_value_t user_time, system_time;
		    spl_t	 s;

		    thread_mutex_lock(thread);

		    s = splsched();
		    thread_lock(thread);

		    thread_read_times(thread, &user_time, &system_time);

		    thread_unlock(thread);
		    splx(s);
		    thread_mutex_unlock(thread);

		    time_value_add(&times_info->user_time, &user_time);
		    time_value_add(&times_info->system_time, &system_time);
		}
		task_unlock(task);

		*task_info_count = TASK_THREAD_TIMES_INFO_COUNT;
		break;
	    }

	    case TASK_SCHED_FIFO_INFO:
	    {
		register policy_fifo_base_t	fifo_base;

		if (*task_info_count < POLICY_FIFO_BASE_COUNT)
			return(KERN_INVALID_ARGUMENT);

		fifo_base = (policy_fifo_base_t) task_info_out;

		task_lock(task);
		if (task->policy != POLICY_FIFO) {
			task_unlock(task);
			return(KERN_INVALID_POLICY);
		}
		fifo_base->base_priority = task->priority;
		task_unlock(task);

		*task_info_count = POLICY_FIFO_BASE_COUNT;
		break;
	    }

	    case TASK_SCHED_RR_INFO:
	    {
		register policy_rr_base_t	rr_base;

		if (*task_info_count < POLICY_RR_BASE_COUNT)
			return(KERN_INVALID_ARGUMENT);

		rr_base = (policy_rr_base_t) task_info_out;

		task_lock(task);
		if (task->policy != POLICY_RR) {
			task_unlock(task);
			return(KERN_INVALID_POLICY);
		}
		rr_base->base_priority = task->priority;
		rr_base->quantum = (task->sched_data * tick)/1000;
		task_unlock(task);

		*task_info_count = POLICY_RR_BASE_COUNT;
		break;
	    }

	    case TASK_SCHED_TIMESHARE_INFO:
	    {
		register policy_timeshare_base_t	ts_base;

		if (*task_info_count < POLICY_TIMESHARE_BASE_COUNT)
			return(KERN_INVALID_ARGUMENT);

		ts_base = (policy_timeshare_base_t) task_info_out;

		task_lock(task);
		if (task->policy != POLICY_TIMESHARE) {
			task_unlock(task);
			return(KERN_INVALID_POLICY);
		}
		ts_base->base_priority = task->priority;
		task_unlock(task);

		*task_info_count = POLICY_TIMESHARE_BASE_COUNT;
		break;
	    }

            case TASK_SECURITY_TOKEN:
	    {
                register security_token_t	*sec_token_p;

		if (*task_info_count < TASK_SECURITY_TOKEN_COUNT) {
		    return(KERN_INVALID_ARGUMENT);
		}

		sec_token_p = (security_token_t *) task_info_out;

		task_lock(task);
		*sec_token_p = task->sec_token;
		task_unlock(task);

		*task_info_count = TASK_SECURITY_TOKEN_COUNT;
                break;
            }
            
	    default:
		return (KERN_INVALID_ARGUMENT);
	}

	return(KERN_SUCCESS);
}

#if	MACH_HOST

processor_set_t
task_move(
	task_t				task,
	processor_set_t			new_pset)
{
	register processor_set_t	pset = task->processor_set;
	int				max_priority;

	/*
	 *	The sets before the task, as where a thread is made: this
	 *	locked them after it, and the two could sleep on each other for
	 *	good (#1073).
	 */
	new_pset = pset_lock_two(pset, new_pset);
	task_lock(task);

        /*
         *      Reset policy and priorities if needed.
         *
         *      There are three rules for tasks under assignment:
         *
         *      (1) If the new pset has the old policy enabled, keep the
         *          old policy. Otherwise, use the default policy for the pset.
         *      (2) The new limits will be the pset limits for the new policy.
         *      (3) The new base will be the same as the old base unless either
         *              (a) the new policy changed to the pset default policy;
         *                  in this case, the new base is the default policy
         *                  base,
         *          or
         *              (b) the new limits are different from the old limits;
         *                  in this case, the new base is the new limits.
         */
        max_priority = pset_max_priority(new_pset, task->policy);
        if ((task->policy & new_pset->policies) == 0) {
                task->policy = new_pset->policy_default;
		task->sched_data = pset_sched_data(new_pset, task->policy);
                task->priority = pset_base_priority(new_pset, task->policy);
        	max_priority = pset_max_priority(new_pset, task->policy);
        }
        else if (task->max_priority != max_priority) {
                task->priority = max_priority;
        }

        task->max_priority = max_priority;

	if (pset != new_pset) {
		pset_remove_task(pset, task);
		pset_add_task(new_pset, task);
	}

	task_unlock(task);
	pset_unlock_two(pset, new_pset);
	if (pset != new_pset)
		pset_deallocate(pset);
	return(new_pset);
}

/*
 *	task_assign:
 *
 *	Change the assigned processor set for the task
 */
kern_return_t
task_assign(
	task_t				task,
	processor_set_t			new_pset,
	boolean_t			assign_threads)
{
	kern_return_t			ret = KERN_SUCCESS, kr;
	thread_t			thread, *threads = (thread_t *) 0;
	boolean_t			self = FALSE;	/* our own is there */
	int				i, n = 0, room = 0;

	if (task == TASK_NULL || new_pset == PROCESSOR_SET_NULL) {
		return(KERN_INVALID_ARGUMENT);
	}

	/*
	 *	Until it is unfrozen the task stays in the set we put it in, and
	 *	no thread is made in it (thread_create_in()): those it has now
	 *	are all there are to move.  They are listed here, each with a
	 *	reference, for they may end meanwhile (#1073): the walk that
	 *	moved them one by one, with the task unlocked for each, followed
	 *	the link of one that had ended.
	 */
	task_freeze(task);

	if (assign_threads) {
		task_lock(task);
		room = task->thread_count;
		task_unlock(task);
	}
	if (room > 0) {
		threads = (thread_t *) kalloc(room * sizeof *threads);
		if (threads == (thread_t *) 0) {
			task_unfreeze(task);
			return(KERN_RESOURCE_SHORTAGE);
		}
	}

	new_pset = task_move(task, new_pset);

	if (room > 0) {
		task_lock(task);
		queue_iterate(&task->threads, thread, thread_t, task_threads) {
			if (thread == current_thread()) {
				self = TRUE;
				continue;
			}
			assert(n < room);
			thread_reference(thread);
			threads[n++] = thread;
		}
		task_unlock(task);
	}

	/*
	 *	Do current thread last because new pset may be empty.  Its
	 *	assignment is frozen while the task's still is, so that no other
	 *	assignment of the task comes between the two.
	 */
	for (i = 0; i < n; i++) {
		thread_freeze(threads[i]);
		kr = thread_doassign(threads[i], new_pset, TRUE);
		if (kr != KERN_SUCCESS)
			ret = kr;
		thread_deallocate(threads[i]);		/* may block */
	}
	if (room > 0)
		kfree((vm_offset_t) threads, room * sizeof *threads);
	if (self)
		thread_freeze(current_thread());
	task_unfreeze(task);
	if (self) {
		kr = thread_doassign(current_thread(), new_pset, TRUE);
		if (kr != KERN_SUCCESS)
			ret = kr;
	}

	return(ret);
}
#else	/* MACH_HOST */
/*
 *	task_assign:
 *
 *	Change the assigned processor set for the task
 */
kern_return_t
task_assign(
	task_t		task,
	processor_set_t	new_pset,
	boolean_t	assign_threads)
{
#ifdef	lint
	task++; new_pset++; assign_threads++;
#endif	/* lint */
	return(KERN_FAILURE);
}
#endif	/* MACH_HOST */
	

/*
 *	task_assign_default:
 *
 *	Version of task_assign to assign to default processor set.
 */
kern_return_t
task_assign_default(
	task_t		task,
	boolean_t	assign_threads)
{
    return (task_assign(task, &default_pset, assign_threads));
}

/*
 *	task_get_assignment
 *
 *	Return name of processor set that task is assigned to.
 */
kern_return_t
task_get_assignment(
	task_t		task,
	processor_set_t	*pset)
{
	if (task == TASK_NULL)				/* #1211 */
		return(KERN_INVALID_ARGUMENT);
	if (!task->active)
		return(KERN_FAILURE);

#if	MACH_HOST
	/* A task that leaves its set may take its last reference (#1073) */
	task_freeze(task);
#endif	/* MACH_HOST */
	*pset = task->processor_set;
	pset_reference(*pset);
#if	MACH_HOST
	task_unfreeze(task);
#endif	/* MACH_HOST */
	return(KERN_SUCCESS);
}


/*
 *	task_max_priority
 *
 *	Set the maximum priority for a task. This does not affect threads
 *	within the task. Use thread_max_priority() to set their limits.
 */
kern_return_t
task_max_priority(
	task_t		task,
	processor_set_t	pset,
	int		max_priority)
{
    	kern_return_t       ret = KERN_SUCCESS;

    	if ((task == TASK_NULL) || (pset == PROCESSOR_SET_NULL) ||
            invalid_pri(max_priority))
            return(KERN_INVALID_ARGUMENT);

	task_lock(task);

    	/*
     	 *  Check for wrong processor set.
     	 */
    	if (pset != task->processor_set) {
		task_unlock(task);
		return(KERN_FAILURE);
    	}

        task->max_priority = max_priority;

        /*
         *      Reset priority if it violates new max priority
         */
        if (max_priority > task->priority) {
            task->priority = max_priority;
        }

    	task_unlock(task);

    	return(ret);
}


/*
 * 	task_policy
 *
 *	Set scheduling policy and parameters, both base and limit, for
 *	the given task. Policy must be a policy which is enabled for the
 *	processor set. Change contained threads if requested. 
 */
kern_return_t
task_policy(
	task_t			task,
        policy_t		policy,
        policy_base_t		base,
	mach_msg_type_number_t	count,
        boolean_t		set_limit,
        boolean_t		change)
{
	int lc;
        processor_set_t pset;
	policy_limit_t limit;
        policy_rr_limit_data_t rr_limit;
        policy_fifo_limit_data_t fifo_limit;
        policy_timeshare_limit_data_t ts_limit;
        kern_return_t ret = KERN_SUCCESS;
	int new_max;			/* set_limit's (#786) */
	boolean_t enabled;


	if (task == TASK_NULL)
		return(KERN_INVALID_ARGUMENT);
	if (invalid_policy(policy))
		return(KERN_INVALID_POLICY);

	/* pset may be freed once the task leaves it: named after, not read */
	task_lock(task);
	pset = task->processor_set;
	enabled = (pset->policies & policy) != 0;
	task_unlock(task);
	if (!enabled)
		return(KERN_INVALID_POLICY);

	if (set_limit) {
		/*
	 	 * 	Set scheduling limits to base priority.
		 */
		switch (policy) {
		case POLICY_RR:
		{
			policy_rr_base_t rr_base;

			if (count != POLICY_RR_BASE_COUNT)
				return(KERN_INVALID_ARGUMENT);
			lc = POLICY_RR_LIMIT_COUNT;
			rr_base = (policy_rr_base_t) base;
			rr_limit.max_priority = rr_base->base_priority;
			limit = (policy_limit_t) &rr_limit;
			new_max = rr_limit.max_priority;
			break;
		}

		case POLICY_FIFO:
		{
			policy_fifo_base_t fifo_base;

			if (count != POLICY_FIFO_BASE_COUNT)
				return(KERN_INVALID_ARGUMENT);
			lc = POLICY_FIFO_LIMIT_COUNT;
			fifo_base = (policy_fifo_base_t) base;
			fifo_limit.max_priority = fifo_base->base_priority;
			limit = (policy_limit_t) &fifo_limit;
			new_max = fifo_limit.max_priority;
			break;
		}

		case POLICY_TIMESHARE:
		{
			policy_timeshare_base_t ts_base;

			if (count != POLICY_TIMESHARE_BASE_COUNT)
				return(KERN_INVALID_ARGUMENT);
			lc = POLICY_TIMESHARE_LIMIT_COUNT;
			ts_base = (policy_timeshare_base_t) base;
			ts_limit.max_priority = ts_base->base_priority;
			limit = (policy_limit_t) &ts_limit;
			new_max = ts_limit.max_priority;
			break;
		}

		default:
			return(KERN_INVALID_POLICY);
		}

		/*
		 * 🔴 A limit is lowered here, never raised, as in
		 * thread_policy() (#786): this made the base it was given the
		 * task's limit, and with `change' every thread's, compared
		 * with nothing.  Raising one is task_set_policy()'s, with the
		 * set's control port.  Lower numbers are higher priorities.
		 */
		if (new_max < task->max_priority)
			return(KERN_POLICY_LIMIT);

	} else {
		/*
		 *	Use current scheduling limits. Ensure that the
		 *	new base priority will not exceed current limits.
		 */
                switch (policy) {
                case POLICY_RR:
		{
			policy_rr_base_t rr_base;

			if (count != POLICY_RR_BASE_COUNT)
				return(KERN_INVALID_ARGUMENT);
			lc = POLICY_RR_LIMIT_COUNT;
			rr_base = (policy_rr_base_t) base;
			if (rr_base->base_priority < task->max_priority) {
				ret = KERN_POLICY_LIMIT;
				break;
			}
                        rr_limit.max_priority = task->max_priority;
			limit = (policy_limit_t) &rr_limit;
                        break;
		}

                case POLICY_FIFO:
		{
			policy_fifo_base_t fifo_base;

			if (count != POLICY_FIFO_BASE_COUNT)
				return(KERN_INVALID_ARGUMENT);
			lc = POLICY_FIFO_LIMIT_COUNT;
			fifo_base = (policy_fifo_base_t) base;
			if (fifo_base->base_priority < task->max_priority) {
				ret = KERN_POLICY_LIMIT;
				break;
			}
                        fifo_limit.max_priority = task->max_priority;
			limit = (policy_limit_t) &fifo_limit;
                        break;
		}

                case POLICY_TIMESHARE:
		{
			policy_timeshare_base_t ts_base;

			if (count != POLICY_TIMESHARE_BASE_COUNT)
				return(KERN_INVALID_ARGUMENT);
			lc = POLICY_TIMESHARE_LIMIT_COUNT;
			ts_base = (policy_timeshare_base_t) base;
			if (ts_base->base_priority < task->max_priority) {
				ret = KERN_POLICY_LIMIT;
				break;
			}
                        ts_limit.max_priority = task->max_priority;
			limit = (policy_limit_t) &ts_limit;
                        break;
		}

                default:
                        return(KERN_INVALID_POLICY);
                }

	}

	if (ret != KERN_SUCCESS) 
		return(ret);

	ret = task_set_policy(task, pset, policy, base, count, 
                              limit, lc, change);
	
	return(ret);
}

/*
 *	task_set_policy
 *
 *	Set scheduling policy and parameters, both base and limit, for 
 *	the given task. Policy can be any policy implemented by the
 *	processor set, whether enabled or not. Change contained threads
 *	if requested.
 */
kern_return_t
task_set_policy(
	task_t			task,
	processor_set_t		pset,
	policy_t		policy,
	policy_base_t		base,
	mach_msg_type_number_t	base_count,
	policy_limit_t		limit,
	mach_msg_type_number_t	limit_count,
	boolean_t		change)
{
	kern_return_t ret = KERN_SUCCESS;

	if (task == TASK_NULL || pset == PROCESSOR_SET_NULL)
		return(KERN_INVALID_ARGUMENT);

	/* Locked, the task stays in its set until the policy is its (#1073) */
	task_lock(task);
	if (pset != task->processor_set) {
		task_unlock(task);
		return(KERN_FAILURE);
	}

	switch (policy) {
	case POLICY_RR:
	{
		int temp;
		policy_rr_base_t rr_base = (policy_rr_base_t) base;
		policy_rr_limit_t rr_limit = (policy_rr_limit_t) limit;

		if (base_count != POLICY_RR_BASE_COUNT || 
		    limit_count != POLICY_RR_LIMIT_COUNT) {
			ret = KERN_INVALID_ARGUMENT;
			break;
		}
		if (invalid_pri(rr_base->base_priority) ||
                    invalid_pri(rr_limit->max_priority) ||
		    invalid_rr_quantum(rr_base->quantum)) {	/* #787 */
			ret = KERN_INVALID_ARGUMENT;
			break;
		}
                temp = rr_base->quantum * 1000;
                if (temp % tick)
                    temp += tick;
                task->sched_data = temp/tick;
		task->priority = rr_base->base_priority;	
		task->max_priority = rr_limit->max_priority;	
		break;
	}

	case POLICY_FIFO:
	{
		policy_fifo_base_t fifo_base = (policy_fifo_base_t) base;
		policy_fifo_limit_t fifo_limit = (policy_fifo_limit_t) limit;

		if (base_count != POLICY_FIFO_BASE_COUNT || 
		    limit_count != POLICY_FIFO_LIMIT_COUNT) {
			ret = KERN_INVALID_ARGUMENT;
			break;
		}
		if (invalid_pri(fifo_base->base_priority) ||
 		    invalid_pri(fifo_limit->max_priority)) {
			ret = KERN_INVALID_ARGUMENT;
                        break;
                }
		task->sched_data = 0;
                task->priority = fifo_base->base_priority;        
		task->max_priority = fifo_limit->max_priority;	
                break;
	}

	case POLICY_TIMESHARE:
	{
		policy_timeshare_base_t ts_base = 
					(policy_timeshare_base_t) base;
		policy_timeshare_limit_t ts_limit = 
					(policy_timeshare_limit_t) limit;

		if (base_count != POLICY_TIMESHARE_BASE_COUNT || 
		    limit_count != POLICY_TIMESHARE_LIMIT_COUNT) {
			ret = KERN_INVALID_ARGUMENT;
			break;
		}
		if (invalid_pri(ts_base->base_priority) ||
 		    invalid_pri(ts_limit->max_priority)) {
			ret = KERN_INVALID_ARGUMENT;
                        break;
                }
		task->sched_data = 0;
                task->priority = ts_base->base_priority;        
		task->max_priority = ts_limit->max_priority;	
                break;
	}

	default:
		ret = KERN_INVALID_POLICY;
	}

	if (ret != KERN_SUCCESS) {
		task_unlock(task);
		return(ret);
	}

	task->policy = policy;

        if (change) {
		register thread_t	thread;
                register queue_head_t	*list;

                list = &task->threads;
		thread = (thread_t) queue_first(list);
                while (!queue_end(list, (queue_entry_t) thread)) {
			thread_set_policy(thread, pset, policy, 
                                          base, base_count, limit, limit_count);
                        thread = (thread_t) queue_next(&thread->task_threads);
                }
        }

	task_unlock(task);
	return(ret);
}


/*
 *	task_collect_scan:
 *
 *	Attempt to free resources owned by tasks.
 */

void
task_collect_scan(void)
{
	register task_t		task, prev_task;
	processor_set_t		pset, prev_pset;

	prev_task = TASK_NULL;
	prev_pset = PROCESSOR_SET_NULL;

	mutex_lock(&all_psets_lock);
	pset = (processor_set_t) queue_first(&all_psets);
	while (!queue_end(&all_psets, (queue_entry_t) pset)) {
		pset_lock(pset);
		task = (task_t) queue_first(&pset->tasks);
		while (!queue_end(&pset->tasks, (queue_entry_t) task)) {
			task_reference(task);
			pset->ref_count++;
			pset_unlock(pset);
			mutex_unlock(&all_psets_lock);

			pmap_collect(task->map->pmap);

			if (prev_task != TASK_NULL)
				task_deallocate(prev_task);
			prev_task = task;

			if (prev_pset != PROCESSOR_SET_NULL)
				pset_deallocate(prev_pset);
			prev_pset = pset;

			mutex_lock(&all_psets_lock);
			pset_lock(pset);
			task = (task_t) queue_next(&task->pset_tasks);
		}
		pset_unlock(pset);
		pset = (processor_set_t) queue_next(&pset->all_psets);
	}
	mutex_unlock(&all_psets_lock);

	if (prev_task != TASK_NULL)
		task_deallocate(prev_task);
	if (prev_pset != PROCESSOR_SET_NULL)
		pset_deallocate(prev_pset);
}

boolean_t task_collect_allowed = TRUE;
unsigned task_collect_last_tick = 0;
unsigned task_collect_max_rate = 0;		/* in ticks */

/*
 *	consider_task_collect:
 *
 *	Called by the pageout daemon when the system needs more free pages.
 */

void
consider_task_collect(void)
{
	/*
	 *	By default, don't attempt task collection more frequently
	 *	than once a second.
	 */

	if (task_collect_max_rate == 0)
		task_collect_max_rate = hz;

	if (task_collect_allowed &&
	    (sched_tick > (task_collect_last_tick + task_collect_max_rate))) {
		task_collect_last_tick = sched_tick;
		task_collect_scan();
	}
}

kern_return_t
task_set_ras_pc(
 	task_t		task,
 	vm_offset_t	pc,
 	vm_offset_t	endpc)
{
#if	FAST_TAS
	extern int fast_tas_debug;
 
	if (fast_tas_debug) {
		printf("task 0x%x: setting fast_tas to [0x%x, 0x%x]\n",
		       task, pc, endpc);
	}
	task_lock(task);
	task->fast_tas_base = pc;
	task->fast_tas_end =  endpc;
	task_unlock(task);
	return KERN_SUCCESS;
 
#else	/* FAST_TAS */
#ifdef	lint
	task++;
	pc++;
	endpc++;
#endif	/* lint */
 
	return KERN_FAILURE;
 
#endif	/* FAST_TAS */
}

void
task_synchronizer_destroy_all(task_t task)
{
	semaphore_t	semaphore;
	lock_set_t	lock_set;

	/*
	 *  Destroy owned semaphores
	 */

	while (!queue_empty(&task->semaphore_list)) {
		semaphore = (semaphore_t) queue_first(&task->semaphore_list);
		(void) semaphore_destroy(task, semaphore);
	}

	/*
	 *  Destroy owned lock sets
	 */

	while (!queue_empty(&task->lock_set_list)) {
		lock_set = (lock_set_t) queue_first(&task->lock_set_list);
		(void) lock_set_destroy(task, lock_set);
	}
}


/*
 *	task_set_port_space:
 *
 *	Set port name space of task to specified size.
 */

kern_return_t
task_set_port_space(
 	task_t		task,
 	int		table_entries)
{
	kern_return_t kr;

	/* #1211: no task, or one whose space its end has destroyed. */
	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;
	is_write_lock(task->itk_space);
	if (!task->itk_space->is_active) {
		is_write_unlock(task->itk_space);
		return KERN_INVALID_TASK;
	}
	kr = ipc_entry_grow_table(task->itk_space, table_entries);
	if (kr == KERN_SUCCESS)
		is_write_unlock(task->itk_space);
	return kr;
}
