/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * virtio_blk -- a virtio disk, over virtio_pci and libdriver (#914).
 *
 * What a module of chora needs of the disk: opened, what it is, and requests given
 * to it, as many at a time as its queue holds, each slept for until the interrupt
 * says that the device is done with it.  Whom the disk is for is the module's:
 * virtio_blk_probe's own threads, the holders of a queue in #966.
 *
 * Written from VIRTIO 1.4, Committee Specification 01, §5.2.
 */

#ifndef _VIRTIO_BLK_H_
#define _VIRTIO_BLK_H_

#include "virtio_pci.h"
#include "driver_disk.h"	/* struct driver_disk_command (#965) */

#define VIRTIO_BLK_PAGE		4096u
#define VIRTIO_BLK_PAGES	32u		/* one request's, at the most */
#define VIRTIO_BLK_SECTOR	512u		/* what a request counts in */

struct virtio_blk {
	struct virtio_pci	v;
	struct virtio_queue	q;
	struct driver_commands	commands;
	struct driver_dma	memory;		/* the queue, and each slot's */
	unsigned int		slots_at;	/* where the slots' part begins */
	int			indirect;	/* a slot's chain is in its part */
	unsigned int		pages;		/* a request's, at the most */

	uint64_t		sectors;	/* of sector_bytes each */
	unsigned int		sector_bytes;
	int			read_only;
	int			keeps_writes;	/* in a cache, until it is flushed */
	char			serial[21];
	uint8_t			status;		/* of the last that failed */
};

/* 1, the disk ready; or -1, said, and nothing that it asked for is kept. */
int		virtio_blk_open(struct virtio_blk *b, struct driver *d);

/* And let go of, no request of the caller's under way. */
void		virtio_blk_close(struct virtio_blk *b);

/*
 * One request of `type', from the device's sector `sector' of 512 bytes, with
 * `bytes' to move to or from the pages at `pages', the device's addresses.  Slept
 * for, `ms' at the most; libdriver.h says what the answers are.
 */
kern_return_t	virtio_blk_request(struct virtio_blk *b, uint32_t type,
				   uint64_t sector, const uint64_t *pages,
				   unsigned int bytes, unsigned int ms);

/*
 * Read or write `sectors' from `lba' on, of the disk's own size.
 * KERN_INVALID_ARGUMENT for none, for more than a request holds, and for any past
 * the end; KERN_NO_ACCESS for a write to a disk that is only read.
 */
kern_return_t	virtio_blk_move(struct virtio_blk *b, uint64_t lba,
				unsigned int sectors, const uint64_t *pages,
				int write, unsigned int ms);

/* A command of a disk that is served (#965), for driver_disk_ops: `arg' is the disk. */
int		virtio_blk_write_command(void *arg, unsigned int slot,
					 const struct driver_disk_command *c);

#define VIRTIO_BLK_T_IN		0
#define VIRTIO_BLK_T_OUT	1
#define VIRTIO_BLK_T_FLUSH	4
#define VIRTIO_BLK_T_GET_ID	8

#endif /* _VIRTIO_BLK_H_ */
