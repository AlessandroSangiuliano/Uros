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
 * Revision 1.1.2.8  1994/02/26  17:38:42  bolinger
 * 	Merge up to colo_shared.
 * 	[1994/02/26  17:31:59  bolinger]
 *
 * 	Move profiling data from thread to activation.
 * 	[1994/02/25  23:44:17  bolinger]
 *
 * Revision 1.1.2.7  1994/02/25  23:15:11  dwm
 * 	To cope with usage in MIG stubs, act_reference and
 * 	act_deallocate must guard against null.
 * 	[1994/02/25  23:15:04  dwm]
 * 
 * Revision 1.1.2.6  1994/02/09  00:42:59  dwm
 * 	Remove various unused future hooks to conserve wired memory.
 * 	[1994/02/09  00:35:22  dwm]
 * 
 * Revision 1.1.2.5  1994/01/26  15:47:27  bolinger
 * 	Merge up to colo_shared.
 * 	[1994/01/25  22:58:09  bolinger]
 * 
 * 	Keep prototypes current.
 * 	[1994/01/25  18:52:06  bolinger]
 * 
 * Revision 1.1.2.4  1994/01/25  18:37:39  dwm
 * 	Move ast here from shuttle.
 * 	[1994/01/25  18:34:29  dwm]
 * 
 * Revision 1.1.2.3  1994/01/17  18:09:08  dwm
 * 	add dump_act() proto - debugging.
 * 	[1994/01/17  16:07:03  dwm]
 * 
 * Revision 1.1.2.2  1994/01/14  18:27:34  dwm
 * 	Coloc: comment out unused act_yank
 * 	[1994/01/14  17:59:39  dwm]
 * 
 * Revision 1.1.2.1  1994/01/12  17:53:13  dwm
 * 	Coloc: initial restructuring to follow Utah model.
 * 	This file defines the activation structure.
 * 	[1994/01/12  17:15:19  dwm]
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
 *      Author: Bryan Ford, University of Utah CSL
 *
 *      File:   thread_act.h
 *
 *      thread activation definitions
 */
#ifndef	_KERN_THREAD_ACT_H_
#define _KERN_THREAD_ACT_H_

#include <mach_assert.h>
#include <thread_swapper.h>

#include <cputypes.h>
#include <mach/rpc.h>
#include <mach/vm_param.h>
#include <mach/thread_info.h>
#include <mach/exception.h>
#include <kern/kern_types.h>
#include <kern/lock.h>
#include <kern/queue.h>
#include <kern/etap_macros.h>
#include <kern/waker_track.h>
#include <machine/thread_act.h>

#if	MACH_ASSERT
/*
 * Debugging support - "watchacts", a patchable selective trigger
 */
extern unsigned int watchacts;	/* debug printf trigger */
#define WA_SCHED	0x001	/* kern/sched_prim.c	*/
#define WA_THR		0x002	/* kern/thread.c	*/
#define WA_ACT_LNK	0x004	/* kern/thread_act.c act mgmt	*/
#define WA_ACT_HDLR	0x008	/* kern/thread_act.c act hldrs	*/
#define WA_TASK		0x010	/* kern/task.c		*/
#define WA_BOOT		0x020	/* bootstrap,startup.c	*/
#define WA_PCB		0x040	/* machine/pcb.c	*/
#define WA_PORT		0x080	/* ports + port sets	*/
#define WA_EXIT		0x100	/* exit path		*/
#define WA_SWITCH	0x200	/* context switch (!!)	*/
#define WA_STATE	0x400	/* get/set state  (!!)	*/
#define WA_ALL		(~0)
#endif	/* MACH_ASSERT */

typedef struct ReturnHandler {
	struct ReturnHandler *next;
	void (*handler)(struct ReturnHandler *rh,
				struct thread_shuttle *thr_act);
} ReturnHandler;

#define THR_ACT_NULL ((thread_act_t)0)

/* Exported to world */

extern kern_return_t	act_get_state(thread_act_t, int, thread_state_t,
				mach_msg_type_number_t *);
extern kern_return_t	act_set_state(thread_act_t, int, thread_state_t,
				mach_msg_type_number_t);
extern kern_return_t	act_disable_task_locked(thread_act_t);
extern kern_return_t	thread_abort(thread_act_t);
extern kern_return_t	thread_abort_safely(thread_act_t);
extern void		thread_release(thread_act_t);
extern kern_return_t	thread_resume(thread_act_t);
extern kern_return_t	thread_suspend(thread_act_t);
extern kern_return_t	thread_terminate(thread_act_t);

/* Following are exported only to mach_host code */
extern kern_return_t	thread_dowait(thread_act_t, boolean_t);
extern void		thread_hold(thread_act_t);

#define	act_lock_init(thr_act)	mutex_init(&(thr_act)->mutex, ETAP_THREAD_ACT)
#define	act_lock(thr_act)	mutex_lock(&(thr_act)->mutex)
#define	act_lock_try(thr_act)	mutex_try(&(thr_act)->mutex)
#define	act_unlock(thr_act)	mutex_unlock(&(thr_act)->mutex)

/*
 * A reference to an activation is one to its thread, whose count is the only
 * one (kern/thread.c, "A thread's references").  MIG's stubs hand both a null
 * activation, for a port that names none.
 */
extern void		thread_reference(struct thread_shuttle *);
extern void		thread_deallocate(struct thread_shuttle *);

static __inline__ void
act_reference(thread_act_t thr_act)
{
	if (thr_act != THR_ACT_NULL)
		thread_reference(thr_act);
}

static __inline__ void
act_deallocate(thread_act_t thr_act)
{
	if (thr_act != THR_ACT_NULL)
		thread_deallocate(thr_act);
}

extern kern_return_t	thread_get_special_port(thread_act_t, int,
					ipc_port_t *);
extern kern_return_t	thread_set_special_port(thread_act_t, int,
					ipc_port_t);
extern void		install_special_handler(thread_act_t);
extern void		act_execute_returnhandlers(void);
extern void		act_setup(thread_act_t, struct task *);
extern void		act_teardown(thread_act_t);

/* machine-dependent functions */
extern void		act_machine_init(void);
extern kern_return_t	act_machine_create(struct task *, thread_act_t);
extern void		act_machine_destroy(thread_act_t);
extern kern_return_t	act_machine_set_state(thread_act_t,
					thread_flavor_t, thread_state_t,
					mach_msg_type_number_t );
extern kern_return_t	act_machine_get_state(thread_act_t,
					thread_flavor_t, thread_state_t,
					mach_msg_type_number_t *);
extern void		act_machine_switch_pcb(thread_act_t);
extern int		dump_act(thread_act_t);	/* debugging */

#endif /* _KERN_THREAD_ACT_H_ */
