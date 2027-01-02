/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * blkq_types.h -- the queue of a disk (#965): what goes by the rings, which both sides are built
 * with.  blkq.defs has what is asked of the driver by message, once each; the rings are
 * FLIPC v2's (<flipc2.h>, #430), isolated ones, a request to a descriptor on the one and an
 * answer to a descriptor on the other.
 *
 * A request:
 *
 *	opcode		BLKQ_READ, BLKQ_WRITE or BLKQ_FLUSH
 *	flags		0
 *	cookie		the client's own word, which comes back with the answer
 *	param[0]	the first block, counted from the window's
 *	param[1]	the buffer, by the number that blkq_lend() gave
 *	data_offset	where in it, a multiple of BLKQ_ALIGN
 *	data_length	how many bytes, whole blocks of them
 *
 * A flush has none of the last four.  And its answer:
 *
 *	opcode, cookie	the request's
 *	data_length	how many bytes were moved
 *	status		KERN_SUCCESS, or why not:
 *		D_INVALID_OPERATION	no such request
 *		D_INVALID_RECNUM	past the window's end
 *		D_INVALID_SIZE		not whole blocks, or more than a request may be
 *		D_READ_ONLY		a write or a flush of a window that is only read
 *		KERN_NO_ACCESS		a read of one that is not read
 *		KERN_INVALID_ARGUMENT	no such buffer, or past its end
 *		KERN_INVALID_ADDRESS	the buffer is gone
 *		KERN_PROTECTION_FAILURE	it was not lent for this direction
 *		D_IO_ERROR		the disk did not carry it out
 *		KERN_OPERATION_TIMED_OUT  nor say anything of it in its time, and may be
 *					at work on it still: the buffer is the disk's
 *		KERN_TERMINATED		the window has ended: withdrawn, by itself or with
 *					its capability, or for what its client did
 *		a CAP_ERR_*		the buffer's capability does not hold
 *
 * 🔑 ANSWERS COME IN ANY ORDER, and requests are carried out in any order: whoever wants
 * one after another waits for the first.  A flush answers for the writes that were
 * answered before it was asked for, and for no others.
 *
 * 🔴 NO MORE THAN `depth' AT A TIME, a request being the client's own until it has taken
 * its answer off the ring.  A client that has more has its window ended: the driver keeps
 * no more than that of any, and waits for none.
 */

#ifndef _BLKQ_TYPES_H_
#define _BLKQ_TYPES_H_

#include <stdint.h>
#include <mach/cap_types.h>		/* struct uros_cap, CAP_OP_BLK_* */

enum { BLKQ_READ = 1, BLKQ_WRITE = 2, BLKQ_FLUSH = 3 };

#define BLKQ_ALIGN		512u
#define BLKQ_DEPTH_MAX		64u	/* at a time, of one window */
#define BLKQ_BUFFERS		8u	/* lent at a time, to one window */

/*
 * What a window is, and what may be asked of it.  Everything is counted in blocks of
 * `block_bytes', which are the disk's own.
 */
struct blkq_about {
	uint64_t	blocks;
	uint32_t	block_bytes;
	uint32_t	most_bytes;	/* of a request whose place in its buffer is a
					 * page's start; 4096 fewer from any other */
	uint32_t	depth;		/* requests at a time, at the most */
	uint32_t	ops;		/* CAP_OP_BLK_READ, CAP_OP_BLK_WRITE */
	uint32_t	keeps_writes;	/* in a cache of its own until a flush */
	uint32_t	is;		/* BLKQ_A_DISK, or one of the two after it */
	char		serial[24];	/* the disk's */
	uint64_t	identity;	/* cap_name_hash() of the name that says which it
					 * is, "partuuid:ID" of a partition and "serial:S"
					 * of a disk, by whatever name it was found; 0
					 * where it has none */
	uint32_t	device;		/* that its driver has: bus << 8 | slot << 3 |
					 * function */
	uint32_t	unused;
};

/*
 * What it is on, which is what the capability is asked for (#967): the whole of a disk,
 * RESOURCE_BLK_DEVICE; or a partition, RESOURCE_VOLUME, that the disk's table says is
 * Uros's, or somebody else's, and that is only read without CAP_OP_VOLUME_OTHERS.
 */
enum { BLKQ_A_DISK, BLKQ_UROS_VOLUME, BLKQ_ANOTHERS_VOLUME };
_Static_assert(sizeof(struct blkq_about) == 72,
	       "blkq.defs carries it as nine words of 64 bits");

typedef struct blkq_about	blkq_about_t;
typedef struct uros_cap		blkq_cap_t;

#endif /* _BLKQ_TYPES_H_ */
