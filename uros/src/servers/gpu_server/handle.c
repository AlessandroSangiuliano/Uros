/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * gpu_server/handle.c -- handles (#204).
 *
 * A client opens a handle on one resource -- a surface of the text plane, its
 * display, a device -- by showing a token for it, verified once.  The handle
 * is a port of this server's, in the port set the dispatch thread serves, and
 * a send right to it is what the client is given: its calls then go to that
 * port and carry no token.
 *
 * 🔴 EVERY CALL PAID A FULL VERIFICATION, and the token was the whole of it:
 * urmach_cap_verify() copies the token into the kernel and computes its HMAC,
 * 1.97 us of a 4.77 us round trip on i386 under KVM (measured for #744, in
 * #204's comments).  A handle asks the kernel's revocation epoch at each
 * call, urmach_cap_epoch(), and the token again only when the epoch has
 * moved -- every revocation moves it, so a token revoked since the handle
 * last asked is asked again at its next use, whether or not cap_server's
 * notice came.  The block server's handles do the same since #744.
 *
 * 🔑 THE HANDLE STANDS FOR ITS RESOURCE, and for the operations its token was
 * verified for at the open, and nothing else: a handle on VT 1 writes VT 1,
 * and neither writes the log's surface nor switches the screen.  Whoever holds
 * a send right to it holds that, as whoever holds a block server's handle
 * port may read its partition.
 *
 * ⚠️ THE ORDER OF A CLIENT'S CALLS SURVIVES ITS HANDLES BEING SEVERAL PORTS.
 * The kernel queues a message for a port in a set on the set's queue
 * (ipc_mqueue_deliver()), so a client that sends text on its VT's handle and
 * then a scroll on its display's is served in that order -- what #1099's
 * ordered switches and scrolls rely on.
 *
 * One dispatch thread reads and writes the table: the handle routines, the
 * revocation notices and the no-senders notifications all come through
 * gpu_demux().  The text_render worker never touches it.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/mach_port.h>
#include <mach/message.h>
#include <mach/notify.h>
#include <mach/mig_errors.h>	/* mig_reply_error_t */
#include <mach/cap_types.h>
#include <mach/urmach_identity.h>	/* urmach_notification_from_kernel() */
#include <stdio.h>
#include <string.h>
#include "gpu_server.h"

static struct gpu_port_handle	handles[GPU_MAX_PORT_HANDLES];
static unsigned int		handles_open;

static const char *
kind_name(uint64_t resource)
{
	switch (GPU_RES_KIND_OF(resource)) {
	case GPU_RES_KIND_DEVICE:	return "device";
	case GPU_RES_KIND_DISPLAY:	return "display";
	case GPU_RES_KIND_SURFACE:	return "surface";
	default:			return "resource";
	}
}

/*
 * What a handle on `resource' may be opened for: the operations that mean
 * something on it, or 0 when it names nothing this server keeps.  A surface
 * of the text plane is written, its display shown and scrolled
 * (gpu_core_text_plane_op()), an attached device administered.  Buffer
 * objects and contexts are not kept yet (gpu_mig.c), so no handle stands for
 * one.
 */
static uint64_t
ops_on(uint64_t resource)
{
	uint64_t op = gpu_core_text_plane_op(resource);

	if (op != 0)
		return op;
	if (GPU_RES_KIND_OF(resource) == GPU_RES_KIND_DEVICE &&
	    GPU_RES_DISP_OF(resource) == 0 &&
	    GPU_RES_INDEX_OF(resource) == 0 &&
	    gpu_core_dev_lookup((gpu_dev_id_t)GPU_RES_DEV_OF(resource)) != NULL)
		return GPU_CAP_DEV_ADMIN;
	return 0;
}

static struct gpu_port_handle *
handle_of(mach_port_t port)
{
	unsigned int i;

	if (!MACH_PORT_VALID(port))
		return NULL;
	for (i = 0; i < GPU_MAX_PORT_HANDLES; i++)
		if (handles[i].in_use && handles[i].port == port)
			return &handles[i];
	return NULL;
}

/* Its token asked again; 0 when it still verifies, and the epoch kept. */
static int
ask_again(struct gpu_port_handle *h, uint32_t now, const char *when)
{
	kern_return_t kr;

	kr = urmach_cap_verify(&h->cap, h->presenter, RESOURCE_GPU,
			       (uint32_t)h->ops, h->resource);
	if (kr == KERN_SUCCESS) {
		h->epoch = now;
		return 0;
	}
	h->revoked = 1;
	printf("gpu_server: handle 0x%x on %s 0x%llx: its token no longer "
	       "verifies (kr=%d), %s -- refused from now on (#204)\n",
	       (unsigned)h->port, kind_name(h->resource),
	       (unsigned long long)h->resource, (int)kr, when);
	return -1;
}

kern_return_t
gpu_port_handle_open(const char *token, unsigned int token_count,
		     uint64_t resource, uint64_t ops, mach_port_t *port)
{
	struct gpu_port_handle	*h = NULL;
	struct uros_cap		cap;
	mach_port_limits_t	lim;
	mach_port_t		hport = MACH_PORT_NULL, prev = MACH_PORT_NULL;
	uint32_t		epoch;
	unsigned int		i;
	kern_return_t		kr;

	*port = MACH_PORT_NULL;
	if (ops == 0 || (ops & ~ops_on(resource)) != 0) {
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	if (token == NULL || token_count != sizeof(cap)) {
		gpu_core_refusal();
		return KERN_PROTECTION_FAILURE;
	}
	memcpy(&cap, token, sizeof(cap));

	/* Before the check: a revocation after it moves the epoch past this. */
	epoch = (uint32_t)urmach_cap_epoch();
	if (gpu_core_cap_check(token, token_count, ops, resource) != 0)
		return KERN_PROTECTION_FAILURE;	/* counted there */

	for (i = 0; i < GPU_MAX_PORT_HANDLES && h == NULL; i++)
		if (!handles[i].in_use)
			h = &handles[i];
	if (h == NULL) {
		printf("gpu_server: no handle left of %u, for %s 0x%llx "
		       "(#204)\n", GPU_MAX_PORT_HANDLES, kind_name(resource),
		       (unsigned long long)resource);
		return KERN_RESOURCE_SHORTAGE;
	}

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&hport);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = gpu_port_set_add(hport);
	if (kr != KERN_SUCCESS) {
		(void)mach_port_mod_refs(mach_task_self(), hport,
					 MACH_PORT_RIGHT_RECEIVE, -1);
		return kr;
	}
	/*
	 * As the service port's (main.c): text comes in bursts, and a sender
	 * whose queue is full has its text dropped (gpu_server.defs).
	 */
	lim.mpl_qlimit = MACH_PORT_QLIMIT_MAX;
	(void)mach_port_set_attributes(mach_task_self(), hport,
				       MACH_PORT_LIMITS_INFO,
				       (mach_port_info_t)&lim,
				       MACH_PORT_LIMITS_INFO_COUNT);
	/*
	 * The last send right gone -- the client let it go, or ended -- the
	 * kernel says so on the handle's own port, and
	 * gpu_port_handle_no_senders() ends the handle.  Armed from the first
	 * send right on (sync 1), the one the reply makes.
	 */
	kr = mach_port_request_notification(mach_task_self(), hport,
					    MACH_NOTIFY_NO_SENDERS, 1, hport,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE,
					    &prev);
	if (kr != KERN_SUCCESS) {
		/* A handle never ended would hold its slot for good. */
		(void)mach_port_mod_refs(mach_task_self(), hport,
					 MACH_PORT_RIGHT_RECEIVE, -1);
		return kr;
	}

	memset(h, 0, sizeof(*h));
	h->in_use    = 1;
	h->port      = hport;
	h->resource  = resource;
	h->ops       = ops;
	h->cap       = cap;
	h->presenter = gpu_request_sender;	/* #747 */
	h->epoch     = epoch;
	handles_open++;
	printf("gpu_server: handle 0x%x opened on %s 0x%llx for ops 0x%llx "
	       "(#204)\n", (unsigned)hport, kind_name(resource),
	       (unsigned long long)resource, (unsigned long long)ops);
	*port = hport;
	return KERN_SUCCESS;
}

struct gpu_port_handle *
gpu_port_handle_for(mach_port_t port, uint64_t op)
{
	struct gpu_port_handle	*h = handle_of(port);
	uint32_t		now;

	if (h == NULL || h->revoked || (h->ops & op) != op) {
		gpu_core_refusal();
		return NULL;
	}
	/*
	 * ⚠️ Read before the token is asked again: a revocation between the two
	 * leaves the epoch kept behind the kernel's, and the next call asks.
	 */
	now = (uint32_t)urmach_cap_epoch();
	if (now != h->epoch &&
	    ask_again(h, now, "at a call, the epoch having moved") != 0) {
		gpu_core_refusal();
		return NULL;
	}
	return h;
}

void
gpu_port_handle_notice(uint64_t cap_id)
{
	uint32_t	now = (uint32_t)urmach_cap_epoch();
	unsigned int	i;

	/* Asked, not believed: the tokens say whether they still verify. */
	for (i = 0; i < GPU_MAX_PORT_HANDLES; i++)
		if (handles[i].in_use && !handles[i].revoked &&
		    handles[i].cap.cap_id == cap_id)
			(void)ask_again(&handles[i], now,
					"on cap_server's notice");
}

/*
 * The no-senders notification of a handle's port: its id, the kernel's
 * (urmach_notification_from_kernel(), #981) -- a holder of the handle sending
 * a message with that id is not the kernel -- and the handle's port.
 */
boolean_t
gpu_port_handle_no_senders(mach_msg_header_t *in, mach_msg_header_t *out)
{
	struct gpu_port_handle *h;

	if (in->msgh_id != MACH_NOTIFY_NO_SENDERS ||
	    !urmach_notification_from_kernel(in))
		return FALSE;
	h = handle_of(in->msgh_local_port);
	if (h == NULL)
		return FALSE;

	(void)mach_port_mod_refs(mach_task_self(), h->port,
				 MACH_PORT_RIGHT_RECEIVE, -1);
	memset(h, 0, sizeof(*h));
	handles_open--;

	((mig_reply_error_t *)out)->RetCode = MIG_NO_REPLY;
	((mig_reply_error_t *)out)->Head.msgh_size = sizeof(mig_reply_error_t);
	out->msgh_remote_port = MACH_PORT_NULL;
	return TRUE;
}

unsigned int
gpu_port_handles_open(void)
{
	return handles_open;
}
