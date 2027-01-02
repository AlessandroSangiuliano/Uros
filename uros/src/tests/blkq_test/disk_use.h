/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * disk_use.h -- a disk of chora's as a test uses it (#965, #967): a window with its queue
 * and one buffer lent to it, and a request at a time.  blkq_test's, and volume_test's.
 */

#ifndef _DISK_USE_H_
#define _DISK_USE_H_

#include <mach.h>
#include <stdint.h>

#include "blk_queue.h"

/* The device master's port, which buffers are asked of. */
extern mach_port_t	master;

int64_t		now_us(void);
void		rest(int ms);

/* Pages that a disk may be lent. */
struct buffer {
	uint8_t		*va;
	uint64_t	region;
	vm_address_t	kva;		/* zero: none, or given back */
	vm_size_t	size;
	uint64_t	at;		/* where the first is */
};

kern_return_t	buffer_get(struct buffer *b, unsigned int pages);
kern_return_t	buffer_put(struct buffer *b);

/* A window with a queue, and one buffer lent to it. */
struct used {
	struct blk_queue	*q;
	struct buffer		b;
	uint32_t		number;
};

/* The window's send right is let_go()'s from here on, KERN_SUCCESS or not. */
kern_return_t	use(mach_port_t window, unsigned int depth, unsigned int pages,
		    struct used *u);
void		let_go(struct used *u);

/* One request, waited for. */
kern_return_t	one(struct used *u, uint32_t op, uint64_t block, uint32_t bytes,
		    uint64_t offset);

#endif /* _DISK_USE_H_ */
