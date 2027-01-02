/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * blk_queue.h -- a disk's window, from the side of who uses it (#965): requests submitted,
 * as many as its queue holds, and waited for in any order, by as many threads as there
 * are.  The driver's side is libdriver's; <blkq_types.h> says what goes between.
 *
 *	struct blk_request r = { .op = BLK_READ, .buffer = b, .offset = 0,
 *				 .block = 128, .bytes = 4096 }, *it = &r;
 *
 *	kr = blk_submit(q, &it, 1);
 *	if (kr == KERN_SUCCESS)
 *		kr = blk_wait(q, &r);
 *
 * What is submitted together wakes the driver once.  Submitting sleeps where the queue is
 * full, until answers have made room: that is how a disk holds back who writes faster than
 * it does.
 */

#ifndef _BLK_QUEUE_H_
#define _BLK_QUEUE_H_

#include <mach.h>
#include <stdint.h>

#include "blkq_types.h"

enum { BLK_READ = BLKQ_READ, BLK_WRITE = BLKQ_WRITE, BLK_FLUSH = BLKQ_FLUSH };

/*
 * A request.  It is the queue's from blk_submit() until blk_wait() has answered, or
 * blk_done() says so: neither it nor what it names of its buffer is touched before.
 */
struct blk_request {
	uint32_t		op;
	uint32_t		buffer;		/* what blk_queue_lend() answered, */
	uint64_t		offset;		/* and where in it */
	uint64_t		block;		/* of the window's */
	uint32_t		bytes;

	/* The queue's. */
	uint32_t		moved;
	kern_return_t		kr;
	volatile uint32_t	over;
};

struct blk_queue;

/*
 * The queue of `window', for `depth' requests at a time or as many as it may have.  The
 * window's send right is the queue's from here on, KERN_SUCCESS or not.
 */
kern_return_t	blk_queue_open(mach_port_t window, unsigned int depth,
			       struct blk_queue **q);

/* Nothing of it under way, and nobody at it. */
void		blk_queue_close(struct blk_queue *q);

const struct blkq_about	*blk_queue_about(const struct blk_queue *q);
unsigned int	blk_queue_depth(const struct blk_queue *q);
mach_port_t	blk_queue_window(const struct blk_queue *q);

/*
 * A buffer of device_dma_alloc_sg()'s, by the kernel's name for it, is the disk's to reach
 * from now on, to read and to write: the capability for it is asked for and handed on
 * here.  The number to name it by, in *buffer.
 *
 * Taken back, with nothing of it under way, it is no more: the capability is revoked, and
 * where something isolates the disk that takes it from the disk.  Closing the queue does
 * the same to every one that is left.
 */
kern_return_t	blk_queue_lend(struct blk_queue *q, uint64_t region, uint32_t *buffer);
kern_return_t	blk_queue_take_back(struct blk_queue *q, uint32_t buffer);

/*
 * `n' requests, given to the driver together where the queue has room for them all.  An
 * error is the queue's and not a request's: KERN_TERMINATED, its window is no more, and
 * those of them that were not submitted are answered the same.
 */
kern_return_t	blk_submit(struct blk_queue *q, struct blk_request *const *r,
			   unsigned int n);

/*
 * And waited for, all of them, by who has nothing to do until then: it costs less than the
 * two, for the processor goes from this thread to the driver's.  What became of each is in
 * its `kr'.
 */
kern_return_t	blk_carry_out(struct blk_queue *q, struct blk_request *const *r,
			      unsigned int n);

/* Whether it is over; and slept for until it is, and what became of it. */
int		blk_done(struct blk_queue *q, struct blk_request *r);
kern_return_t	blk_wait(struct blk_queue *q, struct blk_request *r);

/* What it has cost so far: how often the driver was woken for requests, and this task for
 * answers.  Read at rest. */
void		blk_queue_wakes(const struct blk_queue *q, uint32_t *driver,
				uint32_t *mine);

/* And how often a thread slept its time out, a tenth of a second, when what it slept for had
 * come: never, unless a disk takes just as long. */
uint32_t	blk_queue_overslept(const struct blk_queue *q);

#endif /* _BLK_QUEUE_H_ */
