/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * blk_by_queue.h -- a device of blk.h's that is a window of chora's (#965), for blk_cap.c.
 * There is no chora on i386, and no port is a disk's there but block_device_server's.
 */

#ifndef _BLK_BY_QUEUE_H_
#define _BLK_BY_QUEUE_H_

#include "blk_private.h"

#include <mach/cap_types.h>

#if defined(__x86_64__)

/* Whether whoever serves `port' answers for a disk's queue; and *cap_type, the type of
 * the capability that it is opened by, and *all_ops, what that says for all that a client
 * may do with it. */
int		blk_is_queued(mach_port_t port, uint32_t *cap_type, uint64_t *all_ops);

/* The disk, or the partition, that `port' is known for, opened by `cap', for what that
 * allows.  The port's send right is this call's to let go of. */
struct blk_dev	*blk_open_queued(const char *name, mach_port_t port,
				 const struct uros_cap *cap, mach_port_t device_port);

#else

static inline int
blk_is_queued(mach_port_t port, uint32_t *cap_type, uint64_t *all_ops)
{
	(void)port; (void)cap_type; (void)all_ops;
	return 0;
}

static inline struct blk_dev *
blk_open_queued(const char *name, mach_port_t port, const struct uros_cap *cap,
		mach_port_t device_port)
{
	(void)name; (void)port; (void)cap; (void)device_port;
	return NULL;
}

#endif

#endif /* _BLK_BY_QUEUE_H_ */
