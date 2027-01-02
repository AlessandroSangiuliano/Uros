/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * blk_private.h -- what is behind struct blk_dev (blk.h), for libblk's own files.
 *
 * A device is spoken to by one of two protocols.  The messages of device.defs and
 * ahci_batch.defs are block_device_server's, and are here in blk.c: every program that
 * uses libblk has them, bootstrap among them.  The queue is chora's (#965), and comes in
 * with blk_open_cap() alone, by a table, so that a program that does not call it links
 * nothing of what the queue needs.
 */

#ifndef _BLK_PRIVATE_H_
#define _BLK_PRIVATE_H_

#include "blk.h"

#include <stdint.h>

#define BLK_NAME_MAX	64
#define BLK_LENT_MAX	4	/* as many as the block server keeps for a handle */

/* Memory of this task's that the disk reaches by itself. */
struct blk_lent {
	vm_address_t	va;
	vm_size_t	bytes;
	uint64_t	region;		/* what the kernel calls it, */
	uint32_t	number;		/* and the queue */
	vm_address_t	*pages;		/* where each page of it lies, for a message */
};

/* What a queue does in place of the messages. */
struct blk_way {
	kern_return_t	(*lend)(struct blk_dev *dev, uint64_t region,
				uint32_t *number);
	void		(*move)(struct blk_dev *dev, int write, struct blk_piece *p,
				unsigned int count);
	kern_return_t	(*flush)(struct blk_dev *dev);
	void		(*close)(struct blk_dev *dev);
};

struct blk_dev {
	mach_port_t		bd_port;		/* driver service port */
	unsigned int		bd_rec_size;		/* sector size (bytes) */
	unsigned int		bd_capacity;		/* total sectors */
	char			bd_name[BLK_NAME_MAX];	/* driver name */

	/* Capability flags (set at open time) */
	int			bd_has_batch;
	int			bd_has_phys;
	int			bd_has_overwrite;
	int			bd_read_only;

	struct blk_lent		bd_lent[BLK_LENT_MAX];
	unsigned int		bd_n_lent;

	/* The capabilities that were asked for to open it, and to lend it memory by
	 * messages.  Given back as it is closed, by the file that asked: blk.c is for
	 * programs without libcap too. */
	uint64_t		bd_cap[1 + BLK_LENT_MAX];
	unsigned int		bd_n_cap;
	void			(*bd_give_back)(uint64_t cap_id);

	const struct blk_way	*bd_way;		/* NULL: by messages */
	void			*bd_of_way;
};

/* The loan that all of `bytes' at `at' are in, or NULL. */
const struct blk_lent	*blk_lent_at(const struct blk_dev *dev, vm_address_t at,
				     vm_size_t bytes);

/* A device, not opened by anybody yet: `port' is its own from here on. */
struct blk_dev		*blk_dev_make(const char *name, mach_port_t port,
				      unsigned int rec_size, unsigned int capacity);

/* The port that is checked in as `name', waited for or not; MACH_PORT_NULL, said where it
 * was to be waited for. */
mach_port_t		blk_find(mach_port_t name_server_port, const char *name,
				 int wait);

/* How long its blocks are and how many it has, by message. */
void			blk_ask_size(mach_port_t port, unsigned int *rec_size,
				     unsigned int *capacity);

#endif /* _BLK_PRIVATE_H_ */
