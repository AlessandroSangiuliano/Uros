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
 * Revision 2.16.3.2  92/03/03  16:19:04  jeffreyh
 * 	Changes from TRUNK
 * 	[92/02/26  11:52:59  jeffreyh]
 * 
 * Revision 2.17  92/01/03  20:13:19  dbg
 * 	Add quick dispatch to Mach Kernel messages.
 * 	[91/12/18            dbg]
 * 
 * Revision 2.16  91/12/14  14:28:41  jsb
 * 	Removed ipc_fields.h hack.
 * 
 * Revision 2.15  91/11/14  16:58:17  rpd
 * 	Added ipc_fields.h hack.
 *	Use IP_NORMA_IS_PROXY macro instead of ipc_space_remote.
 * 	[91/11/00            jsb] 
 * 
 * Revision 2.14  91/10/09  16:11:23  af
 * 	Added <ipc/ipc_notify.h>.  Fixed type-mismatch in msg_rpc_trap.
 * 	[91/09/02            rpd]
 * 
 * Revision 2.13  91/08/28  11:13:53  jsb
 * 	Changed MACH_RCV_TOO_LARGE and MACH_RCV_INVALID_NOTIFY to work
 * 	like MACH_RCV_HEADER_ERROR, using ipc_kmsg_copyout_dest.
 * 	[91/08/12            rpd]
 * 
 * 	Added seqno argument to ipc_mqueue_receive.
 * 	Updated mach_msg_trap fast path for seqno processing.
 * 	[91/08/10            rpd]
 * 	Fixed mach_msg_interrupt to check for MACH_RCV_IN_PROGRESS.
 * 	[91/08/03            rpd]
 * 	Renamed clport things to norma_ipc things.
 * 	[91/08/15  08:24:12  jsb]
 * 
 * Revision 2.12  91/07/31  17:43:41  dbg
 * 	Add mach_msg_interrupt to force a thread waiting in mach_msg_continue
 * 	or mach_msg_receive_continue into a stable state.
 * 	[91/07/30  17:02:11  dbg]
 * 
 * Revision 2.11  91/06/25  10:27:47  rpd
 * 	Fixed ikm_cache critical sections to avoid blocking operations.
 * 	[91/05/23            rpd]
 * 
 * Revision 2.10  91/06/17  15:46:33  jsb
 * 	Renamed NORMA conditionals.
 * 	[91/06/17  10:46:35  jsb]
 * 
 * Revision 2.9  91/06/06  17:06:12  jsb
 * 	A little more NORMA_IPC support.
 * 	[91/05/13  17:22:08  jsb]
 * 
 * Revision 2.8  91/05/14  16:38:44  mrt
 * 	Correcting copyright
 * 
 * Revision 2.7  91/03/16  14:49:09  rpd
 * 	Replaced ipc_thread_switch with thread_handoff.
 * 	Replaced ith_saved with ikm_cache.
 * 	[91/02/16            rpd]
 * 	Made null mach_msg_trap measurement easier.
 * 	[91/01/29            rpd]
 * 
 * Revision 2.6  91/02/05  17:24:37  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  15:53:02  mrt]
 * 
 * Revision 2.5  91/01/08  15:15:03  rpd
 * 	Added KEEP_STACKS support.
 * 	[91/01/07            rpd]
 * 	Changed to use thread_syscall_return.
 * 	Added msg_receive_continue.
 * 	[90/12/18            rpd]
 * 	Added mach_msg_continue, mach_msg_receive_continue.
 * 	Changes to support kernel stack discarding/hand-off.
 * 	[90/12/09  17:29:04  rpd]
 * 
 * 	Removed MACH_IPC_GENNOS.
 * 	[90/11/08            rpd]
 * 
 * Revision 2.4  90/12/14  11:01:36  jsb
 * 	Added NORMA_IPC support: always ipc_mqueue_send() to a remote port.
 * 	[90/12/13  21:25:47  jsb]
 * 
 * Revision 2.3  90/11/05  14:30:29  rpd
 * 	Removed ipc_object_release_macro.
 * 	Changed ip_reference to ipc_port_reference.
 * 	Changed ip_release to ipc_port_release.
 * 	Changed io_release to ipc_object_release.
 * 	Use new io_reference and io_release.
 * 	Use new ip_reference and ip_release.
 * 	[90/10/29            rpd]
 * 
 * Revision 2.2  90/06/02  14:52:22  rpd
 * 	Created for new IPC.
 * 	[90/03/26  21:05:49  rpd]
 * 
 */
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990,1989 Carnegie Mellon University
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
 *	File:	ipc/mach_msg.c
 *	Author:	Rich Draves
 *	Date:	1989
 *
 *	Exported message traps.  See mach/message.h.
 */

#include <cpus.h>
#include <mach_rt.h>

#include <mach/kern_return.h>
#include <mach/port.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <kern/assert.h>
#include <kern/syscall_profile.h>	/* #411: the per-trap phase sample */

/*
 * 🔥 #559: WHICH ROUTE THE TRAFFIC TOOK, counted rather than assumed.
 *
 * A trap reaching this file takes one of three roads, and a breakdown means
 * something different on each: the combined hot path, the same path fallen off
 * into its slow_* labels, or -- for a send-only or receive-only trap, which
 * never enters that block at all -- mach_msg_send() and mach_msg_receive().
 * This issue was opened believing the benchmark used the second.  It uses the
 * third, and only reading the source said so.
 *
 * ⚠️ A breakdown that does not say what fraction of the traffic it describes
 * invites the reader to assume it describes all of it.  These are the
 * denominator, printed beside the hot-path counters #392 already prints.
 *
 * Compiled only with the profile, so the shipping kernel counts nothing.
 */
#if	SYSCALL_PROFILE
unsigned int	c_route_msg_send = 0;
unsigned int	c_route_msg_receive = 0;
unsigned int	c_route_msg_continue = 0;
#define	SP_ROUTE(c)	((c)++)
#else
#define	SP_ROUTE(c)	MACRO_BEGIN MACRO_END
#endif
#include <kern/counters.h>
#include <kern/cpu_number.h>
#include <kern/lock.h>
#include <kern/rcu.h>
#include <kern/sched_prim.h>
#include <kern/ipc_sched.h>
#include <kern/exception.h>
#include <kern/misc_protos.h>
#include <vm/vm_map.h>
#include <ipc/ipc_kmsg.h>
#include <ipc/ipc_mqueue.h>
#include <ipc/ipc_object.h>
#include <ipc/ipc_notify.h>
#include <ipc/ipc_port.h>
#include <ipc/ipc_pset.h>
#include <ipc/ipc_space.h>
#include <ipc/ipc_thread.h>
#include <ipc/ipc_entry.h>
#include <ipc/mach_msg.h>
#include <kern/kalloc.h>
#include <kern/thread_swap.h>
#if	MACH_RT
#include <kern/rtalloc.h>
#endif	/* MACH_RT */



/*
 * Forward declarations
 */

mach_msg_return_t mach_msg_send(
	mach_msg_header_t	*msg,
	mach_msg_option_t	option,
	mach_msg_size_t		send_size,
	mach_msg_timeout_t	timeout,
	mach_port_t		notify,
	mach_port_t		rcv_name);

mach_msg_return_t mach_msg_receive(
	mach_msg_header_t	*msg,
	mach_msg_option_t	option,
	mach_msg_size_t		rcv_size,
	mach_port_t		rcv_name,
	mach_msg_timeout_t	timeout,
	mach_port_t		notify,
	mach_msg_size_t		slist_size);

mach_msg_return_t msg_receive_error(
	ipc_kmsg_t		kmsg,
	mach_msg_header_t	*msg,
	mach_msg_option_t	option,
	mach_port_seqno_t	seqno,
	ipc_space_t		space,
	mach_msg_size_t		rcv_size);

/* the size of each trailer has to be listed here for copyout purposes */
mach_msg_trailer_size_t trailer_size[] = {
          sizeof(mach_msg_trailer_t),
	  sizeof(mach_msg_seqno_trailer_t),
	  sizeof(mach_msg_security_trailer_t) };

/*
 * #842: one entry per element up to MACH_RCV_TRAILER_SENDER, which is what
 * REQUESTED_TRAILER_SIZE() clamps to and mach_msg_overwrite_trap() refuses
 * past: a trailer added without its entry here would be read from beyond
 * the table.
 */
_Static_assert(sizeof trailer_size / sizeof trailer_size[0]
		   == MACH_RCV_TRAILER_SENDER + 1,
	       "trailer_size[] must have one entry per trailer element");

security_token_t KERNEL_SECURITY_TOKEN = KERNEL_SECURITY_TOKEN_VALUE;

mach_msg_format_0_trailer_t trailer_template = {
	/* mach_msg_trailer_type_t */ MACH_MSG_TRAILER_FORMAT_0,
	/* mach_msg_trailer_size_t */ MACH_MSG_TRAILER_MINIMUM_SIZE,
        /* mach_port_seqno_t */       0,
	/* security_token_t */        KERNEL_SECURITY_TOKEN_VALUE
};

#if	NCPUS > 1
/*
 * #777: will the receive that follows this send block?  Asked before the
 * send wakes anyone, because the hand-off on block (#356) queues the woken
 * thread on this processor, where it runs only once this thread leaves it.
 * Two cases are sure enough to bet on, and nothing else is:
 *
 *   - the receive is on the reply port the message itself carries (the same
 *     name in this space): a MIG client's RPC, whose reply cannot exist
 *     before the request has been served;
 *   - the queue it receives from is empty now: a server between requests.
 *
 * The second is a look, under the locks ipc_mqueue_copyin() takes and in its
 * order, not a hold across the send: a message can arrive between the look
 * and the block, and a reply port can keep a stale reply (#583).  A bet lost
 * that way is undone where it shows, not prevented here.  A receive that
 * cannot block -- a poll with a timeout of zero, a name that is no receive
 * right or set, a port inside a set -- returns at once, so it is no bet.
 */
static boolean_t
urmach_msg_rcv_will_block(
	ipc_space_t	space,
	mach_port_t	reply_name,
	mach_port_t	rcv_name)
{
	ipc_entry_t	entry;
	ipc_mqueue_t	mqueue;
	boolean_t	empty = FALSE;

	if (!MACH_PORT_VALID(rcv_name))
		return FALSE;
	if (reply_name == rcv_name)
		return TRUE;

	is_read_lock(space);
	if (!space->is_active ||
	    (entry = ipc_entry_lookup(space, rcv_name)) == IE_NULL) {
		is_read_unlock(space);
		return FALSE;
	}
	if (entry->ie_bits & MACH_PORT_TYPE_RECEIVE) {
		ipc_port_t	port = (ipc_port_t) entry->ie_object;

		ip_lock(port);
		is_read_unlock(space);
		if (port->ip_pset == IPS_NULL) {
			mqueue = &port->ip_messages;
			imq_lock(mqueue);
			empty = ipc_kmsg_queue_empty(&mqueue->imq_messages);
			imq_unlock(mqueue);
		}
		ip_unlock(port);
	} else if (entry->ie_bits & MACH_PORT_TYPE_PORT_SET) {
		ipc_pset_t	pset = (ipc_pset_t) entry->ie_object;

		ips_lock(pset);
		is_read_unlock(space);
		mqueue = &pset->ips_messages;
		imq_lock(mqueue);
		empty = ipc_kmsg_queue_empty(&mqueue->imq_messages);
		imq_unlock(mqueue);
		ips_unlock(pset);
	} else
		is_read_unlock(space);
	return empty;
}
#endif	/* NCPUS > 1 */

/*
 *	Routine:	mach_msg_send
 *	Purpose:
 *		Send a message.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		MACH_MSG_SUCCESS	Sent the message.
 *		MACH_SEND_MSG_TOO_SMALL	Message smaller than a header.
 *		MACH_SEND_TOO_LARGE	Message, or an array it carries, too
 *					large for the kernel (#808).
 *		MACH_SEND_NO_BUFFER	Couldn't allocate buffer.
 *		MACH_SEND_INVALID_DATA	Couldn't copy message data.
 *		MACH_SEND_INVALID_HEADER
 *			Illegal value in the message header bits.
 *		MACH_SEND_INVALID_DEST	The space is dead.
 *		MACH_SEND_INVALID_NOTIFY	Bad notify port.
 *		MACH_SEND_INVALID_DEST	Can't copyin destination port.
 *		MACH_SEND_INVALID_REPLY	Can't copyin reply port.
 *		MACH_SEND_TIMED_OUT	Timeout expired without delivery.
 *		MACH_SEND_INTERRUPTED	Delivery interrupted.
 *
 *	(#808: MACH_SEND_NO_NOTIFY, MACH_SEND_WILL_NOTIFY and
 *	MACH_SEND_NOTIFY_IN_PROGRESS were listed here; message.h has none
 *	of them, nothing returns them, and 0x1000000e is MACH_SEND_TOO_LARGE.)
 */

mach_msg_return_t
mach_msg_send(
	mach_msg_header_t	*msg,
	mach_msg_option_t	option,
	mach_msg_size_t		send_size,
	mach_msg_timeout_t	timeout,
	mach_port_t		notify,
	mach_port_t		rcv_name)	/* #777: the receive after it, or null */
{
	ipc_space_t space = current_space();
	vm_map_t map = current_map();
	ipc_kmsg_t kmsg;
	mach_msg_return_t mr;
#if	NCPUS > 1
	mach_port_t reply_name;
#endif	/* NCPUS > 1 */

	SP_ROUTE(c_route_msg_send);		/* #559 */

	mr = ipc_kmsg_get(msg, send_size, &kmsg, space);

	if (mr != MACH_MSG_SUCCESS)
		return mr;
#if	NCPUS > 1
	/* #777: by name, before ipc_kmsg_copyin() turns it into a port */
	reply_name = kmsg->ikm_header.msgh_local_port;
#endif	/* NCPUS > 1 */

	/*
	 * #559: the buffer and the send-side copy, fused.  This is the route a
	 * send-only trap takes -- it never enters the hot path at all, because
	 * that block is gated on the combined option -- so none of the marks in
	 * mach_msg_overwrite_trap() are on the way.
	 */
	SP_MARK(SP_KMSGGET);

	if (option & MACH_SEND_CANCEL) {
		if (notify == MACH_PORT_NULL)
			mr = MACH_SEND_INVALID_NOTIFY;
		else
			mr = ipc_kmsg_copyin(kmsg, space, map, notify);
	} else
		mr = ipc_kmsg_copyin(kmsg, space, map, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS) {
		ikm_free(kmsg);
		return mr;
	}

	SP_MARK(SP_RESOLVE);		/* #559: names -> ports, the general way */

#if	NCPUS > 1
	/*
	 * #777: the hand-off on block only where this thread blocks next -- its
	 * caller says so (MACH_SEND_HANDOFF), or the receive after it will.  A
	 * plain send that goes on running leaves the thread it wakes to an idle
	 * processor.  One-shot, for the receiver alone: ipc_mqueue_deliver()
	 * names it, and the hint is cleared below whether or not it did.
	 */
	if (sched_rpc_handoff) {
		thread_t self = current_thread();

		/*
		 * A hand-off still pending from an earlier call is a promise
		 * broken: that call said it would block next, and this one is
		 * not a receive.  Undone first, so that the name below is this
		 * send's.
		 */
		if (self->handoff_wakee != THREAD_NULL)
			(void) thread_handoff_undo(SCHED_HANDOFF_UNDO_RETURN);
		if ((option & MACH_SEND_HANDOFF) ||
		    urmach_msg_rcv_will_block(space, reply_name, rcv_name))
			self->handoff_hint = TRUE;
	}
#endif	/* NCPUS > 1 */
	mr = ipc_mqueue_send(kmsg, option & MACH_SEND_TIMEOUT, timeout);
#if	NCPUS > 1
	current_thread()->handoff_hint = FALSE;
	/*
	 * MACH_SEND_HANDOFF on a send alone says the block comes in the NEXT
	 * call: this call's return to user space is part of the promise, so
	 * it may pass once (mach_msg_overwrite_trap()); the next return that
	 * finds the hand-off still pending undoes it, and a tick if no call
	 * comes (thread_quantum_update()).
	 */
	if ((option & MACH_SEND_HANDOFF) && !(option & MACH_RCV_MSG) &&
	    current_thread()->handoff_wakee != THREAD_NULL)
		current_thread()->handoff_spare = TRUE;
#endif	/* NCPUS > 1 */

	/*
	 * #559: the enqueue and the wake, in one column because from here they
	 * are one call.  On the hot path the same work is five -- queue, pick,
	 * claim, park, deliver -- and the difference between one column and
	 * five is the difference between the two shapes, not a coarser
	 * instrument.
	 */
	SP_MARK(SP_MQSEND);

	if (mr != MACH_MSG_SUCCESS) {
	    mr |= ipc_kmsg_copyout_pseudo(kmsg, space, map, MACH_MSG_BODY_NULL);
	    (void) ipc_kmsg_put(msg, kmsg, kmsg->ikm_header.msgh_size);
	}

	return mr;
}

#define FREE_SCATTER_LIST(s, l, rt) 			\
MACRO_BEGIN						\
	if((s) != MACH_MSG_BODY_NULL) { 		\
		KFREE(((vm_offset_t)(s)), (l), rt);	\
	}						\
MACRO_END

/*
 *	Routine:	mach_msg_receive
 *	Purpose:
 *		Receive a message.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		MACH_MSG_SUCCESS	Received a message.
 *		MACH_RCV_INVALID_NAME	The name doesn't denote a right,
 *			or the denoted right is not receive or port set.
 *		MACH_RCV_IN_SET		Receive right is a member of a set.
 *		MACH_RCV_TOO_LARGE	Message wouldn't fit into buffer.
 *		MACH_RCV_TIMED_OUT	Timeout expired without a message.
 *		MACH_RCV_INTERRUPTED	Reception interrupted.
 *		MACH_RCV_PORT_DIED	Port/set died while receiving.
 *		MACH_RCV_PORT_CHANGED	Port moved into set while receiving.
 *		MACH_RCV_INVALID_DATA	Couldn't copy to user buffer.
 *		MACH_RCV_INVALID_NOTIFY	Bad notify port.
 *		MACH_RCV_HEADER_ERROR
 */

mach_msg_return_t
mach_msg_receive(
	mach_msg_header_t	*msg,
	mach_msg_option_t	option,
	mach_msg_size_t		rcv_size,
	mach_port_t		rcv_name,
	mach_msg_timeout_t	timeout,
	mach_port_t		notify,
	mach_msg_size_t		slist_size)
{
	ipc_thread_t self = current_thread();
	ipc_space_t space = current_space();
	vm_map_t map = current_map();
	ipc_object_t object;
	ipc_mqueue_t mqueue;
	ipc_kmsg_t kmsg;
	mach_port_seqno_t seqno;
	mach_msg_return_t mr;
	mach_msg_body_t *slist;
	mach_msg_format_0_trailer_t *trailer;
#if	MACH_RT
	boolean_t slist_rt;
#endif	/* MACH_RT */

	SP_ROUTE(c_route_msg_receive);		/* #559 */

	mr = ipc_mqueue_copyin(space, rcv_name, &mqueue, &object);

	SP_MARK(SP_RESOLVE);		/* #559: the receive port, resolved */

	if (mr != MACH_MSG_SUCCESS) {
		return mr;
	}
	/* hold ref for object; mqueue is locked */

#if	MACH_RT
	/* NOTE: This only works for true ports, and not port sets */
	slist_rt = ipc_object_is_rt(object);
#endif	/* MACH_RT */

	/*
 	 * If MACH_RCV_OVERWRITE was specified, both receive_msg (msg)
	 * and receive_msg_size (slist_size) need to be non NULL.
	 */
	if (option & MACH_RCV_OVERWRITE) {
		if (slist_size < sizeof(mach_msg_base_t)) {
			imq_unlock(mqueue);
			ipc_object_release(object);
			return MACH_RCV_SCATTER_SMALL;
		} else {
			slist_size -= sizeof(mach_msg_header_t);
			imq_unlock(mqueue);
			/*
			 * #808: the list is the caller's buffer, copied in
			 * whole, and its size is the caller's.  No list
			 * describes more than the largest message the kernel
			 * takes inline, and a larger one would be a kalloc
			 * that rounds to a page in a vm_size_t of 32 bits on
			 * i386: it is refused before it is asked for.
			 */
			if (slist_size > IKM_MAX_MSG_SIZE) {
				ipc_object_release(object);
				return MACH_RCV_INVALID_DATA;
			}
			slist = (mach_msg_body_t *)KALLOC(slist_size, slist_rt);
			if (slist == MACH_MSG_BODY_NULL) {
				ipc_object_release(object);
				return MACH_RCV_INVALID_DATA;
			}
			/* #808: and given back when it cannot be read. */
			if (copyin((char *) (msg + 1), (char *)slist,
				   slist_size)) {
				FREE_SCATTER_LIST(slist, slist_size, slist_rt);
				ipc_object_release(object);
				return MACH_RCV_INVALID_DATA;
			}
			/*
			 * #808: the count against the room after the body, in
			 * a division that cannot wrap -- the product it
			 * replaces wrapped in 32 bits on i386 -- and with the
			 * body's own size, which on x86-64 is 8 bytes and not
			 * the 4 of its count: the last descriptor could end
			 * four bytes past the list.
			 */
			if (slist->msgh_descriptor_count >
			    (slist_size - sizeof(mach_msg_body_t))
			    / sizeof(mach_msg_descriptor_t)) {
				FREE_SCATTER_LIST(slist, slist_size, slist_rt);
				ipc_object_release(object);
				return MACH_RCV_INVALID_TYPE;
			}
			imq_lock(mqueue);
		}
	} else {
		slist = MACH_MSG_BODY_NULL;
	}
	
	self->ith_option = option;
	self->ith_scatter_list = slist;
	self->ith_scatter_list_size = slist_size;
	self->ith_msg = (void *) msg;
	self->ith_object = (void *) object;
	self->ith_notify = notify;

	/*
	 * #808: the trailer bits go with the timeout.  The queue measures the
	 * message against rcv_size with the trailer the option asks for, and
	 * without them it measured the smallest one while the copyout below
	 * writes the one asked for -- up to MAX_TRAILER_SIZE less 8 bytes past
	 * rcv_size, into the receiver's own memory.
	 */
	mr = ipc_mqueue_receive(mqueue,
				option & (MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_MASK),
				rcv_size, timeout, FALSE,
				mach_msg_receive_continue,
				&kmsg, &seqno);
	/*
	 * #559: what is left of the receive once the sleep has been taken out.
	 * The sleep itself is already three columns -- wait, RUNQ, SWITCH --
	 * marked from the scheduler, so this is the finding-the-message half
	 * and not the waiting-for-it half.
	 */
	SP_MARK(SP_MQRECV);


	/* mqueue is unlocked */
	ipc_object_release(object);
#if	NCPUS > 1
	/*
	 * #777: back from the receive with a hand-off still pending, so it found
	 * a message, or failed, instead of blocking -- a block would have let the
	 * woken thread run and forgotten it (thread_invoke()).  The bet is lost
	 * here, and the thread it queued must not wait behind this one.
	 */
	if (self->handoff_wakee != THREAD_NULL)
		(void) thread_handoff_undo(SCHED_HANDOFF_UNDO_RECEIVE);
#endif	/* NCPUS > 1 */

	if (mr != MACH_MSG_SUCCESS) {
		if (mr == MACH_RCV_TOO_LARGE || mr == MACH_RCV_SCATTER_SMALL
		    ) {
			if (msg_receive_error(kmsg, msg, option, seqno, space, rcv_size)
			    == MACH_RCV_INVALID_DATA)
				mr = MACH_RCV_INVALID_DATA;
		}
		FREE_SCATTER_LIST(slist, slist_size, slist_rt);
		return mr;
	}
	trailer = (mach_msg_format_0_trailer_t *)
			((vm_offset_t)&kmsg->ikm_header +
			round_msg(kmsg->ikm_header.msgh_size));
	if (option & MACH_RCV_TRAILER_MASK) {
		trailer->msgh_seqno = seqno;
		trailer->msgh_trailer_size = REQUESTED_TRAILER_SIZE(option);
	}

	if (option & MACH_RCV_NOTIFY) {
		if (notify == MACH_PORT_NULL)
			mr = MACH_RCV_INVALID_NOTIFY;
		else
			mr = ipc_kmsg_copyout(kmsg, space, map, notify, slist);
	} else {
		mr = ipc_kmsg_copyout(kmsg, space, map, MACH_PORT_NULL, slist);
	}

	SP_MARK(SP_COPYOUT);		/* #559: ports -> names, general way */

	if (mr != MACH_MSG_SUCCESS) {
		if ((mr &~ MACH_MSG_MASK) == MACH_RCV_BODY_ERROR
		    ) {
			if (ipc_kmsg_put(msg, kmsg, kmsg->ikm_header.msgh_size +
			   trailer->msgh_trailer_size) == MACH_RCV_INVALID_DATA)
				mr = MACH_RCV_INVALID_DATA;
		} 
		else {
			if (msg_receive_error(kmsg, msg, option, seqno, space, rcv_size)
						== MACH_RCV_INVALID_DATA)
				mr = MACH_RCV_INVALID_DATA;
		}

		FREE_SCATTER_LIST(slist, slist_size, slist_rt);
		return mr;
	}
	mr = ipc_kmsg_put(msg, kmsg, 
		kmsg->ikm_header.msgh_size + trailer->msgh_trailer_size);

	SP_MARK(SP_PUT);		/* #559: 🔥 the receive-side copy */

	FREE_SCATTER_LIST(slist, slist_size, slist_rt);

	return mr;
}


/*
 *	Routine:	mach_msg_receive_continue
 *	Purpose:
 *		Continuation for mach_msg_receive after blocking
 *		in ipc_mqueue_receive.  Replicates the post-block
 *		processing from both ipc_mqueue_receive and
 *		mach_msg_receive, then returns directly to userspace.
 *	Conditions:
 *		Called via Thread_continue -> thread_continue with
 *		the kernel stack reset.  Cannot return normally.
 */
/*
 * #871: a blocked receive that ends with no message.  The reference
 * ipc_mqueue_copyin() took and the scatter list belong to the wait, and a
 * receive that blocked does not come back to mach_msg_receive() to have them
 * given back.  Does not return.
 */
static void
urmach_msg_receive_failed(
	ipc_thread_t		self,
	ipc_object_t		object,
	mach_msg_return_t	mr)
{
	mach_msg_body_t *slist = self->ith_scatter_list;
	mach_msg_size_t slist_size = self->ith_scatter_list_size;
#if	MACH_RT
	boolean_t slist_rt = ipc_object_is_rt(object);
#endif	/* MACH_RT */

	ipc_object_release(object);
	FREE_SCATTER_LIST(slist, slist_size, slist_rt);
	thread_set_syscall_return(self, mr);
	thread_exception_return();
	/*NOTREACHED*/
}

void
mach_msg_receive_continue(void)
{
	ipc_thread_t self = current_thread();
	ipc_mqueue_t mqueue = (ipc_mqueue_t) self->ith_mqueue;
	mach_msg_option_t option = self->ith_option;
	mach_msg_size_t max_size = self->ith_msize;
	mach_msg_header_t *msg = (mach_msg_header_t *) self->ith_msg;
	ipc_object_t object = (ipc_object_t) self->ith_object;
	mach_port_t notify = self->ith_notify;
	ipc_kmsg_t kmsg;
	mach_port_seqno_t seqno = 0;
	ipc_port_t port = IP_NULL;
	mach_msg_return_t mr;
	kern_return_t save_wait_result;
	ipc_space_t space;
	vm_map_t map;
	mach_msg_format_0_trailer_t *trailer;
	mach_msg_body_t *slist;
	mach_msg_size_t slist_size;
#if	MACH_RT
	boolean_t slist_rt;
#endif	/* MACH_RT */

	/* === Post-block from ipc_mqueue_receive === */

	if (option & MACH_RCV_TIMEOUT)
		reset_timeout_check(&self->timer);

	save_wait_result = self->wait_result;
	imq_lock(mqueue);

	if (self->ith_state == MACH_MSG_SUCCESS) {
		/* pick up the message that was handed to us */
		kmsg = self->ith_kmsg;
		seqno = self->ith_seqno;
		port = kmsg->ikm_dest;
		goto finish_receive;
	}

	switch (self->ith_state) {
	    case MACH_RCV_PORT_DIED:
	    case MACH_RCV_PORT_CHANGED:
		imq_unlock(mqueue);
		urmach_msg_receive_failed(self, object, self->ith_state);
		/*NOTREACHED*/

	    case MACH_RCV_IN_PROGRESS:
	    case MACH_RCV_IN_PROGRESS_TIMED:
#if	WAKER_TRACK
		/* #687: before the rmqueue copies the park count, as below */
		if (save_wait_result != THREAD_INTERRUPTED &&
		    save_wait_result != THREAD_TIMED_OUT)
			waker_say(self);
#endif
		ipc_thread_rmqueue(&mqueue->imq_threads, self);

		switch (save_wait_result) {
		    case THREAD_INTERRUPTED:
			imq_unlock(mqueue);
			urmach_msg_receive_failed(self, object,
						  MACH_RCV_INTERRUPTED);
			/*NOTREACHED*/

		    case THREAD_TIMED_OUT:
			/*
			 * Timeout: check queue once more (a message
			 * may have arrived during the timeout window).
			 */
			{
			    ipc_kmsg_queue_t kmsgs = &mqueue->imq_messages;
			    kmsg = ipc_kmsg_queue_first(kmsgs);
			    if (kmsg != IKM_NULL) {
				ipc_kmsg_rmqueue_first_macro(kmsgs, kmsg);
				port = kmsg->ikm_dest;	/* #442 */
				seqno = port->ip_seqno++;
				goto finish_receive;
			    }
			}
			imq_unlock(mqueue);
			urmach_msg_receive_failed(self, object,
						  MACH_RCV_TIMED_OUT);
			/*NOTREACHED*/

		    case THREAD_RESTART:
		    default:
			panic("mach_msg_receive_continue: bad wait_result");
		}
		break;

	    default:
		panic("mach_msg_receive_continue: bad ith_state");
	}

finish_receive:
	imq_unlock(mqueue);

	mr = ipc_mqueue_finish_receive(&kmsg, port, option, max_size);

	/* === Post-call from mach_msg_receive === */

	ipc_object_release(object);

	if (mr != MACH_MSG_SUCCESS) {
		if (mr == MACH_RCV_TOO_LARGE || mr == MACH_RCV_SCATTER_SMALL
		    ) {
			space = current_space();
			if (msg_receive_error(kmsg, msg, option, seqno, space, max_size)
			    == MACH_RCV_INVALID_DATA)
				mr = MACH_RCV_INVALID_DATA;
		}
		goto done;
	}

	trailer = (mach_msg_format_0_trailer_t *)
		((vm_offset_t)&kmsg->ikm_header +
		 round_msg(kmsg->ikm_header.msgh_size));
	if (option & MACH_RCV_TRAILER_MASK) {
		trailer->msgh_seqno = seqno;
		trailer->msgh_trailer_size = REQUESTED_TRAILER_SIZE(option);
	}

	space = current_space();
	map = current_map();

	SP_ROUTE(c_route_msg_continue);		/* #559 */

	if (option & MACH_RCV_NOTIFY) {
		if (notify == MACH_PORT_NULL)
			mr = MACH_RCV_INVALID_NOTIFY;
		else
			mr = ipc_kmsg_copyout(kmsg, space, map, notify,
					      self->ith_scatter_list);
	} else {
		mr = ipc_kmsg_copyout(kmsg, space, map, MACH_PORT_NULL,
				      self->ith_scatter_list);
	}

	/*
	 * #559: THE OTHER ARM, and it is the one every blocking receive takes.
	 * A receive that slept does not return through mach_msg_receive() at
	 * all -- it reappears here, with the kernel stack reset, and goes
	 * straight to user mode.  Marking only the first arm would print a zero
	 * for the copyout and the put of exactly the traps this issue is about.
	 */
	SP_MARK(SP_COPYOUT);

	if (mr != MACH_MSG_SUCCESS) {
		if ((mr &~ MACH_MSG_MASK) == MACH_RCV_BODY_ERROR
		    ) {
			if (ipc_kmsg_put(msg, kmsg,
			    kmsg->ikm_header.msgh_size +
			    trailer->msgh_trailer_size)
					== MACH_RCV_INVALID_DATA)
				mr = MACH_RCV_INVALID_DATA;
		} else {
			if (msg_receive_error(kmsg, msg, option, seqno, space, max_size)
						== MACH_RCV_INVALID_DATA)
				mr = MACH_RCV_INVALID_DATA;
		}
		goto done;
	}

	mr = ipc_kmsg_put(msg, kmsg,
		kmsg->ikm_header.msgh_size + trailer->msgh_trailer_size);

	SP_MARK(SP_PUT);		/* #559: 🔥 the receive-side copy */

done:
	slist = self->ith_scatter_list;
	slist_size = self->ith_scatter_list_size;
#if	MACH_RT
	slist_rt = ipc_object_is_rt(object);
#endif	/* MACH_RT */
	FREE_SCATTER_LIST(slist, slist_size, slist_rt);

	thread_set_syscall_return(self, mr);
	thread_exception_return();
	/*NOTREACHED*/
}


/*
 * Toggle this to compile the hotpath in/out
 * If compiled in, the run-time toggle "enable_hotpath" below
 * eases testing & debugging
 */
/*
 * #319 axis B: the mach_msg hotpath is the L4-style synchronous-RPC hand-off
 * (sender goes on the reply port's wait queue, direct switch to the receiver,
 * NO run-queue round-trip) -- the ~100x SMP RPC win (#315/#319).
 *
 * It is now enabled on SMP too.  The previous SMP race (a receiver woken by a
 * concurrent timeout/abort between the mqueue dequeue and the post-commit
 * thread_lock) is closed by the pre-commit TH_WAIT check + claim under
 * thread_lock right before the commit point (see "SMP-safe hand-off" below).
 * MACH_RT is still excluded: the hotpath inlines scheduler internals that the
 * real-time build reworks.
 */
#if	!MACH_RT
#define ENABLE_HOTPATH 1
#else	/* !MACH_RT */
#define ENABLE_HOTPATH 0
#endif	/* !MACH_RT */

#if	NCPUS > 1
extern int	sched_rpc_handoff;	/* #356 hand-off on block (sched_prim.c) */
#endif

#if	ENABLE_HOTPATH
/*
 * These counters allow tracing of hotpath behavior under test loads.
 * A couple key counters are unconditional (see below).
 */
#define	HOTPATH_DEBUG	0	/* Toggle to include lots of counters	*/
#if	HOTPATH_DEBUG
#define HOT(expr)	expr

unsigned int c_mmot_FIRST = 0;			/* Unused First Counter	*/
unsigned int c_mmot_combined_S_R = 0;		/* hotpath candidates	*/
unsigned int c_mach_msg_trap_switch_fast = 0;	/* hotpath successes	*/
unsigned int c_mmot_ikm_cache_miss = 0;		/* Reasons to Fall Off:	*/
unsigned int c_mmot_kernel_send = 0;		/*    kernel server	*/
unsigned int c_mmot_cold_000 = 0;		/*    see below ...	*/
unsigned int c_mmot_smallsendsize = 0;
unsigned int c_mmot_oddsendsize = 0;
unsigned int c_mmot_bigsendsize = 0;
unsigned int c_mmot_copyinmsg_fail = 0;
unsigned int c_mmot_g_slow_copyin3 = 0;
unsigned int c_mmot_cold_006 = 0;
unsigned int c_mmot_cold_007 = 0;
unsigned int c_mmot_cold_008 = 0;
unsigned int c_mmot_cold_009 = 0;
unsigned int c_mmot_cold_010 = 0;
unsigned int c_mmot_cold_012 = 0;
unsigned int c_mmot_cold_013 = 0;
unsigned int c_mmot_cold_014 = 0;
unsigned int c_mmot_cold_016 = 0;
unsigned int c_mmot_cold_018 = 0;
unsigned int c_mmot_cold_019 = 0;
unsigned int c_mmot_cold_020 = 0;
unsigned int c_mmot_cold_021 = 0;
unsigned int c_mmot_cold_022 = 0;
unsigned int c_mmot_cold_023 = 0;
unsigned int c_mmot_cold_024 = 0;
unsigned int c_mmot_cold_025 = 0;
unsigned int c_mmot_cold_026 = 0;
unsigned int c_mmot_cold_027 = 0;
unsigned int c_mmot_hot_fSR_ok = 0;
unsigned int c_mmot_cold_029 = 0;
unsigned int c_mmot_cold_030 = 0;
unsigned int c_mmot_cold_031 = 0;
unsigned int c_mmot_cold_032 = 0;
unsigned int c_mmot_cold_033 = 0;
unsigned int c_mmot_bad_rcvr = 0;
unsigned int c_mmot_rcvr_swapped = 0;
unsigned int c_mmot_rcvr_locked = 0;
unsigned int c_mmot_rcvr_tswapped = 0;
unsigned int c_mmot_rcvr_freed = 0;
unsigned int c_mmot_g_slow_copyout6 = 0;
unsigned int c_mmot_g_slow_copyout5 = 0;
unsigned int c_mmot_cold_037 = 0;
unsigned int c_mmot_cold_038 = 0;
unsigned int c_mmot_cold_039 = 0;
unsigned int c_mmot_g_slow_copyout4 = 0;
unsigned int c_mmot_g_slow_copyout3 = 0;
unsigned int c_mmot_hot_ok1 = 0;
unsigned int c_mmot_hot_ok2 = 0;
unsigned int c_mmot_hot_ok3 = 0;
unsigned int c_mmot_g_slow_copyout1 = 0;
unsigned int c_mmot_g_slow_copyout2 = 0;
unsigned int c_mmot_getback_fast_copyin = 0;
unsigned int c_mmot_cold_048 = 0;
unsigned int c_mmot_getback_FastSR = 0;
unsigned int c_mmot_cold_050 = 0;
unsigned int c_mmot_cold_051 = 0;
unsigned int c_mmot_cold_052 = 0;
unsigned int c_mmot_cold_053 = 0;
unsigned int c_mmot_fastkernelreply = 0;
unsigned int c_mmot_cold_055 = 0;
unsigned int c_mmot_getback_fast_put = 0;
unsigned int c_mmot_LAST = 0;			/* End Marker - Unused */

void db_mmot_zero_counters(void);		/* forward; */
void db_mmot_show_counters(void);		/* forward; */

void			/* Call from the debugger to clear all counters	*/
db_mmot_zero_counters(void)
{
	register unsigned int *ip = &c_mmot_FIRST;
	while (ip <= &c_mmot_LAST)
		*ip++ = 0;
}

void			/* Call from the debugger to show all counters */
db_mmot_show_counters(void)
{
#define	xx(str)	printf("%s: %d\n", # str, str);

	xx(c_mmot_combined_S_R);
	xx(c_mach_msg_trap_switch_fast);
	xx(c_mmot_ikm_cache_miss);	
	xx(c_mmot_kernel_send);
	xx(c_mmot_cold_000);
	xx(c_mmot_smallsendsize);
	xx(c_mmot_oddsendsize);
	xx(c_mmot_bigsendsize);
	xx(c_mmot_copyinmsg_fail);
	xx(c_mmot_g_slow_copyin3);
	xx(c_mmot_cold_006);
	xx(c_mmot_cold_007);
	xx(c_mmot_cold_008);
	xx(c_mmot_cold_009);
	xx(c_mmot_cold_010);
	xx(c_mmot_cold_012);
	xx(c_mmot_cold_013);
	xx(c_mmot_cold_014);
	xx(c_mmot_cold_016);
	xx(c_mmot_cold_018);
	xx(c_mmot_cold_019);
	xx(c_mmot_cold_020);
	xx(c_mmot_cold_021);
	xx(c_mmot_cold_022);
	xx(c_mmot_cold_023);
	xx(c_mmot_cold_024);
	xx(c_mmot_cold_025);
	xx(c_mmot_cold_026);
	xx(c_mmot_cold_027);
	xx(c_mmot_hot_fSR_ok);
	xx(c_mmot_cold_029);
	xx(c_mmot_cold_030);
	xx(c_mmot_cold_031);
	xx(c_mmot_cold_032);
	xx(c_mmot_cold_033);
	xx(c_mmot_bad_rcvr);
	xx(c_mmot_rcvr_swapped);
	xx(c_mmot_rcvr_locked);
	xx(c_mmot_rcvr_tswapped);
	xx(c_mmot_rcvr_freed);
	xx(c_mmot_g_slow_copyout6);
	xx(c_mmot_g_slow_copyout5);
	xx(c_mmot_cold_037);
	xx(c_mmot_cold_038);
	xx(c_mmot_cold_039);
	xx(c_mmot_g_slow_copyout4);
	xx(c_mmot_g_slow_copyout3);
	xx(c_mmot_g_slow_copyout1);
	xx(c_mmot_hot_ok3);
	xx(c_mmot_hot_ok2);
	xx(c_mmot_hot_ok1);
	xx(c_mmot_g_slow_copyout2);
	xx(c_mmot_getback_fast_copyin);
	xx(c_mmot_cold_048);
	xx(c_mmot_getback_FastSR);
	xx(c_mmot_cold_050);
	xx(c_mmot_cold_051);
	xx(c_mmot_cold_052);
	xx(c_mmot_cold_053);
	xx(c_mmot_fastkernelreply);
	xx(c_mmot_cold_055);
	xx(c_mmot_getback_fast_put);

#undef	xx
}

#else	/* !HOTPATH_DEBUG */

/*
 * Duplicate just these few so we can always do a quick sanity check
 */
unsigned int c_mmot_combined_S_R = 0;		/* hotpath candidates	*/
unsigned int c_mach_msg_trap_switch_fast = 0;	/* hotpath successes	*/
unsigned int c_mmot_kernel_send = 0;		/* kernel server calls	*/
#define HOT(expr)				/* no optional counters	*/

#endif	/* !HOTPATH_DEBUG */

boolean_t enable_hotpath = TRUE;	/* Patchable, just in case ...	*/
#endif	/* HOTPATH_ENABLE */

/*
 *	Routine:	urmach_msg_rights_hold
 *	Purpose:
 *		#868: asks of a name->port mapping read with nothing locked,
 *		with both ports locked, whether it is still true.  Rights
 *		leave a space by more routes than the ones that move
 *		is_generation.  That rule, that every remover must remember
 *		the bump, was broken twice, and a freed port's memory can hold
 *		a new port that is active, so neither the generation nor
 *		ip_active says anything about the name.  This needs nothing
 *		from any other file.
 *
 *		A receive right is written in the port, and the port is
 *		locked.  A send right is written nowhere in the port, so the
 *		entry is read, as urmach_msg_lockfree_resolve() reads it.  A
 *		live port's send right is dropped with the port locked, so with
 *		this port locked and active an entry seen here means the right
 *		is still counted in it.  A dead port's right is dropped without
 *		the lock, but only once its entry is cleared (ipc_right_check(),
 *		#940), and the caller has given up on a dead port already.
 *
 *		`gen' is a generation read before the mapping was: it is a
 *		filter, and one that is no longer current is a miss.  is_seq
 *		because the table can move, and is_active because the table is
 *		freed with the space: on TSO, what was read came from the live
 *		table if is_active is still set after it (#688).
 *	Conditions:
 *		Both ports locked.
 *	Returns:
 *		TRUE		The mapping holds at this moment.
 *		FALSE		It does not, or that cannot be told here.
 */
static boolean_t
urmach_msg_rights_hold(
	ipc_space_t	space,
	natural_t	gen,
	mach_port_t	reply_name,
	ipc_port_t	reply_port,
	mach_port_t	dest_name,
	ipc_port_t	dest_port)
{
	natural_t	seq0 = space->is_seq;
	ipc_entry_t	de;

	if (!ip_active(reply_port) ||
	    reply_port->ip_receiver_name != reply_name ||
	    reply_port->ip_receiver != space)
		return FALSE;

	urmach_rcu_barrier();

	de = ipc_entry_lookup_lockfree(space, dest_name);
	if (de == IE_NULL || !(de->ie_bits & MACH_PORT_TYPE_SEND) ||
	    (ipc_port_t) de->ie_object != dest_port)
		return FALSE;

	urmach_rcu_barrier();
	return space->is_generation == gen && space->is_seq == seq0 &&
	       space->is_active;
}

/*
 *	Routine:	urmach_msg_lockfree_resolve
 *	Purpose:
 *		#331 step 2 part 3b: resolve the RPC copyin's reply_name (a
 *		receive right) and dest_name (a send right) to their ports
 *		WITHOUT taking the space lock.  On success returns TRUE with
 *		*reply_portp / *dest_portp set and BOTH ports ip_lock'd, active,
 *		and validated; on failure returns FALSE with no locks held and
 *		the caller falls back to the locked lookup.
 *	Conditions:
 *		Nothing locked.  Handles both dense and sparse (radix) names via
 *		ipc_entry_lookup_lockfree; a missing/wrong-typed name returns
 *		FALSE so the locked path handles it.
 *	Why it is safe without the lock:
 *		ipc_entry_lookup_lockfree reads the entry from type-stable storage
 *		under the per-space seqlock (no fault, table-consistent).  What
 *		that gives is only a guess: right after it is read the entry may
 *		be cleared and the port's last reference dropped.  So the resolve
 *		is an RCU read section, and a port's memory goes back to its zone
 *		only after a grace period (io_free(), #940).  An entry's reference
 *		that can be the port's last, a dead port's, goes only once the
 *		entry is cleared (ipc_right_check(), ipc_right_destroy()), and a
 *		dead space is asked about first, since ipc_right_clean()
 *		leaves its entries naming their ports: so the grace period of a
 *		port read here began after the read, and until the section ends
 *		the port is the port it was, live or dead, never one handed out
 *		again.  A port dies before its last reference goes, so
 *		ip_active() tells a live one, and with both ports locked
 *		urmach_msg_rights_hold() asks whether the mapping is still true.
 *		So it never misdelivers: it confirms name->port at a valid
 *		linearization point or gives up.  On success the ports stay
 *		locked past the section, which is safe: the entry's right is
 *		counted in the destination, and dropping it takes the port's lock.
 *
 *		#940: as merged in #331 the resolve held no read section and
 *		locked the destination outright, and ports were freed at once.
 *		The zone wrote its free pointer over io_bits, which on x86-64 made
 *		a freed port read as active, so a port ipc_right_check() had just
 *		freed passed the check and act_test [54]'s request was queued on
 *		freed memory, its reply never to come.  The grace period alone
 *		did not close it: ipc_right_check() dropped the reference before
 *		it cleared the entry, and preempted in between, its processor
 *		counted as quiescent while the entry still named the port.
 */
static boolean_t	urmach_msg_lockfree_resolve_in_section(
				ipc_space_t, mach_port_t, mach_port_t,
				ipc_port_t *, ipc_port_t *);

static boolean_t
urmach_msg_lockfree_resolve(
	ipc_space_t	space,
	mach_port_t	reply_name,
	mach_port_t	dest_name,
	ipc_port_t	*reply_portp,
	ipc_port_t	*dest_portp)
{
	boolean_t	resolved;

	urmach_rcu_read_lock();
	resolved = urmach_msg_lockfree_resolve_in_section(space, reply_name,
							  dest_name,
							  reply_portp,
							  dest_portp);
	urmach_rcu_read_unlock();
	return resolved;
}

/*
 * How many times the resolve tries the destination's lock.  A read section
 * may not block, and a port's mutex sleeps when it is held, so a destination
 * that stays held is left to the locked lookup.
 */
#define	URMACH_RESOLVE_LOCK_TRIES	64

/* The resolve's body, inside its read section. */
static boolean_t
urmach_msg_lockfree_resolve_in_section(
	ipc_space_t	space,
	mach_port_t	reply_name,
	mach_port_t	dest_name,
	ipc_port_t	*reply_portp,
	ipc_port_t	*dest_portp)
{
	natural_t	gen0 = space->is_generation;
	ipc_entry_t	re, de;
	ipc_port_t	rp, dp;
	int		tries;

	urmach_rcu_barrier();

	/*
	 * #940: a dead space names nothing.  ipc_space_destroy() clears
	 * is_active and then ipc_right_clean() drops each entry's reference
	 * with the entry still naming its port, so a port read from a dead
	 * space's table may have gone back to its zone.  Asked inside the
	 * section, before any port is touched: a grace period can end while
	 * this section runs only if this processor reported quiescent for it
	 * before the section began, so it began before the section -- and
	 * after the release it waits on, which came after is_active was
	 * cleared.  A section that can outlive it reads is_active cleared.
	 */
	if (!space->is_active)
		return FALSE;

	re = ipc_entry_lookup_lockfree(space, reply_name);
	if (re == IE_NULL || !(re->ie_bits & MACH_PORT_TYPE_RECEIVE))
		return FALSE;
	rp = (ipc_port_t) re->ie_object;

	de = ipc_entry_lookup_lockfree(space, dest_name);
	if (de == IE_NULL || !(de->ie_bits & MACH_PORT_TYPE_SEND))
		return FALSE;
	dp = (ipc_port_t) de->ie_object;

	if (rp == IP_NULL || dp == IP_NULL)
		return FALSE;

	for (tries = 1; !ip_lock_try(dp); tries++)
		if (tries == URMACH_RESOLVE_LOCK_TRIES)
			return FALSE;
	if (!ip_active(dp) || !ip_lock_try(rp)) {
		ip_unlock(dp);
		return FALSE;
	}

	/*
	 * Asked again now that both ports are locked, and with them whether
	 * the space is still alive (#688).
	 */
	urmach_rcu_barrier();
	if (!urmach_msg_rights_hold(space, gen0, reply_name, rp, dest_name,
				    dp)) {
		ip_unlock(rp);
		ip_unlock(dp);
		return FALSE;
	}

	*reply_portp = rp;
	*dest_portp = dp;
	return TRUE;
}

/*
 *	Routine:	urmach_msg [mach trap]
 *	Purpose:
 *		The same as mach_msg_overwrite_trap, for the callers that use
 *		none of its last three arguments — which is every ordinary
 *		mach_msg() in the system (#469).
 *
 *		`rcv_msg' and `rcv_limit' are the scatter list; `notify' is
 *		read only when the notify options are set.  A caller that
 *		wants none of them passes three constants across the boundary
 *		on every message, and on both targets those three are the
 *		difference between arguments that fit in registers and
 *		arguments that have to go through memory.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		Whatever mach_msg_overwrite_trap returns.
 *
 *	⚠️ AN ENTRY, NOT AN IMPLEMENTATION, and that distinction is the whole
 *	design.  The body below is some seventeen hundred lines with a fast
 *	path, continuations and interruption handling; a second copy of it
 *	would be a second place for the option handling to drift.  Whatever
 *	the reason was for fusing mach_msg_trap into the overwrite form —
 *	nothing in the source records one — keeping a single implementation
 *	is the part worth preserving, and it costs nothing to preserve.
 *
 *	⚠️ The continuation path does not return through here, and does not
 *	need to: a blocking receive leaves through thread_syscall_return(),
 *	which goes to user mode directly.  This frame is simply never
 *	unwound in that case, exactly as the caller's would not have been.
 */

mach_msg_return_t
urmach_msg(
	mach_msg_header_t	*msg,
	mach_msg_option_t	option,
	mach_msg_size_t		send_size,
	mach_msg_size_t		rcv_size,
	mach_port_t		rcv_name,
	mach_msg_timeout_t	timeout)
{
	mach_msg_return_t	mr;

	/*
	 * #411/#392: the entry phase closes here, at the first instruction of
	 * the trap that could close it.  Everything before it is the fixed
	 * floor -- the stub, the frame, the dispatch -- which is the thing the
	 * two copies have to be weighed against.
	 */
	SP_ENTER(33);		/* urmach_msg, kern/syscall_sw.c */

	mr = mach_msg_overwrite_trap(msg, option, send_size, rcv_size,
				     rcv_name, timeout,
				     MACH_PORT_NULL, MACH_MSG_NULL, 0);

	/*
	 * ⚠️ NOT reached by a blocking receive, which leaves through the
	 * continuation and never unwinds this frame -- the comment above says
	 * so, and it is the reason thread_set_syscall_return() closes the
	 * sample too.  Anything that still escapes both is counted as dropped
	 * and printed, so the instrument reports its own coverage rather than
	 * quietly describing a subset.
	 */
	SP_LEAVE();
	return mr;
}

/*
 *	Routine:	mach_msg_overwrite_trap [mach trap]
 *	Purpose:
 *		Possibly send a message; possibly receive a message.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		All of mach_msg_send and mach_msg_receive error codes.
 */

static mach_msg_return_t
urmach_msg_overwrite_trap_call(
	mach_msg_header_t	*msg,
	mach_msg_option_t	option,
	mach_msg_size_t		send_size,
	mach_msg_size_t		rcv_size,
	mach_port_t		rcv_name,
	mach_msg_timeout_t	timeout,
	mach_port_t		notify,
	mach_msg_header_t	*rcv_msg,
        mach_msg_size_t		scatter_list_size)
{
	register mach_msg_header_t *hdr;
	mach_msg_return_t  mr = MACH_MSG_SUCCESS;
	/*
	 * mask out some of the options before entering the hot path -- #777's
	 * MACH_SEND_HANDOFF too: a combined send-and-receive decides its own
	 * hand-off below, and the bit must not send it off the hot path.
	 */
	mach_msg_option_t  masked_option =
		option & ~(MACH_SEND_TRAILER|MACH_RCV_TRAILER_MASK|
			   MACH_SEND_HANDOFF);

	/*
	 * 🔴 #842: the trailer a receive asks for, checked before anything is
	 * sent or received.  Its elements are four bits of the option and
	 * index a table of three sizes, one per trailer this kernel knows;
	 * past it they read whatever followed the table and used it as the
	 * trailer's size, where a receive measures its buffer and copies the
	 * message out.  And format 0 is the only one there is.  Every receive
	 * from user space comes through here: urmach_msg() calls this trap.
	 */
	if ((option & MACH_RCV_MSG) &&
	    ((option & MACH_RCV_TRAILER_TYPE(0xf))
		!= MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) ||
	     GET_RCV_ELEMENTS(option) > MACH_RCV_TRAILER_SENDER))
		return MACH_RCV_INVALID_TRAILER;

#if	ENABLE_HOTPATH
	/* BEGINNING OF HOT PATH */
	if (masked_option == (MACH_SEND_MSG|MACH_RCV_MSG) && enable_hotpath) {
		register ipc_thread_t self = current_thread();
		register mach_msg_format_0_trailer_t *trailer;

		ipc_space_t space = current_act()->task->itk_space;
		ipc_kmsg_t kmsg;
		register ipc_port_t dest_port;
		ipc_object_t rcv_object;
		register ipc_mqueue_t rcv_mqueue;
		mach_msg_size_t reply_size;
		ipc_kmsg_t rcv_kmsg;
#if	NCPUS > 1
		mach_port_t reply_name;	/* #777: set at fast_copyin, by name */
#endif	/* NCPUS > 1 */

		c_mmot_combined_S_R++;
		self->ith_scatter_list = MACH_MSG_BODY_NULL;

#if	NCPUS > 1
		/*
		 * #777: an earlier call's promise, broken: see mach_msg_send().
		 * This path's switch below goes to its own receiver, and past
		 * thread_invoke(), which is what would have seen the wakee left
		 * behind.
		 */
		if (self->handoff_wakee != THREAD_NULL)
			(void) thread_handoff_undo(SCHED_HANDOFF_UNDO_RETURN);
#endif	/* NCPUS > 1 */

		/*
		 *	This case is divided into ten sections, each
		 *	with a label.  There are five optimized
		 *	sections and six unoptimized sections, which
		 *	do the same thing but handle all possible
		 *	cases and are slower.
		 *
		 *	The five sections for an RPC are
		 *	    1) Get request message into a buffer.
		 *		(fast_get or slow_get)
		 *	    2) Copyin request message and rcv_name.
		 *		(fast_copyin or slow_copyin)
		 *	    3) Enqueue request and dequeue reply.
		 *		(fast_send_receive or
		 *		 slow_send and slow_receive)
		 *	    4) Copyout reply message.
		 *		(fast_copyout or slow_copyout)
		 *	    5) Put reply message to user's buffer.
		 *		(fast_put or slow_put)
		 *
		 *	Keep the locking hierarchy firmly in mind.
		 *	(First spaces, then ports, then port sets,
		 *	then message queues.)  Only a non-blocking
		 *	attempt can be made to acquire locks out of
		 *	order, or acquire two locks on the same level.
		 *	Acquiring two locks on the same level will
		 *	fail if the objects are really the same,
		 *	unless simple locking is disabled.  This is OK,
		 *	because then the extra unlock does nothing.
		 *
		 *	There are two major reasons these RPCs can't use
		 *	ipc_thread_switch, and use slow_send/slow_receive:
		 *		1) Kernel RPCs.
		 *		2) Servers fall behind clients, so
		 *		client doesn't find a blocked server thread and
		 *		server finds waiting messages and can't block.
		 */

		/*
		 *	optimized ipc_kmsg_get
		 *
		 *	No locks, references, or messages held.
		 *	We must clear ikm_cache before copyinmsg.
		 */

		if ((send_size < sizeof(mach_msg_header_t)) ||
		    (send_size & 3) ||
		    (send_size > (IKM_SAVED_MSG_SIZE - MAX_TRAILER_SIZE)) ||
		    !ikm_cache_get(&kmsg)) {
#if	HOTPATH_DEBUG
			if (send_size < sizeof(mach_msg_header_t)) {
			    HOT(c_mmot_smallsendsize++);
			} else if (send_size & 3) {
			    HOT(c_mmot_oddsendsize++);
			} else if (send_size >
				(IKM_SAVED_MSG_SIZE - MAX_TRAILER_SIZE)) {
			    HOT(c_mmot_bigsendsize++);
			} else if (!kmsg) {
			    HOT(c_mmot_ikm_cache_miss++);
			}
#endif
			goto slow_get;
		}

		ikm_check_initialized(kmsg, IKM_SAVED_KMSG_SIZE);

		hdr = &kmsg->ikm_header;

		/*
		 * #392: a buffer, without having allocated one.  The phase is
		 * the cache hit and the four tests above it, and it is a column
		 * of its own because the issue claims the mmot path "already
		 * has half the L4 win" -- the allocation avoided -- and a claim
		 * of that shape is worth a number rather than a sentence.
		 */
		SP_MARK(SP_GET);

		if (copyinmsg((char *) msg, (char *) hdr, send_size)) {
			if (kmsg->ikm_size != IKM_SAVED_KMSG_SIZE ||
			    KMSG_IS_RT(kmsg) || !ikm_cache_put(kmsg))
				ikm_free(kmsg);
			HOT(c_mmot_copyinmsg_fail++);
			goto slow_get;
		}

		hdr->msgh_size = send_size;

		/* naturally align the message before tacking on the trailer */
		trailer = (mach_msg_format_0_trailer_t *) ((vm_offset_t) hdr +
                                                  send_size);
		bcopy(  (char *)&trailer_template,
			(char *)trailer,
			sizeof(trailer_template));
		/* #747: the template says the kernel; the sender is this task. */
		trailer->msgh_sender = current_task()->sec_token;

		/*
		 * 🔥 #392: THE SEND-SIDE COPY, and half of the ceiling on what
		 * register-IPC (#391) could ever reclaim.  The trailer template
		 * is in here with it deliberately -- it is copied for the same
		 * reason and would go away with it.
		 */
		SP_MARK(SP_COPYIN);

	    fast_copyin:
		/*
		 *	optimized ipc_kmsg_copyin/ipc_mqueue_copyin
		 *
		 *	We have the request message data in kmsg.
		 *	Must still do copyin, send, receive, etc.
		 *
		 *	If the message isn't simple, we can't combine
		 *	ipc_kmsg_copyin_header and ipc_mqueue_copyin,
		 *	because copyin of the message body might
		 *	affect rcv_name.
		 */

#if	NCPUS > 1
		/*
		 * #777: the reply port by name, while it still is one -- every
		 * way in arrives here before the copyin, and slow_send asks it
		 * whether the receive after the send will block.
		 */
		reply_name = hdr->msgh_local_port;
#endif	/* NCPUS > 1 */

		switch (hdr->msgh_bits) {
		    case MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					MACH_MSG_TYPE_MAKE_SEND_ONCE): {
			register ipc_entry_t table;
			register ipc_entry_num_t size;
			register ipc_port_t reply_port;

			/* sending a request message */

		    {
			register mach_port_index_t index;
			register mach_port_gen_t gen;

		    {
			register mach_port_t reply_name =
				hdr->msgh_local_port;

			if (reply_name != rcv_name) {
				HOT(c_mmot_g_slow_copyin3++);
				goto slow_copyin;
			}

			/* optimized ipc_entry_lookup of reply_name */

			index = MACH_PORT_INDEX(reply_name);
			gen = MACH_PORT_GEN(reply_name);

			/*
			 * #331 step 2 part 3b: try resolving both names WITHOUT
			 * the space lock.  On success both ports are locked and
			 * validated, and the existing fast path is taken.  On
			 * failure fall through to the locked lookup below (it
			 * also covers sparse/radix names).
			 */
		    {
			ipc_port_t lf_reply, lf_dest;

			if (urmach_msg_lockfree_resolve(space, reply_name,
							hdr->msgh_remote_port,
							&lf_reply, &lf_dest)) {
				reply_port = lf_reply;
				dest_port  = lf_dest;
				goto fast_copyin_resolved;
			}
		    }

			is_read_lock(space);

			size = space->is_table_size;
			table = space->is_table;

		    {
			register ipc_entry_t entry;
			register ipc_entry_bits_t bits;

			/*
			 * #688: a dead space answers no name.  Its table is
			 * freed (see ipc_space_destroy()) and ipc_entry_lookup()
			 * asserts a live space, so neither is asked, and
			 * abort_request_copyin takes the request the slow way,
			 * where ipc_kmsg_copyin_header() refuses a dead space.
			 */
			if (space->is_active && index < size) {
				entry = &table[index];
				bits = entry->ie_bits;
				if (IE_BITS_GEN(bits) != gen ||
				    (bits & IE_BITS_COLLISION)) {
					entry = IE_NULL;
				}
			} else {
				entry = IE_NULL;
			}
			if (entry == IE_NULL) {
				if (space->is_active)
					entry = ipc_entry_lookup(space, reply_name);
				if (entry == IE_NULL) {
					HOT(c_mmot_cold_006++);
					goto abort_request_copyin;
				}
				bits = entry->ie_bits;
			}

			/* check type bit */

			if (! (bits & MACH_PORT_TYPE_RECEIVE)) {
				HOT(c_mmot_cold_007++);
				goto abort_request_copyin;
			}

			reply_port = (ipc_port_t) entry->ie_object;
			assert(reply_port != IP_NULL);
		    }
		    }
		    }

			/* optimized ipc_entry_lookup of dest_name */

		    {
			register mach_port_index_t index;
			register mach_port_gen_t gen;

		    {
			register mach_port_t dest_name =
				hdr->msgh_remote_port;

			index = MACH_PORT_INDEX(dest_name);
			gen = MACH_PORT_GEN(dest_name);

		    {
			register ipc_entry_t entry;
			register ipc_entry_bits_t bits;

			if (index < size) {
				entry = &table[index];
				bits = entry->ie_bits;
				if (IE_BITS_GEN(bits) != gen ||
				    (bits & IE_BITS_COLLISION)) {
					entry = IE_NULL;
				}
			} else {
				entry = IE_NULL;
			}
			if (entry == IE_NULL) {
				entry = ipc_entry_lookup(space, dest_name);
				if (entry == IE_NULL) {
					HOT(c_mmot_cold_008++);
					goto abort_request_copyin;
				}
				bits = entry->ie_bits;
			}

			/* check type bit */

			if (! (bits & MACH_PORT_TYPE_SEND)) {
				HOT(c_mmot_cold_009++);
				goto abort_request_copyin;
			}

			assert(IE_BITS_UREFS(bits) > 0);

			dest_port = (ipc_port_t) entry->ie_object;
			assert(dest_port != IP_NULL);
		    }
		    }
		    }

			/*
			 *	To do an atomic copyin, need simultaneous
			 *	locks on both ports and the space.  If
			 *	dest_port == reply_port, and simple locking is
			 *	enabled, then we will abort.  Otherwise it's
			 *	OK to unlock twice.
			 */

			ip_lock(dest_port);
			if (!ip_active(dest_port) ||
			    !ip_lock_try(reply_port)) {
				ip_unlock(dest_port);
				HOT(c_mmot_cold_010++);
				goto abort_request_copyin;
			}
			is_read_unlock(space);

		    fast_copyin_resolved:
			/*
			 * #392: two names turned into two locked ports, by
			 * whichever of the two routes got there -- the
			 * lock-free resolve (#331), or the table under the
			 * space lock.  One column for both, because what the
			 * issue asks is what resolution COSTS, and a breakdown
			 * by route would need the routes counted to be read at
			 * all.
			 */
			SP_MARK(SP_RESOLVE);

			assert(dest_port->ip_srights > 0);
			dest_port->ip_srights++;
			ip_reference(dest_port);

			assert(ip_active(reply_port));
			assert(reply_port->ip_receiver_name ==
			       hdr->msgh_local_port);
			assert(reply_port->ip_receiver == space);

			reply_port->ip_sorights++;
			ip_reference(reply_port);

			hdr->msgh_bits =
				MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND,
					       MACH_MSG_TYPE_PORT_SEND_ONCE);
			/* #442: hdr is &kmsg->ikm_header; keep both in step. */
			ikm_set_dest(kmsg, dest_port);
			ikm_set_reply(kmsg, reply_port);

			/* make sure we can queue to the destination */

			if (dest_port->ip_receiver == ipc_space_kernel) {
				/*
				 * The kernel server has a reference to
				 * the reply port, which it hands back
				 * to us in the reply message.  We do
				 * not need to keep another reference to
				 * it.
				 */
				ip_unlock(reply_port);

				assert(ip_active(dest_port));
				ip_unlock(dest_port);
				goto kernel_send;
			}


			if (dest_port->ip_msgcount >= dest_port->ip_qlimit) {
				HOT(c_mmot_cold_013++);
				goto abort_request_send_receive;
			}

			/* optimized ipc_mqueue_copyin */

			if (reply_port->ip_pset != IPS_NULL) {
				HOT(c_mmot_cold_014++);
				goto abort_request_send_receive;
			}

			rcv_object = (ipc_object_t) reply_port;
			io_reference(rcv_object);
			rcv_mqueue = &reply_port->ip_messages;
			imq_lock(rcv_mqueue);
			io_unlock(rcv_object);
			HOT(c_mmot_hot_fSR_ok++);
			goto fast_send_receive;

		    abort_request_copyin:
			is_read_unlock(space);
			goto slow_copyin;

		    abort_request_send_receive:
			ip_unlock(dest_port);
			ip_unlock(reply_port);
			goto slow_send;
		    }

		    case MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0): {
			register ipc_entry_num_t size;
			register ipc_entry_t table;

			/* sending a reply message */

		    {
			register mach_port_t reply_name =
				hdr->msgh_local_port;

			if (reply_name != MACH_PORT_NULL) {
				HOT(c_mmot_cold_018++);
				goto slow_copyin;
			}
		    }

			is_write_lock(space);

			/* optimized ipc_entry_lookup */

			size = space->is_table_size;
			table = space->is_table;

		    {
			register ipc_entry_t entry;
			register mach_port_gen_t gen;
			register mach_port_index_t index;

		    {
			register mach_port_t dest_name =
				hdr->msgh_remote_port;

			index = MACH_PORT_INDEX(dest_name);
			gen = MACH_PORT_GEN(dest_name);
		    }

			/*
			 * #688: and a dead space answers no name, its table
			 * freed (see ipc_space_destroy()).
			 */
			if (!space->is_active || index >= size) {
				HOT(c_mmot_cold_019++);
				goto abort_reply_dest_copyin;
			}

			entry = &table[index];

			/* check generation, collision bit, and type bit */

			if ((entry->ie_bits & (IE_BITS_GEN_MASK|
					       IE_BITS_COLLISION|
					       MACH_PORT_TYPE_SEND_ONCE)) !=
			    (gen | MACH_PORT_TYPE_SEND_ONCE)) {
				HOT(c_mmot_cold_020++);
				goto abort_reply_dest_copyin;
			}

			/* optimized ipc_right_copyin */

			assert(IE_BITS_TYPE(entry->ie_bits) ==
						MACH_PORT_TYPE_SEND_ONCE);
			assert(IE_BITS_UREFS(entry->ie_bits) == 1);

			if (entry->ie_request != 0) {
				HOT(c_mmot_cold_021++);
				goto abort_reply_dest_copyin;
			}

			dest_port = (ipc_port_t) entry->ie_object;
			assert(dest_port != IP_NULL);

			ip_lock(dest_port);
			if (!ip_active(dest_port)) {
				ip_unlock(dest_port);
				HOT(c_mmot_cold_022++);
				goto abort_reply_dest_copyin;
			}

			assert(dest_port->ip_sorights > 0);

			/* optimized ipc_entry_dealloc */

			entry->ie_next = table->ie_next;
			table->ie_next = index;
			entry->ie_bits = gen;
			entry->ie_object = IO_NULL;
		    }

			hdr->msgh_bits =
				MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND_ONCE,
					       0);
			/*
			 * #442: and no reply, which the bits above already
			 * say.  The header field is null here; what was not
			 * null was the kmsg's, left by the message before.
			 */
			ikm_set_dest(kmsg, dest_port);
			ikm_set_reply(kmsg, IP_NULL);

			/* make sure we can queue to the destination */

			assert(dest_port->ip_receiver != ipc_space_kernel);

			/* optimized ipc_entry_lookup/ipc_mqueue_copyin */

		    {
			register ipc_entry_t entry;
			register ipc_entry_bits_t bits;

		    {
			register mach_port_index_t index;
			register mach_port_gen_t gen;

			index = MACH_PORT_INDEX(rcv_name);
			gen = MACH_PORT_GEN(rcv_name);

			if (index < size) {
				entry = &table[index];
				bits = entry->ie_bits;
				if (IE_BITS_GEN(bits) != gen ||
				    (bits & IE_BITS_COLLISION)) {
					entry = IE_NULL;
				}
			} else {
				entry = IE_NULL;
			}
			if (entry == IE_NULL) {
				entry = ipc_entry_lookup(space, rcv_name);
				if (entry == IE_NULL) {
					HOT(c_mmot_cold_024++);
					goto abort_reply_rcv_copyin;
				}
				bits = entry->ie_bits;
			}

		    }

			/* check type bits; looking for receive or set */

			if (bits & MACH_PORT_TYPE_PORT_SET) {
				register ipc_pset_t rcv_pset;

				rcv_pset = (ipc_pset_t) entry->ie_object;
				assert(rcv_pset != IPS_NULL);

				ips_lock(rcv_pset);
				assert(ips_active(rcv_pset));

				rcv_object = (ipc_object_t) rcv_pset;
				rcv_mqueue = &rcv_pset->ips_messages;
			} else if (bits & MACH_PORT_TYPE_RECEIVE) {
				register ipc_port_t rcv_port;

				rcv_port = (ipc_port_t) entry->ie_object;
				assert(rcv_port != IP_NULL);

				if (!ip_lock_try(rcv_port)) {
					HOT(c_mmot_cold_025++);
					goto abort_reply_rcv_copyin;
				}
				assert(ip_active(rcv_port));

				if (rcv_port->ip_pset != IPS_NULL) {
					ip_unlock(rcv_port);
					HOT(c_mmot_cold_026++);
					goto abort_reply_rcv_copyin;
				}

				rcv_object = (ipc_object_t) rcv_port;
				rcv_mqueue = &rcv_port->ip_messages;
			} else {
				HOT(c_mmot_cold_027++);
				goto abort_reply_rcv_copyin;
			}
		    }

			/*
			 * #392: the same phase boundary as the request arm's,
			 * on the arm a SERVER takes -- reply out, receive the
			 * next request.  Without it a server thread's
			 * breakdown prints a zero under `resolve' and the
			 * whole lookup under `queue', which reads as "naming
			 * is free on this side" rather than as "nobody marked
			 * it".  Both ends of an RPC walk this function and the
			 * columns have to mean the same thing on both.
			 */
			SP_MARK(SP_RESOLVE);

			is_write_unlock(space);
			io_reference(rcv_object);
			imq_lock(rcv_mqueue);
			io_unlock(rcv_object);
			HOT(c_mmot_hot_fSR_ok++);
			goto fast_send_receive;

		    abort_reply_dest_copyin:
			is_write_unlock(space);
			HOT(c_mmot_cold_029++);
			goto slow_copyin;

		    abort_reply_rcv_copyin:
			ip_unlock(dest_port);
			is_write_unlock(space);
			HOT(c_mmot_cold_030++);
			goto slow_send;
		    }

		    default:
			HOT(c_mmot_cold_031++);
			goto slow_copyin;
		}
		/*NOTREACHED*/

	    fast_send_receive:
		/*
		 * #392: the rights taken, the queue limits checked and both
		 * message queues locked.  Everything from here on is the
		 * hand-off, which has three columns of its own.
		 */
		SP_MARK(SP_QUEUE);

		/*
		 *	optimized ipc_mqueue_send/ipc_mqueue_receive
		 *
		 *	Finished get/copyin of kmsg and copyin of rcv_name.
		 *	space is unlocked, dest_port is locked,
		 *	we can queue kmsg to dest_port,
		 *	rcv_mqueue is locked, rcv_object holds a ref,
		 *	if rcv_object is a port it isn't in a port set
		 *
		 *	Note that if simple locking is turned off,
		 *	then we could have dest_mqueue == rcv_mqueue
		 *	and not abort when we try to lock dest_mqueue.
		 */

		assert(ip_active(dest_port));
		assert(dest_port->ip_receiver != ipc_space_kernel);
		assert((dest_port->ip_msgcount < dest_port->ip_qlimit) ||
		       (MACH_MSGH_BITS_REMOTE(hdr->msgh_bits) ==
						MACH_MSG_TYPE_PORT_SEND_ONCE));
		assert((hdr->msgh_bits & MACH_MSGH_BITS_CIRCULAR) == 0);

	    {
		register ipc_mqueue_t dest_mqueue;
		register ipc_thread_t receiver;
		spl_t s;
#if	THREAD_SWAPPER
		thread_act_t rcv_act;
#endif

	    {
		register ipc_pset_t dest_pset;

		dest_pset = dest_port->ip_pset;
		if (dest_pset == IPS_NULL)
			dest_mqueue = &dest_port->ip_messages;
		else
			dest_mqueue = &dest_pset->ips_messages;
	    }

		if (!imq_lock_try(dest_mqueue)) {
		    abort_send_receive:
			ip_unlock(dest_port);
			imq_unlock(rcv_mqueue);
			ipc_object_release(rcv_object);
			HOT(c_mmot_cold_032++);
			goto slow_send;
		}

		receiver = ipc_thread_queue_first(&dest_mqueue->imq_threads);
		if ((receiver == ITH_NULL) ||
		    (ipc_kmsg_queue_first(&rcv_mqueue->imq_messages)
								!= IKM_NULL)) {
			imq_unlock(dest_mqueue);
			HOT(c_mmot_cold_033++);
			goto abort_send_receive;
		}


		/*
		 * Check that the receiver can stay on the hot path.
		 */
		if (!(((receiver->at_safe_point == SAFE_EXTERNAL_RECEIVE) ||
		    (receiver->at_safe_point == SAFE_INTERNAL_RECEIVE)) &&
		    (send_size + REQUESTED_TRAILER_SIZE(receiver->ith_option)
			<= receiver->ith_msize) &&
		    ((receiver->ith_option & MACH_RCV_NOTIFY) == 0) &&
		    (receiver->ith_scatter_list == MACH_MSG_BODY_NULL))) {
			/*
			 *	The receiver can't accept the message,
			 *	or we can't switch to the receiver.
			 */

			/* Almost always at_safe_point wrongly set */
			HOT(c_mmot_bad_rcvr++);
		fall_off:
			imq_unlock(dest_mqueue);
			goto abort_send_receive;
		}

#if	THREAD_SWAPPER
		/*
		 * Receiver looks okay -- is it swapped in?
		 */
		rpc_lock(receiver);
		rcv_act = receiver->top_act;
		if (rcv_act->swap_state != TH_SW_IN &&
			rcv_act->swap_state != TH_SW_UNSWAPPABLE) {
			rpc_unlock(receiver);
			HOT(c_mmot_rcvr_swapped++);
			goto fall_off;
		}

		/*
		 * Make sure receiver stays swapped in (if we can).
		 */
		if (!act_lock_try(rcv_act)) {	/* out of order! */
			rpc_unlock(receiver);
			HOT(c_mmot_rcvr_locked++);
			goto fall_off;
		}
		
		/*
		 * Check for task swapping in progress affecting
		 * receiver.  Since rcv_act is attached to a shuttle,
		 * its swap_state is covered by shuttle's thread_lock()
		 * (sigh).
		 */
		s = splsched();
		thread_lock(receiver);
		/*
		 * Re-check swap_state now that we hold thread_lock().
		 */
		if ((rcv_act->swap_state != TH_SW_IN &&
			rcv_act->swap_state != TH_SW_UNSWAPPABLE) ||
		 	rcv_act->ast & AST_SWAPOUT) {
			thread_unlock(receiver);
			splx(s);
			act_unlock(rcv_act);
			rpc_unlock(receiver);
			HOT(c_mmot_rcvr_tswapped++);
			goto fall_off;
		}

		/*
		 * We don't need to make receiver unswappable here -- holding
		 * act_lock() of rcv_act is sufficient to prevent either thread
		 * or task swapping from changing its state (see swapout_scan(),
		 * task_swapout()).  Don't release lock till receiver's state
		 * is consistent.  Its task may then be marked for swapout,
		 * but that's life.
		 */

		thread_unlock(receiver);
		splx(s);

		rpc_unlock(receiver);
		/*
		 * NB:  act_lock(rcv_act) still held
		 */
#endif	/* THREAD_SWAPPER */

		/*
		 * #392: the receiver found and vetted, and the destination
		 * queue locked.  Everything after this is committing to the
		 * hand-off rather than deciding whether one is possible.
		 */
		SP_MARK(SP_PICK);

		/*
		 * #319 SMP-safe hand-off.  On SMP a concurrent timeout or abort
		 * can pull the receiver out of TH_WAIT using thread_lock alone
		 * (clear_wait never takes imq_lock), even while it is still queued
		 * on dest_mqueue.  Holding imq_lock(dest_mqueue) therefore does NOT
		 * freeze the receiver's scheduler state.  Verify it is still purely
		 * waiting and CLAIM it (set TH_RUN) atomically under thread_lock
		 * now, before we commit anything: a racing clear_wait then sees
		 * TH_RUN already set and no-ops its thread_setrun.  If the receiver
		 * already left TH_WAIT (timed out / aborted / running), fall off to
		 * the slow path -- exactly what the slow path does at ipc_mqueue.c.
		 *
		 * Lock order imq(dest_mqueue) -> thread(receiver) matches the
		 * THREAD_SWAPPER block above; thread_lock is dropped again right
		 * here, before any io_lock, so the simple-lock nesting is unchanged.
		 * The post-commit block below relies on this claim and no longer
		 * re-locks the receiver.
		 */
		s = splsched();
		thread_lock(receiver);
		if ((receiver->state & TH_SCHED_STATE) != TH_WAIT) {
			thread_unlock(receiver);
			splx(s);
#if	THREAD_SWAPPER
			/*
			 * #383: this bail-out runs AFTER the act_lock_try()
			 * above took the receiver's act lock, so it must
			 * release it like the swap-state recheck bail does.
			 * Losing it here leaks the receiver's act lock with
			 * the sender alive and gone: the next task_terminate
			 * of the receiver's task then sleeps forever on the
			 * orphaned mutex inside task_hold_locked() while
			 * holding the task lock, wedging proc's SIGKILL and
			 * anything else that touches the task (the kill ×
			 * exec_handoff hang).  This path is exactly the one
			 * a concurrent abort/terminate of the receiver takes
			 * (clear_wait pulls it out of TH_WAIT while it is
			 * still queued on dest_mqueue), so every kill that
			 * raced a pending hand-off left one orphan behind.
			 */
			act_unlock(rcv_act);
#endif	/* THREAD_SWAPPER */
			HOT(c_mmot_bad_rcvr++);
			goto fall_off;
		}
		receiver->state &= ~(TH_WAIT|TH_UNINT);
		receiver->state |= TH_RUN;
		receiver->at_safe_point = NOT_AT_SAFE_POINT;
		WAKER_NOTE(receiver, -1, NO_EVENT, WAKER_FROM_HOTPATH);
#if	NCPUS > 1
		mp_disable_preemption();
		receiver->last_processor = current_processor();
		mp_enable_preemption();
#endif	/* NCPUS > 1 */
		thread_unlock(receiver);
		/*
		 * #317 lost-wakeup fix (window B): do NOT splx() here.  Keep
		 * splsched() held continuously from the receiver claim above
		 * all the way through switch_context() below, so the sender
		 * cannot be involuntarily preempted mid-hand-off after it is
		 * marked TH_WAIT but before it switches to the already-claimed
		 * receiver (which would orphan that receiver).  The single
		 * matching splx(s) happens once, after the switch.
		 */

		/* At this point we are committed to do the "handoff". */
		c_mach_msg_trap_switch_fast++;

		/*
		 * #392: and this sample is a sample of THIS path, which the
		 * dump needs in order to take its median over one shape rather
		 * than over a window mixing hand-offs with traps that fell off
		 * at the first test.
		 */
		SP_HANDOFF();

		/*
		 * #392: the scheduler state change -- splsched, thread_lock on
		 * the receiver, TH_WAIT off and TH_RUN on, last_processor,
		 * thread_unlock.  The claim is what makes the hand-off safe on
		 * SMP (#319) and it is measured on its own for that reason.
		 */
		SP_MARK(SP_CLAIM);

		/*
		 *	Safe to unlock dest_port now that we are
		 *	committed to this path, because we hold
		 *	dest_mqueue locked.
		 */

		dest_port->ip_msgcount++;
		ip_unlock(dest_port);

		/*
		 *	Put sender on reply port's queue.
		 *	Also save state that the sender of
		 *	our reply message needs to determine if it
		 *	can hand off directly back to us.
		 */

		ipc_thread_enqueue_macro(&rcv_mqueue->imq_threads, self);
		self->ith_state = MACH_RCV_IN_PROGRESS;
		self->ith_msize = MACH_MSG_SIZE_MAX;

		self->ith_option = option;
		self->ith_scatter_list = MACH_MSG_BODY_NULL;
		self->ith_scatter_list_size = scatter_list_size;

		/*
		 * #317 lost-wakeup fix (window A): mark the sender TH_WAIT NOW,
		 * while we still hold imq_lock(rcv_mqueue).  A concurrent reply
		 * deliverer must take imq_lock(rcv_mqueue) to dequeue us from
		 * imq_threads, so it is guaranteed to observe TH_WAIT and route
		 * the wakeup through thread_go()/thread_dispatch() instead of
		 * no-opping on a still-TH_RUN sender and losing it.  This mirrors
		 * the slow path (ipc_mqueue_receive sets TH_WAIT under imq_lock
		 * before unlocking).  Whichever of thread_go() (deliverer) and
		 * thread_dispatch() (receiver, post-switch) runs first, the
		 * sender ends up on a run queue: see thread_go() / thread_dispatch
		 * in kern/sched_prim.c.
		 *
		 * 🔴 From here to the switch nothing may sleep (#687): a mutex
		 * taken in between, held by anyone, ends this wait with its own
		 * wakeup.  mutex_lock() panics on a thread TH_WAIT on no event.
		 */
		thread_lock(self);
#if	WAKER_TRACK
		/*
		 * #687: no wait already declared, before anything is decided.
		 * An assert_wait() neither blocked on nor cleared leaves this
		 * thread TH_WAIT on that event's hash with wait_event set:
		 * thread_go() then passes this park over (#299), and a wakeup of
		 * the old event ends it with nothing delivered -- "bad wait
		 * result 0" below, far from the wait that was left behind.
		 * waker_say() names its caller.
		 */
		if ((self->state & TH_WAIT) || self->wait_event != NO_EVENT) {
			waker_say(self);
			panic("mmot_hotpath: parking a thread that is already "
			      "waiting: state 0x%x, wait_event %p (#687)",
			      self->state, self->wait_event);
		}
#endif	/* WAKER_TRACK */
		assert(self->state & TH_RUN);
		self->at_safe_point = SAFE_EXTERNAL_RECEIVE;
		self->reason = 0;		/* inline thread_invoke */

		/*
		 * 🔴 AN ABORT MAY ALREADY BE PENDING HERE (#687).  thread_abort()
		 * sets TH_ABORT under thread_lock and interrupts a wait only if
		 * there is one, and this thread was not waiting yet.  This said
		 * assert(!(self->state & TH_ABORT)), which any task failed by
		 * aborting one of its own threads in mid-RPC.  A pending abort
		 * is answered as thread_block_reason() answers it, with a wait
		 * interrupted at once: no TH_WAIT, THREAD_INTERRUPTED.  The
		 * request still goes to the receiver claimed above; the
		 * receiver's thread_dispatch() puts this thread back on a run
		 * queue, and it comes back through the abort's locked way below.
		 */
		if (self->state & TH_ABORT)
			self->wait_result = THREAD_INTERRUPTED;
		else {
			self->state |= TH_WAIT;
			self->wait_result = -1;	/* for later assertions */
		}
		thread_unlock(self);

		imq_unlock(rcv_mqueue);

		/*
		 * #392: the sender parked -- on the reply port's queue, its
		 * receive state filled in, TH_WAIT set under the queue lock
		 * (#317 window A), the lock dropped.  The cost of going to
		 * sleep, separate from the cost of waking somebody else.
		 */
		SP_MARK(SP_PARK);

		/*
		 *	Extract receiver from dest_mqueue, and store the
		 *	kmsg and seqno where the receiver can pick it up.
		 */

		ipc_thread_rmqueue_first_macro(
			&dest_mqueue->imq_threads, receiver);
		receiver->ith_state = MACH_MSG_SUCCESS;
		receiver->ith_kmsg = kmsg;
		receiver->ith_seqno = dest_port->ip_seqno++;
		imq_unlock(dest_mqueue);

		/*
		 * 🔴 NOT HERE: THE REFERENCE ON rcv_object IS KEPT ACROSS THE
		 * WAIT (#687).  It was given back at this point, inline, under
		 * io_lock -- a mutex, taken by a thread already TH_WAIT for its
		 * reply.  Held by anyone else, the mutex put this thread to
		 * sleep inside its own park, and the mutex's wakeup ended the
		 * wait declared for the reply, with nothing delivered: "bad
		 * wait result 0 (ith_state 10004001)" below.  Nothing between
		 * the park and the switch may sleep, and mutex_lock() now says
		 * so.  The reference goes back after the wait, as the slow path
		 * gives its own back after ipc_mqueue_receive(), and it keeps
		 * the port or set alive for the imq_lock taken there.
		 */

		/*
		 * Switch directly to receiving thread, and block
		 * this thread as though it had called ipc_mqueue_receive.
		 */
		{
			extern unsigned sched_tick; /* kern/sched_prim.c */
	
			check_simple_locks();

			/*
			 * #317 fix: spl is STILL held from the receiver claim
			 * above -- do NOT splsched() again here, and do not
			 * lower it until after switch_context().  's' already
			 * holds the caller's spl from that earlier splsched().
			 */
			mp_disable_preemption();
			/* from thread_block_reason() */
			ast_off(cpu_number(),
				(AST_QUANTUM|AST_BLOCK|AST_URGENT));
			mp_enable_preemption();

			/*
			 * The receiver was already claimed (TH_RUN set,
			 * removed from TH_WAIT) under thread_lock before the
			 * commit point, so it is no longer eligible to be
			 * awakened and handed a message by anyone else.  No
			 * receiver re-lock is needed here -- doing it again
			 * would reopen the SMP race the pre-commit claim closes.
			 */
			assert( receiver != self );
#if	THREAD_SWAPPER
			act_unlock(rcv_act);
#endif	/* THREAD_SWAPPER */

			/*
			 * self (the sender) was already marked TH_WAIT under
			 * imq_lock(rcv_mqueue) above (window-A fix), or left
			 * runnable with an abort pending (#687), so there is
			 * nothing left to prepare here -- just switch.
			 *
			 * Switch to the receiver now.
			 * Inlined: thread_invoke(self, receiver, 0);
			 */
			{   thread_t old_thread;
			    mp_disable_preemption();
			    ast_context(receiver->top_act, cpu_number());
			    mp_enable_preemption();
			    timer_switch(&receiver->system_timer);
			    disable_preemption();

			    /*
			     * #392: THE THIRD WAY A THREAD LEAVES AND COMES
			     * BACK, and the reason the two in sched_prim.c are
			     * not enough.  This path calls switch_context()
			     * itself -- that is what makes it a hand-off -- so
			     * neither thread_invoke() nor thread_continue() is
			     * on the way out or on the way in.  Without these
			     * three lines the sender's whole sleep, which is
			     * the SERVER's execution time, is charged to
			     * whatever phase was open, and the one measurement
			     * this issue exists for reads as a claim phase of
			     * three hundred thousand cycles.
			     *
			     * The stamp goes into the RECEIVER's sample: it is
			     * the far side of the switch, and only the thread
			     * being switched to can close it.
			     */
			    SP_BLOCKED(self, receiver, SP_DELIVER);

			    old_thread = switch_context(self, 0, receiver);
			    assert(old_thread != self);

			    SP_BACK();		/* the sleep ends at the stamp */
			    thread_dispatch(old_thread);
			    SP_SWITCHED();	/* and the switch ends here    */
			    enable_preemption();
			}

			splx(s);

			/*
			 * #392: lowering the interrupt level is its own
			 * column.  On this target splx() can take the
			 * interrupts that arrived while the hand-off held
			 * splsched() and run the ASTs they queued, and that is
			 * not bookkeeping about a message -- folding it in with
			 * reading ith_state names the wrong thing.
			 */
			SP_MARK(SP_SPL);
		}


		/*
		 * 🔴 AFTER AN ABORT, imq_lock BEFORE ith_state (#687).
		 *
		 * A delivery that woke this thread is done with it by the time
		 * it runs: a sender's hand-off claimed it and wrote the message
		 * before switching to it (wait_result still -1), and
		 * ipc_mqueue_deliver() wrote it and then woke it, under imq_lock
		 * (THREAD_AWAKENED).  An abort ends the wait under thread_lock
		 * alone, and a reply's deliverer may by then have taken this
		 * thread off the queue and written MACH_MSG_SUCCESS without
		 * having woken it yet.  Believed here, that SUCCESS sent the
		 * thread on with the reply and into its next RPC, and the wakeup
		 * still owed ended that wait instead: "bad wait result 0
		 * (ith_state 10004001)" below.  The deliverer holds imq_lock
		 * until its wakeup is spent (#700), so taking it waits for that,
		 * and makes ith_kmsg, written after ith_state, safe to read.
		 */
		if (self->ith_state != MACH_MSG_SUCCESS ||
		    self->wait_result == THREAD_INTERRUPTED) {
			/* why did we wake up? */
			kern_return_t	save_wait_result;

			/* save wait_result in case we block trying to lock */
			save_wait_result = self->wait_result;
			imq_lock(rcv_mqueue);

			switch (self->ith_state) {
			    case MACH_MSG_SUCCESS:
				/*
				 * #387: the reply landed in the window
				 * between the unlocked ith_state check above
				 * and imq_lock -- or before that check, and
				 * the abort sent us here all the same
				 * (#687).  A concurrent abort (e.g.
				 * task_terminate of this task under the kill
				 * x fork storm) pulled us out of TH_WAIT with
				 * clear_wait -- thread_lock only, never
				 * imq_lock, as the #319 claim comment
				 * documents -- and we started running with
				 * ith_state still IN_PROGRESS; the reply
				 * deliverer, serialized only by imq_lock,
				 * then dequeued us from imq_threads and
				 * handed us ith_kmsg before we got the lock.
				 * The message is ours: consume it exactly as
				 * the slow path does (ipc_mqueue_receive
				 * re-checks SUCCESS under imq_lock).  The
				 * pending abort is delivered at the next AST.
				 */
				imq_unlock(rcv_mqueue);
				break;

			    case MACH_RCV_PORT_DIED:
			    case MACH_RCV_PORT_CHANGED:
				/* something bad happened to the port/set */

				mr = self->ith_state;
				imq_unlock(rcv_mqueue);
				ipc_object_release(rcv_object);
				return mr;

			    case MACH_RCV_IN_PROGRESS:
				/*
				 *	Awakened for other than IPC completion.
				 *	Remove ourselves from the waiting queue,
				 *	then check the wakeup cause.
				 */

#if	WAKER_TRACK
				/*
				 * #687: said before the rmqueue, which copies
				 * the park count into the count of the last
				 * time this thread was taken off a queue, and
				 * made every such line say it was taken off in
				 * the park it was found still queued in.
				 */
				if (save_wait_result != THREAD_INTERRUPTED)
					waker_say(self);
#endif
				ipc_thread_rmqueue(&rcv_mqueue->imq_threads,
									self);

				switch (save_wait_result) {
				    case THREAD_INTERRUPTED:
					/* receive was interrupted - give up */

					imq_unlock(rcv_mqueue);
					ipc_object_release(rcv_object);
					return MACH_RCV_INTERRUPTED;

				    default:
					panic("mmot_hotpath: bad wait result %x (ith_state %x)",
					      save_wait_result, self->ith_state);
				}
				break;

			    default:
#if	WAKER_TRACK
				waker_say(self);	/* #687 */
#endif
				panic("mmot_hotpath: bad ith_state %x (wait_result %x)",
				      self->ith_state, save_wait_result);
			}
		}

		/* The reference kept across the wait, given back awake (#687). */
		ipc_object_release(rcv_object);

		/*
		 * Restore state saved in sending thread's send path.
		 */
		kmsg = self->ith_kmsg;
		assert(kmsg != IKM_NULL);
		dest_port = kmsg->ikm_dest;

		ip_lock(dest_port);
		urmach_port_message_taken(dest_port);
		ip_unlock(dest_port);

		hdr = &kmsg->ikm_header;
		send_size = hdr->msgh_size;
		trailer = (mach_msg_format_0_trailer_t *) ((vm_offset_t) hdr +
			round_msg(send_size));

		if (option & MACH_RCV_TRAILER_MASK) {
			trailer->msgh_seqno = self->ith_seqno;	
			trailer->msgh_trailer_size =
					REQUESTED_TRAILER_SIZE(option);
		}
	    }

	    fast_copyout:
		/*
		 * #392: awake with a reply in hand.  The stretch that closes
		 * here is the waking-up bookkeeping -- why did we wake, the
		 * destination's message count, the trailer -- and it is
		 * separate from the copyout because it is the part that exists
		 * only because the thread slept.
		 */
		SP_MARK(SP_RESUME);

		/*
		 *	Nothing locked and no references held, except
		 *	we have kmsg with msgh_seqno filled in.  Must
		 *	still check against rcv_size and do
		 *	ipc_kmsg_copyout/ipc_kmsg_put.
		 */

		reply_size = send_size + trailer->msgh_trailer_size;
		if ((rcv_size < reply_size)
						) {
			HOT(c_mmot_g_slow_copyout6++);
			goto slow_copyout;
		}

		/* optimized ipc_kmsg_copyout/ipc_kmsg_copyout_header */

		switch (hdr->msgh_bits) {
		    case MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND,
					MACH_MSG_TYPE_PORT_SEND_ONCE): {
			ipc_port_t reply_port =
				kmsg->ikm_reply;
			mach_port_t dest_name, reply_name;
			natural_t fast_pp = 0;		/* #442 */

			/* receiving a request message */

			if (!IP_VALID(reply_port)) {
				HOT(c_mmot_g_slow_copyout5++);
				goto slow_copyout;
			}

			is_write_lock(space);

			/*
			 *	To do an atomic copyout, need simultaneous
			 *	locks on both ports and the space.  If
			 *	dest_port == reply_port, and simple locking is
			 *	enabled, then we will abort.  Otherwise it's
			 *	OK to unlock twice.
			 *
			 *	#688: and a live space, a dead one's table
			 *	freed (see ipc_space_destroy()).
			 */

			ip_lock(dest_port);
			if (!space->is_active || !ip_active(dest_port) ||
			    !ip_lock_try(reply_port)) {
				HOT(c_mmot_cold_037++);
				goto abort_request_copyout;
			}

			if (!ip_active(reply_port)) {
				ip_unlock(reply_port);
				HOT(c_mmot_cold_038++);
				goto abort_request_copyout;
			}

			assert(reply_port->ip_sorights > 0);
			ip_unlock(reply_port);

		    {
			register ipc_entry_t table;
			register ipc_entry_t entry;
			register mach_port_index_t index;

			/* optimized ipc_entry_get */

			table = space->is_table;
			index = table->ie_next;

			if (index == 0) {
				HOT(c_mmot_cold_039++);
				goto abort_request_copyout;
			}

			entry = &table[index];
			table->ie_next = entry->ie_next;
			entry->ie_request = 0;

		    {
			register mach_port_gen_t gen;

			assert((entry->ie_bits &~ IE_BITS_GEN_MASK) == 0);
			gen = IE_BITS_NEW_GEN(entry->ie_bits);

			reply_name = MACH_PORT_MAKE(index, gen);

			/* optimized ipc_right_copyout */

			entry->ie_bits = gen | (MACH_PORT_TYPE_SEND_ONCE | 1);
		    }

			assert(MACH_PORT_VALID(reply_name));
			entry->ie_object = (ipc_object_t) reply_port;
			is_write_unlock(space);
		    }

			/* optimized ipc_object_copyout_dest */

			assert(dest_port->ip_srights > 0);
			ip_release(dest_port);

			if (dest_port->ip_receiver == space)
				dest_name = dest_port->ip_receiver_name;
			else
				dest_name = MACH_PORT_NULL;

			/*
			 * Read protected payload while port is
			 * still locked and active.
			 */
			fast_pp = dest_port->ip_protected_payload;

			if ((--dest_port->ip_srights == 0) &&
			    (dest_port->ip_nsrequest != IP_NULL)) {
				ipc_port_t nsrequest;
				mach_port_mscount_t mscount;

				/* a rather rare case */

				nsrequest = dest_port->ip_nsrequest;
				mscount = dest_port->ip_mscount;
				dest_port->ip_nsrequest = IP_NULL;
				ip_unlock(dest_port);
				ipc_notify_no_senders(nsrequest, mscount);
			} else
				ip_unlock(dest_port);

			hdr->msgh_bits =
				MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND_ONCE,
					       MACH_MSG_TYPE_PORT_SEND);
			if (fast_pp != 0) {
				hdr->msgh_bits |=
					MACH_MSGH_BITS_PROTECTED_PAYLOAD;
				hdr->msgh_local_port =
					(mach_port_t) fast_pp;
			} else {
				hdr->msgh_local_port = dest_name;
			}
			hdr->msgh_remote_port = reply_name;
			HOT(c_mmot_hot_ok1++);
			goto fast_put;

		    abort_request_copyout:
			ip_unlock(dest_port);
			is_write_unlock(space);
			HOT(c_mmot_g_slow_copyout4++);
			goto slow_copyout;
		    }

		    case MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND_ONCE, 0): {
			register mach_port_t dest_name;
			natural_t fast_pp;		/* #1089 */

			/* receiving a reply message */

			ip_lock(dest_port);
			if (!ip_active(dest_port)) {
				ip_unlock(dest_port);
				HOT(c_mmot_g_slow_copyout3++);
				goto slow_copyout;
			}

			/*
			 * #1089: the payload, read while the port is locked and
			 * active, as the request's case above reads it and as
			 * ipc_kmsg_copyout_header() does.  A kernel notification is
			 * a send-once message with no reply port, so it comes this
			 * way to a server waiting in its reply-and-receive trap; it
			 * went out with the port's name, where the slow path gave
			 * the payload and mach_port_set_protected_payload promises
			 * it on every message -- and block_device_server expected
			 * the name (#713), libflipc2 the payload.
			 */
			fast_pp = dest_port->ip_protected_payload;

			/* optimized ipc_object_copyout_dest */

			assert(dest_port->ip_sorights > 0);

			if (dest_port->ip_receiver == space) {
				ip_release(dest_port);
				dest_port->ip_sorights--;
				dest_name = dest_port->ip_receiver_name;
				ip_unlock(dest_port);
			} else {
				ip_unlock(dest_port);

				ipc_notify_send_once(dest_port);
				dest_name = MACH_PORT_NULL;
			}

			hdr->msgh_bits = MACH_MSGH_BITS(0,
					       MACH_MSG_TYPE_PORT_SEND_ONCE);
			hdr->msgh_remote_port = MACH_PORT_NULL;
			if (fast_pp != 0) {
				hdr->msgh_bits |= MACH_MSGH_BITS_PROTECTED_PAYLOAD;
				hdr->msgh_local_port = (mach_port_t) fast_pp;
			} else
				hdr->msgh_local_port = dest_name;
			HOT(c_mmot_hot_ok2++);
			goto fast_put;
		    }

		    case MACH_MSGH_BITS_COMPLEX|
			 MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND_ONCE, 0): {
			register mach_port_t dest_name;
			natural_t fast_pp;		/* #1089 */

			/* receiving a complex reply message */

			ip_lock(dest_port);
			if (!ip_active(dest_port)) {
				ip_unlock(dest_port);
				HOT(c_mmot_g_slow_copyout1++);
				goto slow_copyout;
			}

			/* #1089: the payload, as in the simple reply's case. */
			fast_pp = dest_port->ip_protected_payload;

			/* optimized ipc_object_copyout_dest */

			assert(dest_port->ip_sorights > 0);

			if (dest_port->ip_receiver == space) {
				ip_release(dest_port);
				dest_port->ip_sorights--;
				dest_name = dest_port->ip_receiver_name;
				ip_unlock(dest_port);
			} else {
				ip_unlock(dest_port);

				ipc_notify_send_once(dest_port);
				dest_name = MACH_PORT_NULL;
			}

			hdr->msgh_bits =
				MACH_MSGH_BITS_COMPLEX |
				MACH_MSGH_BITS(0, MACH_MSG_TYPE_PORT_SEND_ONCE);
			hdr->msgh_remote_port = MACH_PORT_NULL;
			if (fast_pp != 0) {
				hdr->msgh_bits |= MACH_MSGH_BITS_PROTECTED_PAYLOAD;
				hdr->msgh_local_port = (mach_port_t) fast_pp;
			} else
				hdr->msgh_local_port = dest_name;

			mr = ipc_kmsg_copyout_body(kmsg, space,
						   current_map(), 
						   MACH_MSG_BODY_NULL);
			if (mr != MACH_MSG_SUCCESS) {
				if (ipc_kmsg_put(msg, kmsg, hdr->msgh_size +
					       trailer->msgh_trailer_size) == 
							MACH_RCV_INVALID_DATA)
					return MACH_RCV_INVALID_DATA;
				else
					return mr | MACH_RCV_BODY_ERROR;
			}
			HOT(c_mmot_hot_ok3++);
			goto fast_put;
		    }

		    default:
			HOT(c_mmot_g_slow_copyout2++);
			goto slow_copyout;
		}
		/*NOTREACHED*/ panic("happy birthday rwd");

	    fast_put:
		/*
		 * #392: the header translated -- the ports in the message
		 * turned into names in the receiving space, rights installed.
		 * 🔑 This is the phase register-IPC does NOT remove: a
		 * capability carried in a register is still a capability that
		 * has to be entered into a space.
		 */
		SP_MARK(SP_COPYOUT);

		/*
		 * We have the reply message data in kmsg,
		 * and the reply message size (plus trailer size)
		 * in reply_size.  Just need to copy it out to the
		 * user and free kmsg.  Must check ikm_cache after
		 * copyoutmsg.  Inlined ipc_kmsg_put() here.
		 */

		mr = MACH_MSG_SUCCESS;
		if (copyoutmsg((char *) &kmsg->ikm_header,
				(char *)(rcv_msg ? rcv_msg : msg),
				hdr->msgh_size + trailer->msgh_trailer_size))
			mr = MACH_RCV_INVALID_DATA;

		if ((kmsg->ikm_size != IKM_SAVED_KMSG_SIZE) ||
		    KMSG_IS_RT(kmsg) || !ikm_cache_put(kmsg)) {
			ikm_free(kmsg);
		}

		/*
		 * 🔥 #392: THE RECEIVE-SIDE COPY, the other half of #391's
		 * ceiling.  Returning the buffer to the cache is in the same
		 * column: it is the counterpart of SP_GET and it disappears
		 * with the copy it belongs to.
		 */
		SP_MARK(SP_PUT);

		return(mr);


		/* BEGINNING OF WARM PATH */

		/*
		 *	The slow path has a few non-register temporary
		 *	variables used only for call-by-reference.
		 */

	    {
		ipc_kmsg_t temp_kmsg;
		mach_port_seqno_t temp_seqno;
		ipc_object_t temp_rcv_object;
		ipc_mqueue_t temp_rcv_mqueue;

	    slow_get:
		/*
		 *	No locks, references, or messages held.
		 *	Still have to get the request, send it,
		 *	receive reply, etc.
		 */

		mr = ipc_kmsg_get(msg, send_size, &temp_kmsg, current_space());
		if (mr != MACH_MSG_SUCCESS) {
			return(mr);
			/*NOTREACHED*/
		}
		kmsg = temp_kmsg;
		hdr = &kmsg->ikm_header;	      
		/* naturally align the message before tacking on the trailer */
		trailer = (mach_msg_format_0_trailer_t *) ((vm_offset_t) hdr +
                                                  send_size);
		/* try to get back on optimized path */
		HOT(c_mmot_getback_fast_copyin++);
		goto fast_copyin;

	    slow_copyin:
		/*
		 *	We have the message data in kmsg, but
		 *	we still need to copyin, send it,
		 *	receive a reply, and do copyout.
		 */

		mr = ipc_kmsg_copyin(kmsg, space, current_map(),
				     MACH_PORT_NULL);
		if (mr != MACH_MSG_SUCCESS) {
			if (kmsg->ikm_size != IKM_SAVED_KMSG_SIZE ||
			    KMSG_IS_RT(kmsg) || !ikm_cache_put(kmsg))
				ikm_free(kmsg);
			return(mr);
		}

		/* try to get back on optimized path */

		if (hdr->msgh_bits & MACH_MSGH_BITS_CIRCULAR) {
			HOT(c_mmot_cold_048++);
			goto slow_send;
		}

		dest_port = kmsg->ikm_dest;
		assert(IP_VALID(dest_port));

		ip_lock(dest_port);
		if (dest_port->ip_receiver == ipc_space_kernel) {
			assert(ip_active(dest_port));
			ip_unlock(dest_port);
			goto kernel_send;
		}

		if (ip_active(dest_port) &&
		    ((dest_port->ip_msgcount < dest_port->ip_qlimit) ||
		     (MACH_MSGH_BITS_REMOTE(hdr->msgh_bits) ==
					MACH_MSG_TYPE_PORT_SEND_ONCE)))
		{
		    /*
		     *	Try an optimized ipc_mqueue_copyin.
		     *	It will work if this is a request message.
		     */

		    register ipc_port_t reply_port;

		    reply_port = kmsg->ikm_reply;
		    if (IP_VALID(reply_port)) {
			if (ip_lock_try(reply_port)) {
			    if (ip_active(reply_port) &&
				reply_port->ip_receiver == space &&
				reply_port->ip_receiver_name == rcv_name &&
				reply_port->ip_pset == IPS_NULL)
			    {
				/* Grab a reference to the reply port. */
				rcv_object = (ipc_object_t) reply_port;
				io_reference(rcv_object);
				rcv_mqueue = &reply_port->ip_messages;
				imq_lock(rcv_mqueue);
				io_unlock(rcv_object);
				HOT(c_mmot_getback_FastSR++);
				goto fast_send_receive;
			    }
			    ip_unlock(reply_port);
			}
		    }
		}

		ip_unlock(dest_port);
		HOT(c_mmot_cold_050++);
		goto slow_send;

	    kernel_send:
		/*
		 *	Special case: send message to kernel services.
		 *	The request message has been copied into the
		 *	kmsg.  Nothing is locked.
		 */

	    {
		register ipc_port_t	reply_port;
		mach_port_seqno_t	local_seqno;
#if	WAKER_TRACK
		mach_msg_id_t		request_id = kmsg->ikm_header.msgh_id;
#endif	/* WAKER_TRACK */

		/*
		 * Perform the kernel function.
		 */
		c_mmot_kernel_send++;
		kmsg = ipc_kobject_server(kmsg);
		if (kmsg == IKM_NULL) {
			/*
			 * No reply.  Take the
			 * slow receive path.
			 */
#if	WAKER_TRACK
			/*
			 * 🔴 EACH WAY TO THE SLOW RECEIVE SAYS ITSELF (#940): this
			 * one, the two below and slow_send, every way there is.
			 * A record for the walk, under the switch of the other
			 * records of IPC waits.
			 */
			self->ith_slow_why = "the kernel server made no reply";
			self->ith_slow_id = request_id;
#endif	/* WAKER_TRACK */
			HOT(c_mmot_cold_051++);
			goto slow_get_rcv_port;
		}

		/*
		 * Check that:
		 *	the reply port is alive
		 *	we hold the receive right
		 *	the name has not changed.
		 *	the port is not in a set
		 * If any of these are not true,
		 * we cannot directly receive the reply
		 * message.
		 */
		hdr = &kmsg->ikm_header;
		send_size = hdr->msgh_size;
		trailer = (mach_msg_format_0_trailer_t *) ((vm_offset_t) hdr +
			round_msg(send_size));

		/*
		 * Initialize the trailer for the kernel reply.
		 * ipc_kobject_server does NOT attach a trailer to
		 * its reply kmsg, so we must do it here before
		 * fast_copyout/slow_copyout reads trailer fields.
		 */
		bcopy((char *)&trailer_template,
		      (char *)trailer, sizeof(trailer_template));

		reply_port = kmsg->ikm_dest;
		ip_lock(reply_port);

		if ((!ip_active(reply_port)) ||
		    (reply_port->ip_receiver != space) ||
		    (reply_port->ip_receiver_name != rcv_name) ||
		    (reply_port->ip_pset != IPS_NULL))
		{
			ip_unlock(reply_port);
#if	WAKER_TRACK
			self->ith_slow_why = "its reply queued, the reply port not "
					     "as the receive expects";
			self->ith_slow_id = hdr->msgh_id;
#endif	/* WAKER_TRACK */
			ipc_mqueue_send_always(kmsg);
			HOT(c_mmot_cold_052++);
			goto slow_get_rcv_port;
		}

		rcv_mqueue = &reply_port->ip_messages;
		imq_lock(rcv_mqueue);
		/* keep port locked, and don`t change ref count yet */

		/*
		 * If there are messages on the port
		 * or other threads waiting for a message,
		 * we cannot directly receive the reply.
		 */
		if ((ipc_thread_queue_first(&rcv_mqueue->imq_threads)
			!= ITH_NULL) ||
		    (ipc_kmsg_queue_first(&rcv_mqueue->imq_messages)
			!= IKM_NULL))
		{
			imq_unlock(rcv_mqueue);
			ip_unlock(reply_port);
#if	WAKER_TRACK
			self->ith_slow_why = "its reply queued, the reply port "
					     "holding messages or receivers";
			self->ith_slow_id = hdr->msgh_id;
#endif	/* WAKER_TRACK */
			ipc_mqueue_send_always(kmsg);
			HOT(c_mmot_cold_053++);
			goto slow_get_rcv_port;
		}

		/*
		 * We can directly receive this reply.  A sender can be parked
		 * on this port all the same: an empty queue says nothing of
		 * ip_msgcount, which holds what was handed to a receiver that
		 * has not run yet (#881).  This reply never went through the
		 * count, so it makes no room, and the sender stays where it is.
		 */

		dest_port = reply_port;
		local_seqno = dest_port->ip_seqno++;
		imq_unlock(rcv_mqueue);

		/*
		 * inline ipc_object_release.
		 * Port is still locked.
		 * Reference count was not incremented.
		 */
		ip_check_unlock(reply_port);

		if (option & MACH_RCV_TRAILER_MASK) {
			trailer->msgh_seqno = local_seqno;	
			trailer->msgh_trailer_size = REQUESTED_TRAILER_SIZE(option);
		}
		/* copy out the kernel reply */
		HOT(c_mmot_fastkernelreply++);
		goto fast_copyout;
	    }

	    slow_send:
		/*
		 *	Nothing is locked.  We have acquired kmsg, but
		 *	we still need to send it and receive a reply.
		 */

#if	NCPUS > 1
		/*
		 * #356 hand-off on block: this is the combined-op slow send
		 * (the hotpath fell off) -- right after it this same thread
		 * receives on rcv_name.  #777: flag it so thread_setrun runs
		 * whoever this send wakes on THIS cpu only if that receive will
		 * block -- on the reply port the message carries, or on a queue
		 * empty now -- or if the caller says it blocks (one-shot;
		 * cleared below if the send woke nobody).  A server whose next
		 * request is already queued does not block, and the client it
		 * just answered must not wait behind it.
		 */
		if (sched_rpc_handoff) {
			/* an earlier call's promise, broken: see mach_msg_send() */
			if (self->handoff_wakee != THREAD_NULL)
				(void) thread_handoff_undo(
				    SCHED_HANDOFF_UNDO_RETURN);
			if ((option & MACH_SEND_HANDOFF) ||
			    urmach_msg_rcv_will_block(space, reply_name,
						      rcv_name))
				self->handoff_hint = TRUE;
		}
#endif	/* NCPUS > 1 */
#if	WAKER_TRACK
		/*
		 * Before the send, which can destroy the request at a port
		 * already dead: ith_sent_dead says whether it did.
		 */
		self->ith_slow_why = "sent by ipc_mqueue_send()";
		self->ith_slow_id = hdr->msgh_id;
#endif	/* WAKER_TRACK */
		mr = ipc_mqueue_send(kmsg, MACH_MSG_OPTION_NONE,
				     MACH_MSG_TIMEOUT_NONE);
#if	NCPUS > 1
		self->handoff_hint = FALSE;
#endif	/* NCPUS > 1 */
		if (mr != MACH_MSG_SUCCESS) {
			mr |= ipc_kmsg_copyout_pseudo(kmsg, space,
						      current_map(),
						      MACH_MSG_BODY_NULL);

			(void) ipc_kmsg_put(msg, kmsg, hdr->msgh_size);
			return(mr);
		}

	    slow_get_rcv_port:
		/*
		 * We have sent the message.  Copy in the receive port.
		 */
		mr = ipc_mqueue_copyin(space, rcv_name,
				       &temp_rcv_mqueue, &temp_rcv_object);
		if (mr != MACH_MSG_SUCCESS) {
			return(mr);
		}
		rcv_mqueue = temp_rcv_mqueue;
		rcv_object = temp_rcv_object;
		/* hold ref for rcv_object; rcv_mqueue is locked */

	    /* slow_receive path */
		/*
		 *	Now we have sent the request and copied in rcv_name,
		 *	so rcv_mqueue is locked and hold ref for rcv_object.
		 *	Just receive a reply and try to get back to fast path.
		 */

		self->ith_option = option;
		self->ith_scatter_list = MACH_MSG_BODY_NULL;
		self->ith_scatter_list_size = scatter_list_size;
		/*
		 * 🔴 AND THE OBJECT, BESIDE THE QUEUE ipc_mqueue_receive()
		 * RECORDS (#940).
		 *
		 * Called with the sentinel below, ipc_mqueue_receive() writes
		 * the queue it parks on, and only mach_msg_receive() wrote the
		 * object.  A thread parked here was walked with the queue of
		 * this park and the object of an earlier one, and act_test
		 * [54]'s helper, waiting for good for a reply, could not be
		 * told the port it waited on.  The two halves of one record.
		 * A record for the walk, under the switch of the other records
		 * of IPC waits (<kern/waker_track.h>): one store on a path that
		 * is about to block, and i386's .text as it was.
		 */
#if	WAKER_TRACK
		self->ith_object = (void *) rcv_object;
#endif	/* WAKER_TRACK */

		mr = ipc_mqueue_receive(rcv_mqueue,
					MACH_MSG_OPTION_NONE,
					MACH_MSG_SIZE_MAX,
					MACH_MSG_TIMEOUT_NONE,
					FALSE,
					(void(*)(void))SAFE_EXTERNAL_RECEIVE,
					&temp_kmsg, &temp_seqno);
		/* rcv_mqueue is unlocked */
		ipc_object_release(rcv_object);
#if	NCPUS > 1
		/* #777: the receive did not block, so slow_send's bet is lost */
		if (self->handoff_wakee != THREAD_NULL)
			(void) thread_handoff_undo(SCHED_HANDOFF_UNDO_RECEIVE);
#endif	/* NCPUS > 1 */


		if (mr != MACH_MSG_SUCCESS) {
			return(mr);
		}

		kmsg = temp_kmsg;
		hdr = &kmsg->ikm_header;
		send_size = hdr->msgh_size;
		trailer = (mach_msg_format_0_trailer_t *) ((vm_offset_t) hdr +
                                                  round_msg(send_size));
		if (option & MACH_RCV_TRAILER_MASK) {
			trailer->msgh_seqno = temp_seqno;	
			trailer->msgh_trailer_size = REQUESTED_TRAILER_SIZE(option);
		}
		dest_port = kmsg->ikm_dest;
		HOT(c_mmot_cold_055++);
		goto fast_copyout;

	    slow_copyout:
		/*
		 *	Nothing locked and no references held, except
		 *	we have kmsg with msgh_seqno filled in.  Must
		 *	still check against rcv_size and do
		 *	ipc_kmsg_copyout/ipc_kmsg_put.
		 */

		/*
		 * #844: the sequence number an error writes into its trailer is
		 * the message's own, from the trailer already filled in -- on
		 * every way here, the hot path's six gotos above among them.
		 * temp_seqno is set only by the slow receive just above this
		 * label, so on the hot path it held whatever the stack did, and
		 * msg_receive_error() copied that to the user.
		 */
		reply_size = send_size + trailer->msgh_trailer_size;
		if (rcv_size < reply_size) {
			if (msg_receive_error(kmsg, msg, option,
					      trailer->msgh_seqno, space,
					      rcv_size) == MACH_RCV_INVALID_DATA) {
				mr = MACH_RCV_INVALID_DATA;
				return(mr);
			}
			else {
				mr = MACH_RCV_TOO_LARGE;
				return(mr);
			}
		}

		mr = ipc_kmsg_copyout(kmsg, space, current_map(),
				      MACH_PORT_NULL, MACH_MSG_BODY_NULL);
		if (mr != MACH_MSG_SUCCESS) {
			if ((mr &~ MACH_MSG_MASK) == MACH_RCV_BODY_ERROR
			    ) {
				if (ipc_kmsg_put(msg, kmsg, reply_size) == 
							MACH_RCV_INVALID_DATA)
				    	mr = MACH_RCV_INVALID_DATA;
			} 
			else {
				if (msg_receive_error(kmsg, msg, option,
				    trailer->msgh_seqno, space, rcv_size)
						== MACH_RCV_INVALID_DATA)
					mr = MACH_RCV_INVALID_DATA;
			}

			return(mr);
		}

		/* try to get back on optimized path */
		HOT(c_mmot_getback_fast_put++);
		goto fast_put;

	    /* slow_put path */
		mr = ipc_kmsg_put((rcv_msg != MACH_MSG_NULL)?rcv_msg:msg,
				  kmsg, 
				  hdr->msgh_size + trailer->msgh_trailer_size);
		return(mr);
		/*NOTREACHED*/
	    }
	} /* END OF HOT PATH */
#endif	/* ENABLE_HOTPATH */

	if (option & MACH_SEND_MSG) {
		/*
		 * #777: the hand-off on block is decided inside, between the
		 * copyin and the enqueue, where the message's reply port is still
		 * a name: only for a send whose receive will block, or whose
		 * caller says it blocks next (MACH_SEND_HANDOFF).  Until #777 every
		 * send here set the hint, on the bet that it was an RPC's, and a
		 * sender that went on running kept the thread it woke waiting
		 * behind it for a tick or a quantum.  A receive that polls, with a
		 * timeout of zero, cannot block, so it is no reason to hand off.
		 */
		mr = mach_msg_send(msg, option, send_size, timeout, notify,
				   ((option & MACH_RCV_MSG) &&
				    !((option & MACH_RCV_TIMEOUT) && timeout == 0)) ?
				   rcv_name : MACH_PORT_NULL);
		if (mr != MACH_MSG_SUCCESS) {
			return mr;
		}
	}

	if (option & MACH_RCV_MSG) {
		mach_msg_header_t *rcv;

		/*
		 * 1. MACH_RCV_OVERWRITE is on, and rcv_msg is our scatter list
		 *    and receive buffer
		 * 2. MACH_RCV_OVERWRITE is off, and rcv_msg might be the
		 *    alternate receive buffer (separate send and receive buffers).
		 */
		if (option & MACH_RCV_OVERWRITE) 
		    rcv = rcv_msg;
		else if (rcv_msg != MACH_MSG_NULL)
		    rcv = rcv_msg;
		else
		    rcv = msg;
		mr = mach_msg_receive(rcv, option, rcv_size, rcv_name,
				      timeout, notify, scatter_list_size);
		if (mr != MACH_MSG_SUCCESS) {
			return mr;
		}
	}

	return MACH_MSG_SUCCESS;
}

/*
 * The trap: the call above, then #777's last undo point.
 *
 * A return through here is a return to user space, and a receive that blocked
 * does not come this way -- it leaves through its continuation.  So a hand-off
 * still pending here was bet on a block that did not happen in this call: its
 * woken thread is undone, unless this was MACH_SEND_HANDOFF's send alone,
 * whose block is promised for the next call and which passes once.
 */
mach_msg_return_t
mach_msg_overwrite_trap(
	mach_msg_header_t	*msg,
	mach_msg_option_t	option,
	mach_msg_size_t		send_size,
	mach_msg_size_t		rcv_size,
	mach_port_t		rcv_name,
	mach_msg_timeout_t	timeout,
	mach_port_t		notify,
	mach_msg_header_t	*rcv_msg,
        mach_msg_size_t		scatter_list_size)
{
	mach_msg_return_t	mr;

	mr = urmach_msg_overwrite_trap_call(msg, option, send_size, rcv_size,
					    rcv_name, timeout, notify, rcv_msg,
					    scatter_list_size);
#if	NCPUS > 1
	{
		thread_t	self = current_thread();

		if (self->handoff_wakee != THREAD_NULL) {
			if (self->handoff_spare)
				self->handoff_spare = FALSE;
			else
				(void) thread_handoff_undo(
				    SCHED_HANDOFF_UNDO_RETURN);
		}
	}
#endif	/* NCPUS > 1 */
	return mr;
}

/*
 *	Routine:	msg_receive_error	[internal]
 *	Purpose:
 *		Builds a minimal header/trailer and copies it to
 *		the user message buffer.  Invoked when in the case of a
 *		MACH_RCV_TOO_LARGE or MACH_RCV_BODY_ERROR error.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		MACH_MSG_SUCCESS	minimal header/trailer copied
 *		MACH_RCV_INVALID_DATA	copyout to user buffer failed
 */
	
mach_msg_return_t
msg_receive_error(
	ipc_kmsg_t		kmsg,
	mach_msg_header_t	*msg,
	mach_msg_option_t	option,
	mach_port_seqno_t	seqno,
	ipc_space_t		space,
	mach_msg_size_t		rcv_size)
{
	mach_msg_format_0_trailer_t *trailer;
	mach_msg_size_t		osize;

	/*
	 * Copy out the destination port in the message.
 	 * Destroy all other rights and memory in the message.
	 */
	ipc_kmsg_copyout_dest(kmsg, space);

	/*
	 * Build a minimal message with the requested trailer.
	 */
	trailer = (mach_msg_format_0_trailer_t *) 
			((vm_offset_t)&kmsg->ikm_header +
			round_msg(sizeof(mach_msg_header_t)));
	kmsg->ikm_header.msgh_size = sizeof(mach_msg_header_t);
	bcopy(  (char *)&trailer_template, 
		(char *)trailer, 
		sizeof(trailer_template));
	if (option & MACH_RCV_TRAILER_MASK) {
		trailer->msgh_seqno = seqno;
		trailer->msgh_trailer_size = REQUESTED_TRAILER_SIZE(option);
	}

	/*
	 * Copy the message to user space.  #374: never write past rcv_size.  This
	 * path runs precisely because the receive buffer was too small
	 * (MACH_RCV_TOO_LARGE), yet it rebuilds a minimal header+trailer (>= 32
	 * bytes) and used to copy all of it out -- overflowing a smaller buffer
	 * (e.g. a header-only 24-byte one) and smashing the caller's stack.
	 */
	osize = kmsg->ikm_header.msgh_size + trailer->msgh_trailer_size;
	if (osize > rcv_size)
		osize = rcv_size;
	if (ipc_kmsg_put(msg, kmsg, osize) == MACH_RCV_INVALID_DATA)
		return(MACH_RCV_INVALID_DATA);
	else
		return(MACH_MSG_SUCCESS);
}
