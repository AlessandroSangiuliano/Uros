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
 * Revision 2.12  91/06/25  10:28:49  rpd
 * 	Changed the convert_foo_to_bar functions
 * 	to use ipc_port_t instead of mach_port_t.
 * 	[91/05/27            rpd]
 * 
 * Revision 2.11  91/06/17  15:47:09  jsb
 * 	Renamed NORMA conditionals. Moved norma code to norma/kern_task.c.
 * 	[91/06/17  10:50:57  jsb]
 * 
 * Revision 2.10  91/06/06  17:07:15  jsb
 * 	NORMA_TASK support.
 * 	[91/05/14  09:17:09  jsb]
 * 
 * Revision 2.9  91/05/14  16:42:54  mrt
 * 	Correcting copyright
 * 
 * Revision 2.8  91/03/16  14:50:24  rpd
 * 	Removed ith_saved.
 * 	[91/02/16            rpd]
 * 
 * Revision 2.7  91/02/05  17:27:08  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:13:42  mrt]
 * 
 * Revision 2.6  91/01/08  15:16:05  rpd
 * 	Added retrieve_task_self_fast, retrieve_thread_self_fast.
 * 	[90/12/27            rpd]
 * 
 * Revision 2.5  90/11/05  14:31:08  rpd
 * 	Changed ip_reference to ipc_port_reference.
 * 	Use new ip_reference and ip_release.
 * 	[90/10/29            rpd]
 * 
 * Revision 2.4  90/06/02  14:54:33  rpd
 * 	Converted to new IPC.
 * 	[90/03/26  22:05:07  rpd]
 * 
 *
 * Condensed history:
 *	Modified for pure kernel (dbg).
 *	Support thread_exception_abort (dlb).
 *	Added kernel monitor support (tfl).
 *	Added task/thread kernel port interposing (rpd).
 *	Improvements/fixes for task_secure (rpd).
 * 	New translation cache (rpd).
 *	Move old stuff under MACH_IPC_XXXHACK (rpd).
 *	Created from mach_ipc.c (rpd).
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
 * File:	ipc_tt.c
 * Purpose:
 *	Task and thread related IPC functions.
 */

#include <mach/boolean.h>
#include <mach_rt.h>
#include <mach/kern_return.h>
#include <mach/mach_param.h>
#include <mach/task_special_ports.h>
#include <mach/thread_special_ports.h>
#include <mach/thread_status.h>
#include <mach/exception.h>
#include <mach/mach_traps.h>
#include <mach/mach_server.h>
#include <mach/mach_host_server.h>
#include <kern/ipc_tt.h>
#include <kern/ledger.h>
#include <mach/urmach_identity.h>	/* #747: URMACH_IDENTITY_TASK_BIT */
#include <kern/thread_act.h>
#include <kern/misc_protos.h>
#include <kern/zalloc.h>		/* #927: the reduced ports' records */
#include <kern/mach_param.h>		/* #927: TASK_MAX */
#include <mach/task_rights.h>		/* #927 */

/*
 * #927: a task's reduced ports.  See <mach/task_rights.h>.
 *
 * One record per set of rights a task has been asked for, on the task's
 * itk_rights list under itk_lock.  The port's kobject is the record, and the
 * record names the task WITHOUT a reference.  That is safe because the port
 * never outlives the task's own port: ipc_task_disable() takes every record's
 * kobject away with the task port's, and ipc_task_terminate() destroys the
 * ports and frees the records.  A conversion reads a record only under its
 * port's lock, while the port is active and still a reduced port.
 *
 * A record is added only under itk_lock and while the task is active, and
 * ipc_task_disable() walks the list under the same lock after the task has
 * stopped being active; so a port made while the task is being terminated is
 * disabled with the rest.
 */
struct task_rights {
	queue_chain_t	tr_link;	/* on task->itk_rights */
	ipc_port_t	tr_port;	/* the kernel's receive right */
	task_t		tr_task;	/* not a reference: see above */
	natural_t	tr_rights;	/* URMACH_TASK_RIGHT_* */
};

static zone_t	task_rights_zone;

void
ipc_task_rights_init(void)
{
	/* An identity and a process port for every task, at most. */
	task_rights_zone = zinit((vm_size_t) sizeof(struct task_rights),
				 TASK_MAX * 2 * sizeof(struct task_rights),
				 PAGE_SIZE, "task rights");
	zone_change(task_rights_zone, Z_EXHAUST, TRUE);
}

/*
 *	Routine:	ipc_task_init
 *	Purpose:
 *		Initialize a task's IPC state.
 *
 *		If non-null, some state will be inherited from the parent.
 *		The parent must be appropriately initialized.
 *
 *		🔴 THE PARENT'S IPC CAN BE GONE BY THE TIME OF THIS (#1217).
 *		Who makes a task has a reference to the parent and no more, and
 *		the parent can be ended meanwhile -- the maker's own task too,
 *		of which a thread goes on with the call that it was in (#688).
 *		This asserted itk_self, and copied rights that
 *		ipc_task_terminate() had given back.  itk_self, under the lock,
 *		is asked here as retrieve_task_self_live() asks it (#1144), and
 *		first, when there is nothing yet to undo.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		TRUE		The task has its IPC state.
 *		FALSE		The parent's has been shut down: nothing of it
 *				was read, and nothing made for the task.
 */

boolean_t
ipc_task_init(
	task_t		task,
	task_t		parent)
{
	ipc_space_t space;
	ipc_port_t kport;
	kern_return_t kr;
	int i;

	if (parent == TASK_NULL) {
		for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
			task->exc_actions[i].port = IP_NULL;
		}/* for */
		task->exc_actions[EXC_MACH_SYSCALL].port = 
			ipc_port_make_send(realhost.host_self);
		task->itk_bootstrap = IP_NULL;
		task->itk_cap = IP_NULL;	/* #216 v2.1 */
		for (i = 0; i < TASK_PORT_REGISTER_MAX; i++)
			task->itk_registered[i] = IP_NULL;
		task->wired_ledger_port = ledger_copy(root_wired_ledger);
		task->paged_ledger_port = ledger_copy(root_paged_ledger);
	} else {
		itk_lock(parent);
		if (parent->itk_self == IP_NULL) {
			itk_unlock(parent);
			return FALSE;
		}

		/* inherit registered ports */

		for (i = 0; i < TASK_PORT_REGISTER_MAX; i++)
			task->itk_registered[i] =
				ipc_port_copy_send(parent->itk_registered[i]);

		/* inherit exception and bootstrap ports */

		for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		    task->exc_actions[i].port =
		  		ipc_port_copy_send(parent->exc_actions[i].port);
		    task->exc_actions[i].flavor =
				parent->exc_actions[i].flavor;
		    task->exc_actions[i].behavior = 
				parent->exc_actions[i].behavior;
		}/* for */
		task->itk_bootstrap =
			ipc_port_copy_send(parent->itk_bootstrap);
		/* #216 v2.1 — itk_cap is per-task identity, NOT inherited.
		 * bootstrap re-provisions per child after task_create. */
		task->itk_cap = IP_NULL;

		/*
		 *	And its ledgers: rights like the others, that its owner
		 *	can have put there, so not always a ledger's, nor a
		 *	port's (#1218).
		 */
		task->wired_ledger_port =
			ipc_port_copy_send(parent->wired_ledger_port);
		task->paged_ledger_port =
			ipc_port_copy_send(parent->paged_ledger_port);

		itk_unlock(parent);
	}

	kr = ipc_space_create(&ipc_table_entries[0], &space);
	if (kr != KERN_SUCCESS)
		panic("ipc_task_init");


	kport = ipc_port_alloc_kernel();
	if (kport == IP_NULL)
		panic("ipc_task_init");

	itk_lock_init(task);
	queue_init(&task->itk_rights);		/* #927 */
	task->itk_self = kport;
	task->itk_sself = ipc_port_make_send(kport);
	task->itk_space = space;
	space->is_fast = task->kernel_loaded;
	return TRUE;
}

/*
 *	Routine:	ipc_task_enable
 *	Purpose:
 *		Enable a task for IPC access.
 *	Conditions:
 *		Nothing locked.
 */

void
ipc_task_enable(
	task_t		task)
{
	ipc_port_t kport;

	itk_lock(task);
	kport = task->itk_self;
	if (kport != IP_NULL)
		ipc_kobject_set(kport, (ipc_kobject_t) task, IKOT_TASK);
	itk_unlock(task);
}

/*
 *	Routine:	ipc_task_disable
 *	Purpose:
 *		Disable IPC access to a task.
 *	Conditions:
 *		Nothing locked.
 */

void
ipc_task_disable(
	task_t		task)
{
	ipc_port_t kport;
	struct task_rights *tr;

	itk_lock(task);
	kport = task->itk_self;
	if (kport != IP_NULL)
		ipc_kobject_set(kport, IKO_NULL, IKOT_NONE);
	/* #927: and the reduced ports, which must not outlive the task's. */
	queue_iterate(&task->itk_rights, tr, struct task_rights *, tr_link)
		ipc_kobject_set(tr->tr_port, IKO_NULL, IKOT_NONE);
	itk_unlock(task);
}

/*
 *	Routine:	ipc_task_terminate
 *	Purpose:
 *		Clean up and destroy a task's IPC state.
 *	Conditions:
 *		Nothing locked.  The task must be suspended.
 *		(Or the current thread must be in the task.)
 */

void
ipc_task_terminate(
	task_t		task)
{
	ipc_port_t kport;
	int i;
	queue_head_t gone;
	struct task_rights *tr;

	queue_init(&gone);
	itk_lock(task);
	kport = task->itk_self;

	if (kport == IP_NULL) {
		/* the task is already terminated (can this happen?) */
		itk_unlock(task);
		return;
	}

	task->itk_self = IP_NULL;
	/* #927: the reduced ports go with the task, destroyed below. */
	while (!queue_empty(&task->itk_rights)) {
		queue_remove_first(&task->itk_rights, tr,
				   struct task_rights *, tr_link);
		queue_enter(&gone, tr, struct task_rights *, tr_link);
	}
	itk_unlock(task);

	/* release the naked send rights */

	if (IP_VALID(task->itk_sself))
		ipc_port_release_send(task->itk_sself);

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		if (IP_VALID(task->exc_actions[i].port)) {
			ipc_port_release_send(task->exc_actions[i].port);
		}
	}/* for */
	if (IP_VALID(task->itk_bootstrap))
		ipc_port_release_send(task->itk_bootstrap);
	if (IP_VALID(task->itk_cap))		/* #216 v2.1 */
		ipc_port_release_send(task->itk_cap);
	if (IP_VALID(task->wired_ledger_port))
		ipc_port_release_send(task->wired_ledger_port);
	if (IP_VALID(task->paged_ledger_port))
		ipc_port_release_send(task->paged_ledger_port);

	for (i = 0; i < TASK_PORT_REGISTER_MAX; i++)
		if (IP_VALID(task->itk_registered[i]))
			ipc_port_release_send(task->itk_registered[i]);

	/* destroy the space, leaving just a reference for it */

	if (!task->kernel_loaded)
		ipc_space_destroy(task->itk_space);

	/* destroy the kernel port */

	ipc_port_dealloc_kernel(kport);

	/*
	 * #927: and the reduced ones.  Every send right to them becomes a
	 * dead name now, as every one to the task port has: a dead-name
	 * request on a reduced port says the task has died.
	 */
	while (!queue_empty(&gone)) {
		queue_remove_first(&gone, tr, struct task_rights *, tr_link);
		ipc_port_dealloc_kernel(tr->tr_port);
		zfree(task_rights_zone, (vm_offset_t) tr);
	}
}

/*
 *	Routine:	ipc_thread_init
 *	Purpose:
 *		Initialize a thread's IPC state.
 *	Conditions:
 *		Nothing locked.
 */

void
ipc_thread_init(
	thread_t	thread)
{
	ipc_thread_links_init(thread);
	ipc_kmsg_queue_init(&thread->ith_messages);

#if 0
	ith_lock_init(thread);
#endif

	thread->ith_mig_reply = MACH_PORT_NULL;
	thread->ith_rpc_reply = IP_NULL;
}

/*
 *	Routine:	ipc_thread_terminate
 *	Purpose:
 *		Clean up and destroy a thread's IPC state.
 *	Conditions:
 *		Nothing locked.  The thread must be suspended.
 *		(Or be the current thread.)
 */

void
ipc_thread_terminate(
	thread_t	thread)
{
	assert(ipc_kmsg_queue_empty(&thread->ith_messages));

        if (thread->ith_rpc_reply != IP_NULL)
            ipc_port_dealloc_reply(thread->ith_rpc_reply);
	thread->ith_rpc_reply = IP_NULL;
}

/*
 *	Routine:	ipc_thr_act_init
 *	Purpose:
 *		Initialize a thread's IPC state.
 *	Conditions:
 *		Nothing locked.
 */

void
ipc_thr_act_init(task_t task, thread_t thread)
{
	ipc_port_t kport; int i;

	kport = ipc_port_alloc_kernel();
	if (kport == IP_NULL)
		panic("ipc_thr_act_init");

	thread->ith_self = kport;
	thread->ith_sself = ipc_port_make_send(kport);

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++)
		thread->exc_actions[i].port = IP_NULL;

	thread->exc_actions[EXC_MACH_SYSCALL].port =
					ipc_port_make_send(realhost.host_self);

	ipc_kobject_set(kport, (ipc_kobject_t) thread, IKOT_THREAD);
}

void
ipc_thr_act_disable(thread_t thread)
{
	int i;
	ipc_port_t kport;

	thread_mutex_lock(thread);
	kport = thread->ith_self;

	if (kport != IP_NULL)
		ipc_kobject_set(kport, IKO_NULL, IKOT_NONE);
	thread_mutex_unlock(thread);
}

void
ipc_thr_act_disable_act_locked(thread_t thread)
{
	int i;
	ipc_port_t kport;

	kport = thread->ith_self;

	if (kport != IP_NULL)
		ipc_kobject_set(kport, IKO_NULL, IKOT_NONE);
}

void
ipc_thr_act_terminate(thread_t thread)
{
	ipc_port_t kport; int i;

	thread_mutex_lock(thread);
	kport = thread->ith_self;

	if (kport == IP_NULL) {
		/* the thread is already terminated (can this happen?) */
		thread_mutex_unlock(thread);
		return;
	}

	thread->ith_self = IP_NULL;
	thread_mutex_unlock(thread);

	/* release the naked send rights */

	if (IP_VALID(thread->ith_sself))
		ipc_port_release_send(thread->ith_sself);
	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
	    if (IP_VALID(thread->exc_actions[i].port))
		ipc_port_release_send(thread->exc_actions[i].port);
        }

	/* destroy the kernel port */
	ipc_port_dealloc_kernel(kport);
}

/*
 *	Routine:	retrieve_task_self_live
 *	Purpose:
 *		Optimized version of retrieve_task_self,
 *		that only works for the current task.
 *
 *		A send right (possibly null/dead) for the task's
 *		user-visible self port, in *portp.
 *
 *		🔴 THE TASK'S IPC CAN BE GONE BY THE TIME THIS IS ASKED (#1144).
 *		thread_terminate() stops a thread of a task being terminated
 *		wherever it waits, on a mutex too, takes it off the task's
 *		list and lets it go on to die on its own (#688): a thread on
 *		its way here can arrive after task_terminate() has run
 *		ipc_task_terminate(), which empties itk_self under this lock
 *		and then releases itk_sself without clearing the field.  This
 *		asserted itk_self and read itk_sself, a right no longer the
 *		task's.  itk_self, under the lock, is what a reader may look
 *		at, as is_active is for a space (#688).
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		TRUE		*portp is the right.
 *		FALSE		The task's IPC has been shut down: *portp is
 *				IP_NULL, and nothing of the task was read.
 */

boolean_t
retrieve_task_self_live(
	task_t		task,
	ipc_port_t	*portp)
{
	register ipc_port_t port;

	assert(task == current_task());

	itk_lock(task);
	if (task->itk_self == IP_NULL) {
		itk_unlock(task);
		*portp = IP_NULL;
		return FALSE;
	}

	if ((port = task->itk_sself) == task->itk_self) {
		/* no interposing */

		ip_lock(port);
		assert(ip_active(port));
		ip_reference(port);
		port->ip_srights++;
		ip_unlock(port);
	} else
		port = ipc_port_copy_send(port);
	itk_unlock(task);

	*portp = port;
	return TRUE;
}

/*
 *	Routine:	retrieve_task_self_fast
 *	Purpose:
 *		retrieve_task_self_live()'s right alone: IP_NULL for a task
 *		whose IPC has been shut down, as for one that put none there.
 *		A caller that must tell the two apart, as an exception's
 *		identity must, asks retrieve_task_self_live() (#1144).
 *	Conditions:
 *		Nothing locked.
 */

ipc_port_t
retrieve_task_self_fast(
	task_t		task)
{
	ipc_port_t port;

	(void) retrieve_task_self_live(task, &port);
	return port;
}

/*
 *	Routine:	retrieve_act_self_fast
 *	Purpose:
 *		Optimized version of retrieve_thread_self,
 *		that only works for the current thread.
 *
 *		Return a send right (possibly null/dead)
 *		for the thread's user-visible self port.
 *	Conditions:
 *		Nothing locked.
 */

ipc_port_t
retrieve_act_self_fast(thread_t thread)
{
	register ipc_port_t port;

	assert(thread == current_thread());
	thread_mutex_lock(thread);
	assert(thread->ith_self != IP_NULL);

	if ((port = thread->ith_sself) == thread->ith_self) {
		/* no interposing */

		ip_lock(port);
		assert(ip_active(port));
		ip_reference(port);
		port->ip_srights++;
		ip_unlock(port);
	} else
		port = ipc_port_copy_send(port);
	thread_mutex_unlock(thread);

	return port;
}

/*
 *	Routine:	mach_task_self [mach trap]
 *	Purpose:
 *		Give the caller send rights for his own task port.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		MACH_PORT_NULL if there are any resource failures
 *		or other errors.
 */

mach_port_t
mach_task_self(void)
{
	task_t task = current_task();
	ipc_port_t sright;

	sright = retrieve_task_self_fast(task);
	return ipc_port_copyout_send(sright, task->itk_space);
}

/*
 *	Routine:	mach_thread_self [mach trap]
 *	Purpose:
 *		Give the caller send rights for his own thread port.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		MACH_PORT_NULL if there are any resource failures
 *		or other errors.
 */

mach_port_t
mach_thread_self(void)
{
	thread_t  thread  = current_thread();
	task_t task = thread->task;
	ipc_port_t sright;

	sright = retrieve_act_self_fast(thread);
	return ipc_port_copyout_send(sright, task->itk_space);
}

/*
 *	Routine:	mach_reply_port [mach trap]
 *	Purpose:
 *		Allocate a port for the caller.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		MACH_PORT_NULL if there are any resource failures
 *		or other errors.
 */

mach_port_t
mach_reply_port(void)
{
	ipc_port_t port;
	mach_port_t name;
	kern_return_t kr;

	kr = ipc_port_alloc(current_task()->itk_space, &name, &port);
	if (kr == KERN_SUCCESS)
		ip_unlock(port);
	else
		name = MACH_PORT_NULL;

	return name;
}

/*
 *	Routine:	task_get_special_port [kernel call]
 *	Purpose:
 *		Clones a send right for one of the task's
 *		special ports.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		Extracted a send right.
 *		KERN_INVALID_ARGUMENT	The task is null.
 *		KERN_FAILURE		The task/space is dead.
 *		KERN_INVALID_ARGUMENT	Invalid special port.
 */

kern_return_t
task_get_special_port(
	task_t		task,
	int		which,
	ipc_port_t	*portp)
{
	ipc_port_t *whichp;
	ipc_port_t port;

	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	switch (which) {
	    case TASK_KERNEL_PORT:
		whichp = &task->itk_sself;
		break;

	    case TASK_BOOTSTRAP_PORT:
		whichp = &task->itk_bootstrap;
		break;

            case TASK_WIRED_LEDGER_PORT:
                whichp = &task->wired_ledger_port;
                break;

            case TASK_PAGED_LEDGER_PORT:
                whichp = &task->paged_ledger_port;
                break;

	    case TASK_CAP_PORT:
		/* #216 v2.1 — per-task cap_server port. */
		whichp = &task->itk_cap;
		break;

	    default:
		return KERN_INVALID_ARGUMENT;
	}

	itk_lock(task);
	if (task->itk_self == IP_NULL) {
		itk_unlock(task);
		return KERN_FAILURE;
	}

	port = ipc_port_copy_send(*whichp);
	itk_unlock(task);

	*portp = port;
	return KERN_SUCCESS;
}

/*
 *	Routine:	task_set_special_port [kernel call]
 *	Purpose:
 *		Changes one of the task's special ports,
 *		setting it to the supplied send right.
 *	Conditions:
 *		Nothing locked.  If successful, consumes
 *		the supplied send right.
 *	Returns:
 *		KERN_SUCCESS		Changed the special port.
 *		KERN_INVALID_ARGUMENT	The task is null.
 *		KERN_FAILURE		The task/space is dead.
 *		KERN_INVALID_ARGUMENT	Invalid special port.
 */

kern_return_t
task_set_special_port(
	task_t		task,
	int		which,
	ipc_port_t	port)
{
	ipc_port_t *whichp;
	ipc_port_t old;

	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	switch (which) {
	    case TASK_KERNEL_PORT:
		whichp = &task->itk_sself;
		break;

	    case TASK_BOOTSTRAP_PORT:
		whichp = &task->itk_bootstrap;
		break;

            case TASK_WIRED_LEDGER_PORT:
                whichp = &task->wired_ledger_port;
                break;

            case TASK_PAGED_LEDGER_PORT:
                whichp = &task->paged_ledger_port;
                break;

	    case TASK_CAP_PORT:
		/* #216 v2.1 — per-task cap_server port. */
		whichp = &task->itk_cap;
		break;

	    default:
		return KERN_INVALID_ARGUMENT;
	}/* switch */

	itk_lock(task);
	if (task->itk_self == IP_NULL) {
		itk_unlock(task);
		return KERN_FAILURE;
	}

	old = *whichp;
	*whichp = port;
	itk_unlock(task);

	if (IP_VALID(old))
		ipc_port_release_send(old);
	return KERN_SUCCESS;
}


/*
 *	Routine:	mach_ports_register [kernel call]
 *	Purpose:
 *		Stash a handful of port send rights in the task.
 *		Child tasks will inherit these rights, but they
 *		must use mach_ports_lookup to acquire them.
 *
 *		The rights are supplied in a (wired) kalloc'd segment.
 *		Rights which aren't supplied are assumed to be null.
 *	Conditions:
 *		Nothing locked.  If successful, consumes
 *		the supplied rights and memory.
 *	Returns:
 *		KERN_SUCCESS		Stashed the port rights.
 *		KERN_INVALID_ARGUMENT	The task is null.
 *		KERN_INVALID_ARGUMENT	The task is dead.
 *		KERN_INVALID_ARGUMENT	Too many port rights supplied.
 */

kern_return_t
mach_ports_register(
	task_t			task,
	mach_port_array_t	memory,
	mach_msg_type_number_t	portsCnt)
{
	ipc_port_t ports[TASK_PORT_REGISTER_MAX];
	int i;

	if ((task == TASK_NULL) ||
	    (portsCnt > TASK_PORT_REGISTER_MAX))
		return KERN_INVALID_ARGUMENT;

	/*
	 *	Pad the port rights with nulls.
	 *
	 *	🔥 Read at POINTER width, and it used to be read through
	 *	`memory' itself (#422).  The parameter is a mach_port_array_t
	 *	because that is what mach.defs calls the argument -- one NAME
	 *	per port, which is what the CALLER sent -- but what arrives
	 *	here is the kernel's copy, and ipc_kmsg_copyin_body has
	 *	already translated every name into an ipc_port_t.  Those are
	 *	four bytes on i386 and eight here, so `memory[i]' walked an
	 *	array of pointers at the stride of names and handed back the
	 *	low half of the first one.
	 *
	 *	A truncated kernel pointer does not look wrong: 0xffffc000-
	 *	004d8d78 became 0x004d8d78, which reads as a user address and
	 *	was stored in itk_registered[] without complaint.  The machine
	 *	stopped later, in ipc_task_init, taking a mutex on it.
	 */
	{
		const ipc_port_t *arrived = (const ipc_port_t *) memory;

		for (i = 0; i < portsCnt; i++)
			ports[i] = arrived[i];
	}
	for (; i < TASK_PORT_REGISTER_MAX; i++)
		ports[i] = IP_NULL;

	itk_lock(task);
	if (task->itk_self == IP_NULL) {
		itk_unlock(task);
		return KERN_INVALID_ARGUMENT;
	}

	/*
	 *	Replace the old send rights with the new.
	 *	Release the old rights after unlocking.
	 */

	for (i = 0; i < TASK_PORT_REGISTER_MAX; i++) {
		ipc_port_t old;

		old = task->itk_registered[i];
		task->itk_registered[i] = ports[i];
		ports[i] = old;
	}

	itk_unlock(task);

	for (i = 0; i < TASK_PORT_REGISTER_MAX; i++)
		if (IP_VALID(ports[i]))
			ipc_port_release_send(ports[i]);

	/*
	 *	Now that the operation is known to be successful,
	 *	we can free the memory.
	 */

	if (portsCnt != 0)
		kfree((vm_offset_t) memory,
		      ipc_port_array_size(portsCnt));

	return KERN_SUCCESS;
}

/*
 *	Routine:	mach_ports_lookup [kernel call]
 *	Purpose:
 *		Retrieves (clones) the stashed port send rights.
 *	Conditions:
 *		Nothing locked.  If successful, the caller gets
 *		rights and memory.
 *	Returns:
 *		KERN_SUCCESS		Retrieved the send rights.
 *		KERN_INVALID_ARGUMENT	The task is null.
 *		KERN_INVALID_ARGUMENT	The task is dead.
 *		KERN_RESOURCE_SHORTAGE	Couldn't allocate memory.
 */

kern_return_t
mach_ports_lookup(
	task_t			task,
	mach_port_array_t	*portsp,
	mach_msg_type_number_t	*portsCnt)
{
	vm_offset_t memory;
	vm_size_t size;
	ipc_port_t *ports;
	int i;

	kern_return_t kr;
	boolean_t rt = FALSE; /* ### This boolean is FALSE, because there
			       * currently exists no mechanism to determine
			       * whether or not the reply port is an RT port
			       */
	
	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	size = (vm_size_t) (TASK_PORT_REGISTER_MAX * sizeof(ipc_port_t));

	memory = KALLOC(size, rt);
	if (memory == 0)
		return KERN_RESOURCE_SHORTAGE;

	itk_lock(task);
	if (task->itk_self == IP_NULL) {
		itk_unlock(task);

		KFREE(memory, size, rt);
		return KERN_INVALID_ARGUMENT;
	}

	ports = (ipc_port_t *) memory;

	/*
	 *	Clone port rights.  Because kalloc'd memory
	 *	is wired, we won't fault while holding the task lock.
	 */

	for (i = 0; i < TASK_PORT_REGISTER_MAX; i++)
		ports[i] = ipc_port_copy_send(task->itk_registered[i]);

	itk_unlock(task);

	*portsp = (mach_port_array_t) ports;
	*portsCnt = TASK_PORT_REGISTER_MAX;
	return KERN_SUCCESS;
}

/*
 *	Routine:	convert_port_to_task
 *	Purpose:
 *		Convert from a port to a task.
 *		Doesn't consume the port ref; produces a task ref,
 *		which may be null.
 *	Conditions:
 *		Nothing locked.
 */

task_t
convert_port_to_task(
	ipc_port_t	port)
{
	boolean_t r;
	task_t task = TASK_NULL;

	r = FALSE;
	while (!r && IP_VALID(port)) {
		ip_lock(port);
		r = ref_task_port_locked(port, &task);
		/* port unlocked */
	}

	return task;
}

boolean_t
ref_task_port_locked( ipc_port_t port, task_t *ptask )
{
	task_t task;

	task = TASK_NULL;
	if (ip_active(port) &&
		(ip_kotype(port) == IKOT_TASK)) {
		task = (task_t) port->ip_kobject;
		assert(task != TASK_NULL);

		/*
		 * Normal lock ordering puts task_lock() before ip_lock().
		 * Allow out-of-order locking here, inlining
		 * task_reference() to accomodate it.
		 */
		if (!task_lock_try(task)) {
			ip_unlock(port);
			mutex_pause();
			return (FALSE);
		}
		task->ref_count++;
		task_unlock(task);
	}
	*ptask = task;
	ip_unlock(port);
	return (TRUE);
}

/*
 *	Routine:	ref_task_right_port_locked
 *	Purpose:
 *		#927: THE check of a port's rights on a task, the one every
 *		path takes -- MIG's conversions below and the traps'
 *		port_name_to_task_right() -- so that no path can accept a
 *		reduced port without asking it.  `port' carries `need'
 *		(URMACH_TASK_RIGHT_*) if it is the full task port, which
 *		carries every right, or a reduced port made with it.  Then
 *		*ptask is its task, referenced; otherwise TASK_NULL.
 *	Conditions:
 *		`port' locked; unlocked on return.  FALSE if the task's lock
 *		was contended and nothing was done: the caller locks the port
 *		and asks again, as with ref_task_port_locked().
 */
boolean_t
ref_task_right_port_locked(
	ipc_port_t	port,
	natural_t	need,
	task_t		*ptask)
{
	struct task_rights	*tr;
	task_t			task = TASK_NULL;

	if (ip_active(port) && ip_kotype(port) == IKOT_TASK)
		return ref_task_port_locked(port, ptask);	/* unlocks */
	if (ip_active(port) && ip_kotype(port) == IKOT_TASK_RIGHTS) {
		tr = (struct task_rights *) port->ip_kobject;
		if ((tr->tr_rights & need) == need) {
			/* As ref_task_port_locked(): out of order. */
			if (!task_lock_try(tr->tr_task)) {
				ip_unlock(port);
				mutex_pause();
				return FALSE;
			}
			task = tr->tr_task;
			task->ref_count++;
			task_unlock(task);
		}
	}
	*ptask = task;
	ip_unlock(port);
	return TRUE;
}

/*
 *	Routine:	convert_port_to_task_right
 *	Purpose:
 *		#927: convert from a port to a task, if the port carries
 *		`need' (ref_task_right_port_locked()).  Doesn't consume the
 *		port ref; produces a task ref, which may be null.
 *	Conditions:
 *		Nothing locked.
 */
task_t
convert_port_to_task_right(
	ipc_port_t	port,
	natural_t	need)
{
	boolean_t	r = FALSE;
	task_t		task = TASK_NULL;

	while (!r && IP_VALID(port)) {
		ip_lock(port);
		r = ref_task_right_port_locked(port, need, &task);
		/* port unlocked */
	}
	return task;
}

/* task_info(), by the full port or one that carries the info right. */
task_t
convert_port_to_task_inspect(
	ipc_port_t	port)
{
	return convert_port_to_task_right(port, URMACH_TASK_RIGHT_INFO);
}

/* task_terminate(), task_suspend(), task_resume(), likewise. */
task_t
convert_port_to_task_lifecycle(
	ipc_port_t	port)
{
	return convert_port_to_task_right(port, URMACH_TASK_RIGHT_LIFECYCLE);
}

/*
 *	Routine:	urmach_task_rights_port [kernel call]
 *	Purpose:
 *		#927: the reduced port of `task' that carries `rights' and
 *		nothing else.  `task' came through the full task port -- the
 *		MIG type is task_t, whose conversion takes no other -- so only
 *		a holder of the whole task makes one.  One port per set: asked
 *		again, the same port, with another send right.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		*portp is a send right.
 *		KERN_INVALID_ARGUMENT	no task.
 *		KERN_INVALID_VALUE	a right a reduced port cannot carry.
 *		KERN_TERMINATED		the task is being terminated.
 *		KERN_RESOURCE_SHORTAGE	no record or no port.
 */
kern_return_t
urmach_task_rights_port(
	task_t		task,
	natural_t	rights,
	ipc_port_t	*portp)
{
	struct task_rights	*tr, *mine = NULL;
	ipc_port_t		port = IP_NULL;
	kern_return_t		kr = KERN_SUCCESS;

	*portp = IP_NULL;
	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;
	if (rights & ~URMACH_TASK_RIGHTS_REDUCIBLE)
		return KERN_INVALID_VALUE;

	for (;;) {
		itk_lock(task);
		if (!task->active || task->itk_self == IP_NULL) {
			kr = KERN_TERMINATED;
		} else {
			queue_iterate(&task->itk_rights, tr,
				      struct task_rights *, tr_link)
				if (tr->tr_rights == rights) {
					port = ipc_port_make_send(tr->tr_port);
					break;
				}
			if (port == IP_NULL && mine != NULL) {
				/* Made outside the lock; nobody beat us to it. */
				ipc_kobject_set(mine->tr_port,
						(ipc_kobject_t) mine,
						IKOT_TASK_RIGHTS);
				queue_enter(&task->itk_rights, mine,
					    struct task_rights *, tr_link);
				port = ipc_port_make_send(mine->tr_port);
				mine = NULL;
			}
		}
		itk_unlock(task);
		if (kr != KERN_SUCCESS || port != IP_NULL)
			break;

		/* None yet: make one outside the lock, then look again. */
		mine = (struct task_rights *) zalloc(task_rights_zone);
		if (mine == NULL)
			return KERN_RESOURCE_SHORTAGE;
		mine->tr_port = ipc_port_alloc_kernel();
		if (mine->tr_port == IP_NULL) {
			zfree(task_rights_zone, (vm_offset_t) mine);
			return KERN_RESOURCE_SHORTAGE;
		}
		mine->tr_task = task;
		mine->tr_rights = rights;
	}

	if (mine != NULL) {
		/* Not wanted after all: another made the set, or the task went. */
		ipc_port_dealloc_kernel(mine->tr_port);
		zfree(task_rights_zone, (vm_offset_t) mine);
	}
	*portp = port;
	return kr;
}

/*
 *	Routine:	urmach_task_port_rights [kernel call]
 *	Purpose:
 *		#927: the rights `port' carries on a task:
 *		URMACH_TASK_RIGHTS_FULL for the full task port, the set it was
 *		made with for a reduced one.  Asked of the host and not of the
 *		port, so that a port which is no kernel object is answered too,
 *		instead of queuing a request nobody would ever answer -- which
 *		is what asking the port itself would do.
 *	Conditions:
 *		Nothing locked.  On success the send right the request
 *		carried is consumed here; on an error it is left to the
 *		request's destruction, as every kernel call leaves it.
 *	Returns:
 *		KERN_SUCCESS		*rightsp is the port's rights.
 *		KERN_INVALID_ARGUMENT	no host, or not a live task port.
 */
kern_return_t
urmach_task_port_rights(
	host_t		host,
	ipc_port_t	port,
	natural_t	*rightsp)
{
	kern_return_t	kr = KERN_INVALID_ARGUMENT;

	*rightsp = 0;
	if (host == HOST_NULL || !IP_VALID(port))
		return KERN_INVALID_ARGUMENT;

	ip_lock(port);
	if (ip_active(port) && ip_kotype(port) == IKOT_TASK) {
		*rightsp = URMACH_TASK_RIGHTS_FULL;
		kr = KERN_SUCCESS;
	} else if (ip_active(port) && ip_kotype(port) == IKOT_TASK_RIGHTS) {
		*rightsp = ((struct task_rights *) port->ip_kobject)->tr_rights;
		kr = KERN_SUCCESS;
	}
	ip_unlock(port);

	if (kr == KERN_SUCCESS)
		ipc_port_release_send(port);
	return kr;
}

/*
 *	Routine:	urmach_port_receiver [kernel call]
 *	Purpose:
 *		#747: the identity of the task that receives on `port' -- the
 *		owner a capability is derived to when its owner names the
 *		delegate by a port the delegate receives on.  The answer is the
 *		receiving space's copy of its task's identity, so nothing is
 *		followed past the port's lock.
 *
 *		🔴 ip_receiver only while the port is in a space: active AND
 *		with a receiver name.  A port in transit is active too, and its
 *		ip_receiver is the union's other half, ip_destination -- a port
 *		read as a space would answer whatever that port held where the
 *		identity lives.
 *	Conditions:
 *		Nothing locked.  On success the send right the request
 *		carried is consumed here; on an error it is left to the
 *		request's destruction, as every kernel call leaves it.
 *	Returns:
 *		KERN_SUCCESS		*identityp is the receiving task's.
 *		KERN_INVALID_ARGUMENT	no host, or no task receives on it:
 *					the kernel, in transit, dead.
 */
kern_return_t
urmach_port_receiver(
	host_t		host,
	ipc_port_t	port,
	uint64_t	*identityp)
{
	uint64_t	id = 0;

	*identityp = 0;
	if (host == HOST_NULL || !IP_VALID(port))
		return KERN_INVALID_ARGUMENT;

	ip_lock(port);
	if (ip_active(port) && port->ip_receiver_name != MACH_PORT_NULL &&
	    port->ip_receiver != IS_NULL)
		id = port->ip_receiver->is_identity;
	ip_unlock(port);

	if ((id & URMACH_IDENTITY_TASK_BIT) == 0)
		return KERN_INVALID_ARGUMENT;
	*identityp = id;
	ipc_port_release_send(port);
	return KERN_SUCCESS;
}

/*
 *	Routine:	urmach_task_identity [kernel call]
 *	Purpose:
 *		#983: the identity of the task `port' names -- its full task
 *		port, or a reduced one (#927), the identity port among them.
 *		cap_server keeps the identity port of every task it holds a
 *		per-task port for (#938) and asks this of it, so that when the
 *		task dies it can tell the capabilities the task owned, which
 *		nobody can present again, from the ones it lent to tasks that
 *		live.  Nothing is given that a message from the task does not
 *		give: the kernel stamps the same identity in the trailer of
 *		every message the task sends (#747).
 *
 *		Read under the port's lock, as convert_port_to_task() reads
 *		the task: ipc_task_disable() takes the kobject from every port
 *		of the task, reduced ones included, before the task can go.
 *	Conditions:
 *		Nothing locked.  On success the send right the request
 *		carried is consumed here; on an error it is left to the
 *		request's destruction, as every kernel call leaves it.
 *	Returns:
 *		KERN_SUCCESS		*identityp is the task's.
 *		KERN_INVALID_ARGUMENT	no host, or not a live task's port:
 *					the kernel's own task has no
 *					identity of a task.
 */
kern_return_t
urmach_task_identity(
	host_t		host,
	ipc_port_t	port,
	uint64_t	*identityp)
{
	task_t		task = TASK_NULL;
	uint64_t	id = 0;

	*identityp = 0;
	if (host == HOST_NULL || !IP_VALID(port))
		return KERN_INVALID_ARGUMENT;

	ip_lock(port);
	if (ip_active(port) && ip_kotype(port) == IKOT_TASK)
		task = (task_t) port->ip_kobject;
	else if (ip_active(port) && ip_kotype(port) == IKOT_TASK_RIGHTS)
		task = ((struct task_rights *) port->ip_kobject)->tr_task;
	if (task != TASK_NULL)
		id = urmach_identity_of(task->sec_token);
	ip_unlock(port);

	if ((id & URMACH_IDENTITY_TASK_BIT) == 0)
		return KERN_INVALID_ARGUMENT;
	*identityp = id;
	ipc_port_release_send(port);
	return KERN_SUCCESS;
}

/*
 *	Routine:	convert_port_to_space
 *	Purpose:
 *		Convert from a port to a space.
 *		Doesn't consume the port ref; produces a space ref,
 *		which may be null.
 *	Conditions:
 *		Nothing locked.
 */

ipc_space_t
convert_port_to_space(
	ipc_port_t	port)
{
	boolean_t r;
	ipc_space_t space = IS_NULL;

	r = FALSE;
	while (!r && IP_VALID(port)) {
		ip_lock(port);
		r = ref_space_port_locked(port, &space);
		/* port unlocked */
	}
	return space;
}

boolean_t
ref_space_port_locked( ipc_port_t port, ipc_space_t *pspace )
{
	ipc_space_t space;

	space = IS_NULL;
	if (ip_active(port) &&
		(ip_kotype(port) == IKOT_TASK)) {
		space = ((task_t) port->ip_kobject)->itk_space;

		/*
		 * #329 phase 1: the refcount is now a lock-free atomic, so
		 * there is no lock-ordering problem to dodge here -- just bump
		 * it while holding ip_lock().  (The old code mutex_try'd the
		 * per-space ref lock out of order and bailed with FALSE on
		 * contention, forcing the caller to retry.)
		 */
		atomic_incl(&space->is_references, 1);
	}
	*pspace = space;
	ip_unlock(port);
	return (TRUE);
}

/*
 *	Routine:	convert_port_to_map
 *	Purpose:
 *		Convert from a port to a map.
 *		Doesn't consume the port ref; produces a map ref,
 *		which may be null.
 *	Conditions:
 *		Nothing locked.
 */

vm_map_t
convert_port_to_map(
	ipc_port_t	port)
{
	task_t task;
	vm_map_t map;

	task = convert_port_to_task(port);

	if (task == TASK_NULL)
		return VM_MAP_NULL;

	map = task->map;
	vm_map_reference_swap(map);

	task_deallocate(task);
	return map;
}

/*
 *	Routine:	convert_port_to_thread
 *	Purpose:
 *		Convert from a port to a thread.
 *		Doesn't consume the port ref; produces a thread ref,
 *		which may be null.
 *	Conditions:
 *		Nothing locked.
 */

thread_t
convert_port_to_thread( ipc_port_t port )
{
	if (!IP_VALID(port))
		return (THREAD_NULL);

	ip_lock(port);
	return (ref_act_port_locked(port));
}

/*
 *	Routine:	ref_act_port_locked
 *	Purpose:
 *		The thread a port names, with a ref; or null.
 *	Conditions:
 *		Port locked; it comes back unlocked.
 *
 *	🔑 Under the port's lock alone (#1073).  A thread takes itself out of
 *	its port, under that lock (ipc_thr_act_disable()), before the reaper
 *	gives back its own reference: the one a port names has it still, and
 *	the count is atomic.  It was the thread's mutex that covered the
 *	count, which is taken before a port's and not after: tried here, and
 *	when somebody had it the port was let go of and the caller slept and
 *	asked again.
 */
thread_t
ref_act_port_locked( ipc_port_t port )
{
	thread_t thread = THREAD_NULL;

	if (ip_active(port) &&
		(ip_kotype(port) == IKOT_THREAD)) {
		thread = (thread_t) port->ip_kobject;
		assert(thread != THREAD_NULL);
		thread_reference(thread);
	}
	ip_unlock(port);
	return (thread);
}

/*
 *	Routine:	convert_task_to_port
 *	Purpose:
 *		Convert from a task to a port.
 *		Consumes a task ref; produces a naked send right
 *		which may be invalid.  
 *	Conditions:
 *		Nothing locked.
 */

ipc_port_t
convert_task_to_port(
	task_t		task)
{
	ipc_port_t port;

	itk_lock(task);
	if (task->itk_self != IP_NULL)
		port = ipc_port_make_send(task->itk_self);
	else
		port = IP_NULL;
	itk_unlock(task);

	task_deallocate(task);
	return port;
}

/*
 *	Routine:	convert_thread_to_port
 *	Purpose:
 *		Convert from a thread to a port.
 *		Consumes a thread ref; produces a naked send right
 *		which may be invalid.
 *	Conditions:
 *		Nothing locked.
 */

ipc_port_t
convert_thread_to_port(thread_t thread)
{
	ipc_port_t port;

	thread_mutex_lock(thread);
	if (thread->ith_self != IP_NULL)
		port = ipc_port_make_send(thread->ith_self);
	else
		port = IP_NULL;
	thread_mutex_unlock(thread);

	thread_deallocate(thread);
	return port;
}

/*
 *	Routine:	space_deallocate
 *	Purpose:
 *		Deallocate a space ref produced by convert_port_to_space.
 *	Conditions:
 *		Nothing locked.
 */

void
space_deallocate(
	ipc_space_t	space)
{
	if (space != IS_NULL)
		is_release(space);
}

/*
 *	Routine:	urmach_exception_action_valid
 *	Purpose:
 *		What the routines below accept for an exception action.
 *		Only a valid port can ever be used, so a null port is
 *		accepted with whatever comes with it.  EXCEPTION_DEFAULT
 *		carries no state, so its flavor means nothing.  The other
 *		two behaviors send a state, and the flavor has to name one
 *		(#887).
 *	Conditions:
 *		Nothing locked.
 */
static boolean_t
urmach_exception_action_valid(
	ipc_port_t			port,
	exception_behavior_t		behavior,
	thread_state_flavor_t		flavor)
{
	if (!IP_VALID(port))
		return TRUE;

	switch (behavior) {
	case EXCEPTION_DEFAULT:
		return TRUE;
	case EXCEPTION_STATE:
	case EXCEPTION_STATE_IDENTITY:
		return urmach_state_count(flavor) != 0;
	default:
		return FALSE;
	}
}

/*
 *	Routine:	thread_has_its_rights
 *	Purpose:
 *		Are a thread's exception ports, and the port that it is told is
 *		its own, there to be read or changed?
 *
 *		Being active does not say it (#1217).  A thread that ends its
 *		own task gives its rights back first of all (task_terminate()),
 *		and is active until the task's others have stopped:
 *		ipc_thr_act_terminate() empties ith_self under this lock, and
 *		then releases the ports without clearing their fields.
 *	Conditions:
 *		The thread's mutex is held.
 */

boolean_t
thread_has_its_rights(
	thread_t	thread)
{
	return thread->active && thread->ith_self != IP_NULL;
}

/*
 *	Routine:	thread/task_set_exception_ports [kernel call]
 *	Purpose:
 *			Sets the thread/task exception port, flavor and
 *			behavior for the exception types specified by the mask.
 *			There will be one send right per exception per valid
 *			port.
 *	Conditions:
 *		Nothing locked.  If successful, consumes
 *		the supplied send right.
 *	Returns:
 *		KERN_SUCCESS		Changed the special port.
 *		KERN_INVALID_ARGUMENT	The thread is null,
 *					Illegal mask bit set.
 *					Illegal exception behavior
 *					A behavior with state and a
 *					flavor with none
 *		KERN_FAILURE		The thread is dead.
 */

kern_return_t
thread_set_exception_ports(
	thread_t		 	thread,
	exception_mask_t		exception_mask,
	ipc_port_t			new_port,
	exception_behavior_t		new_behavior,
	thread_state_flavor_t		new_flavor)
{
	register int	i;
	ipc_port_t	old_port[EXC_TYPES_COUNT];

	if (!thread)
		return KERN_INVALID_ARGUMENT;

	if (exception_mask & ~EXC_MASK_ALL)
		return KERN_INVALID_ARGUMENT;

	if (!urmach_exception_action_valid(new_port, new_behavior, new_flavor))
		return KERN_INVALID_ARGUMENT;

	thread_mutex_lock(thread);
	if (!thread_has_its_rights(thread)) {
		thread_mutex_unlock(thread);
		return KERN_FAILURE;
	}

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		if (exception_mask & (1 << i)) {
			old_port[i] = thread->exc_actions[i].port;
			thread->exc_actions[i].port =
				ipc_port_copy_send(new_port);
			thread->exc_actions[i].behavior = new_behavior;
			thread->exc_actions[i].flavor = new_flavor;
		} else
			old_port[i] = IP_NULL;
	}/* for */
	/*
	 * Consume send rights without any lock held.
	 */
	thread_mutex_unlock(thread);
	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++)
		if (IP_VALID(old_port[i]))
			ipc_port_release_send(old_port[i]);
	if (IP_VALID(new_port))		 /* consume send right */
		ipc_port_release_send(new_port);

        return KERN_SUCCESS;
}/* thread_set_exception_port */

kern_return_t
task_set_exception_ports(
	task_t				task,
	exception_mask_t		exception_mask,
	ipc_port_t			new_port,
	exception_behavior_t		new_behavior,
	thread_state_flavor_t		new_flavor)
{
	register int	i;
	ipc_port_t	old_port[EXC_TYPES_COUNT];

	if (task == TASK_NULL) {
		return KERN_INVALID_ARGUMENT;
	}

	if (exception_mask & ~EXC_MASK_ALL) {
		return KERN_INVALID_ARGUMENT;
	}

	if (!urmach_exception_action_valid(new_port, new_behavior, new_flavor))
		return KERN_INVALID_ARGUMENT;

        itk_lock(task);
        if (task->itk_self == IP_NULL) {
                itk_unlock(task);
                return KERN_FAILURE;
        }

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		if (exception_mask & (1 << i)) {
			old_port[i] = task->exc_actions[i].port;
			task->exc_actions[i].port =
				ipc_port_copy_send(new_port);
			task->exc_actions[i].behavior = new_behavior;
			task->exc_actions[i].flavor = new_flavor;
		} else
			old_port[i] = IP_NULL;
	}/* for */

	/*
	 * Consume send rights without any lock held.
	 */
        itk_unlock(task);
	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++)
		if (IP_VALID(old_port[i]))
			ipc_port_release_send(old_port[i]);
	if (IP_VALID(new_port))		 /* consume send right */
		ipc_port_release_send(new_port);

        return KERN_SUCCESS;
}/* task_set_exception_port */

/*
 *	Routine:	thread/task_swap_exception_ports [kernel call]
 *	Purpose:
 *			Sets the thread/task exception port, flavor and
 *			behavior for the exception types specified by the
 *			mask.
 *
 *			The old ports, behavior and flavors are returned
 *			Count specifies the array sizes on input and
 *			the number of returned ports etc. on output.  The
 *			arrays must be large enough to hold all the returned
 *			data, MIG returnes an error otherwise.  The masks
 *			array specifies the corresponding exception type(s).
 *
 *	Conditions:
 *		Nothing locked.  If successful, consumes
 *		the supplied send right.
 *
 *		Returns upto [in} CountCnt elements.
 *	Returns:
 *		KERN_SUCCESS		Changed the special port.
 *		KERN_INVALID_ARGUMENT	The thread is null,
 *					Illegal mask bit set.
 *					Illegal exception behavior
 *		KERN_FAILURE		The thread is dead.
 */

kern_return_t
thread_swap_exception_ports(
	thread_t			thread,
	exception_mask_t		exception_mask,
	ipc_port_t			new_port,
	exception_behavior_t		new_behavior,
	thread_state_flavor_t		new_flavor,
	exception_mask_array_t		masks,
	mach_msg_type_number_t		* CountCnt,
	exception_port_array_t		ports,
	exception_behavior_array_t      behaviors,
	thread_state_flavor_array_t     flavors	)
{
	register int	i,
			j,
			count;
	ipc_port_t	old_port[EXC_TYPES_COUNT];

	if (!thread)
		return KERN_INVALID_ARGUMENT;

	if (exception_mask & ~EXC_MASK_ALL) {
		return KERN_INVALID_ARGUMENT;
	}

	if (!urmach_exception_action_valid(new_port, new_behavior, new_flavor))
		return KERN_INVALID_ARGUMENT;

	thread_mutex_lock(thread);
	if (!thread_has_its_rights(thread)) {
		thread_mutex_unlock(thread);
		return KERN_FAILURE;
	}

	count = 0;

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		if (exception_mask & (1 << i)) {
			for (j = 0; j < count; j++) {
/*
 *				search for an identical entry, if found
 *				set corresponding mask for this exception.
 */
				if (thread->exc_actions[i].port == ports[j] &&
				  thread->exc_actions[i].behavior ==behaviors[j]
				  && thread->exc_actions[i].flavor ==flavors[j])
				{
					masks[j] |= (1 << i);
					break;
				}
			}/* for */
			if (j == count) {
				masks[j] = (1 << i);
				ports[j] =
				ipc_port_copy_send(thread->exc_actions[i].port);

				behaviors[j] = thread->exc_actions[i].behavior;
				flavors[j] = thread->exc_actions[i].flavor;
				count++;
			}

			old_port[i] = thread->exc_actions[i].port;
			thread->exc_actions[i].port =
				ipc_port_copy_send(new_port);
			thread->exc_actions[i].behavior = new_behavior;
			thread->exc_actions[i].flavor = new_flavor;
			if (count > *CountCnt) {
				break;
			}
		} else
			old_port[i] = IP_NULL;
	}/* for */

	/*
	 * Consume send rights without any lock held.
	 */
	thread_mutex_unlock(thread);
	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++)
		if (IP_VALID(old_port[i]))
			ipc_port_release_send(old_port[i]);
	if (IP_VALID(new_port))		 /* consume send right */
		ipc_port_release_send(new_port);
	*CountCnt = count;
	return KERN_SUCCESS;
}/* thread_swap_exception_ports */

kern_return_t
task_swap_exception_ports(
	task_t				task,
	exception_mask_t		exception_mask,
	ipc_port_t			new_port,
	exception_behavior_t		new_behavior,
	thread_state_flavor_t		new_flavor,
	exception_mask_array_t		masks,
	mach_msg_type_number_t		* CountCnt,
	exception_port_array_t		ports,
	exception_behavior_array_t      behaviors,
	thread_state_flavor_array_t     flavors		)
{
	register int	i,
			j,
			count;
	ipc_port_t	old_port[EXC_TYPES_COUNT];

	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	if (exception_mask & ~EXC_MASK_ALL) {
		return KERN_INVALID_ARGUMENT;
	}

	if (!urmach_exception_action_valid(new_port, new_behavior, new_flavor))
		return KERN_INVALID_ARGUMENT;

	itk_lock(task);
	if (task->itk_self == IP_NULL) {
		itk_unlock(task);
		return KERN_FAILURE;
	}

	count = 0;

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		if (exception_mask & (1 << i)) {
			for (j = 0; j < count; j++) {
/*
 *				search for an identical entry, if found
 *				set corresponding mask for this exception.
 */
				if (task->exc_actions[i].port == ports[j] &&
				  task->exc_actions[i].behavior == behaviors[j]
				  && task->exc_actions[i].flavor == flavors[j])
				{
					masks[j] |= (1 << i);
					break;
				}
			}/* for */
			if (j == count) {
				masks[j] = (1 << i);
				ports[j] =
				ipc_port_copy_send(task->exc_actions[i].port);
				behaviors[j] = task->exc_actions[i].behavior;
				flavors[j] = task->exc_actions[i].flavor;
				count++;
			}
			old_port[i] = task->exc_actions[i].port;
			task->exc_actions[i].port =
				ipc_port_copy_send(new_port);
			task->exc_actions[i].behavior = new_behavior;
			task->exc_actions[i].flavor = new_flavor;
			if (count > *CountCnt) {
				break;
			}
		} else
			old_port[i] = IP_NULL;
	}/* for */


	/*
	 * Consume send rights without any lock held.
	 */
	itk_unlock(task);
	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++)
		if (IP_VALID(old_port[i]))
			ipc_port_release_send(old_port[i]);
	if (IP_VALID(new_port))		 /* consume send right */
		ipc_port_release_send(new_port);
	*CountCnt = count;

	return KERN_SUCCESS;
}/* task_swap_exception_ports */

/*
 *	Routine:	thread/task_get_exception_ports [kernel call]
 *	Purpose:
 *		Clones a send right for each of the thread/task's exception
 *		ports specified in the mask and returns the behaviour
 *		and flavor of said port.
 *
 *		Returns upto [in} CountCnt elements.
 *
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		Extracted a send right.
 *		KERN_INVALID_ARGUMENT	The thread is null,
 *					Invalid special port,
 *					Illegal mask bit set.
 *		KERN_FAILURE		The thread is dead.
 */

kern_return_t
thread_get_exception_ports(
	thread_t			thread,
	exception_mask_t                exception_mask,
	exception_mask_array_t		masks,
	mach_msg_type_number_t		* CountCnt,
	exception_port_array_t		ports,
	exception_behavior_array_t      behaviors,
	thread_state_flavor_array_t     flavors		)
{
	register int	i,
			j,
			count;

	if (!thread)
		return KERN_INVALID_ARGUMENT;

	if (exception_mask & ~EXC_MASK_ALL) {
		return KERN_INVALID_ARGUMENT;
	}

	thread_mutex_lock(thread);
	if (!thread_has_its_rights(thread)) {
		thread_mutex_unlock(thread);
		return KERN_FAILURE;
	}

	count = 0;

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		if (exception_mask & (1 << i)) {
			for (j = 0; j < count; j++) {
/*
 *				search for an identical entry, if found
 *				set corresponding mask for this exception.
 */
				if (thread->exc_actions[i].port == ports[j] &&
				  thread->exc_actions[i].behavior ==behaviors[j]
				  && thread->exc_actions[i].flavor == flavors[j])
				{
					masks[j] |= (1 << i);
					break;
				}
			}/* for */
			if (j == count) {
				masks[j] = (1 << i);
				ports[j] =
				ipc_port_copy_send(thread->exc_actions[i].port);
				behaviors[j] = thread->exc_actions[i].behavior;
				flavors[j] = thread->exc_actions[i].flavor;
				count++;
				if (count >= *CountCnt) {
					break;
				}
			}
		}
	}/* for */

	thread_mutex_unlock(thread);

	*CountCnt = count;
	return KERN_SUCCESS;
}/* thread_get_exception_ports */

kern_return_t
task_get_exception_ports(
	task_t				task,
	exception_mask_t                exception_mask,
	exception_mask_array_t		masks,
	mach_msg_type_number_t		* CountCnt,
	exception_port_array_t		ports,
	exception_behavior_array_t      behaviors,
	thread_state_flavor_array_t     flavors		)
{
	register int	i,
			j,
			count;

	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	if (exception_mask & ~EXC_MASK_ALL) {
		return KERN_INVALID_ARGUMENT;
	}

	itk_lock(task);
	if (task->itk_self == IP_NULL) {
		itk_unlock(task);
		return KERN_FAILURE;
	}

	count = 0;

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		if (exception_mask & (1 << i)) {
			for (j = 0; j < count; j++) {
/*
 *				search for an identical entry, if found
 *				set corresponding mask for this exception.
 */
				if (task->exc_actions[i].port == ports[j] &&
				  task->exc_actions[i].behavior == behaviors[j]
				  && task->exc_actions[i].flavor == flavors[j])
				{
					masks[j] |= (1 << i);
					break;
				}
			}/* for */
			if (j == count) {
				masks[j] = (1 << i);
				ports[j] =
				  ipc_port_copy_send(task->exc_actions[i].port);
				behaviors[j] = task->exc_actions[i].behavior;
				flavors[j] = task->exc_actions[i].flavor;
				count++;
				if (count > *CountCnt) {
					break;
				}
			}
		}
	}/* for */

	itk_unlock(task);

	*CountCnt = count;
	return KERN_SUCCESS;
}/* task_get_exception_ports */
