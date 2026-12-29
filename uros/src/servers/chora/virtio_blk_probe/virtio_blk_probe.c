/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * virtio_blk_probe -- a test module of chora, for a virtio disk: disk_probe's
 * questions, asked of virtio_blk, which the module that serves such disks is made
 * of too (#914, #966).  A device is one disk, so the fast one and the slow one
 * have a task each, and each is asked what is asked of its kind.  What it writes
 * on, and what it leaves alone, is in disk_probe.h.
 *
 * ⚠️ A test module: what it was asked to see and did not is a WRONG.  Its count of
 * the questions is the last thing that it says of its disk.
 */

#include "virtio_blk.h"
#include "chora_module.h"
#include "disk_probe.h"

#include <stdio.h>
#include <string.h>

static struct virtio_blk	blk;

static int
open_blk(void *what)
{
	return virtio_blk_open(&blk, what);
}

static void
close_blk(void *what)
{
	(void)what;
	virtio_blk_close(&blk);
}

static kern_return_t
move(void *disk, uint64_t lba, unsigned int sectors, const uint64_t *pages,
     int write, unsigned int ms)
{
	return virtio_blk_move(disk, lba, sectors, pages, write, ms);
}

static kern_return_t
read_past(void *disk, const uint64_t *page, unsigned int ms)
{
	struct virtio_blk	*b = disk;

	return virtio_blk_request(b, VIRTIO_BLK_T_IN, (b->sectors + 8)
				  * (b->sector_bytes / VIRTIO_BLK_SECTOR), page,
				  VIRTIO_BLK_PAGE, ms);
}

static void
hold(void *disk, int held)
{
	virtio_queue_hold(&((struct virtio_blk *)disk)->q, held);
}

static void
said(void *disk, char *to, size_t len)
{
	(void)snprintf(to, len, "status %u",
		       (unsigned)((struct virtio_blk *)disk)->status);
}

static int
virtio_blk_probe_attach(struct driver *d)
{
	const struct probed_opening	opening = { d, d, open_blk, close_blk };
	struct probed_disk		k;
	struct driver_dma		buf;
	uint64_t			pages[2];
	int				fast, slow, right, of;

	if (virtio_blk_open(&blk, d) < 0) {
		driver_log(d, "WRONG -- the disk was not opened (#914)");
		return -1;
	}
	fast = strcmp(blk.serial, PROBE_FAST_SERIAL) == 0;
	slow = strcmp(blk.serial, PROBE_SLOW_SERIAL) == 0;
	if (!fast && !slow) {
		/* Held, idle, rather than refused: the HAL would start this module
		 * on it again and again. */
		driver_log(d, "a disk that is none of the probe's: nothing was read "
			   "from it or written to it");
		return 0;
	}
	virtio_blk_close(&blk);
	right = probe_gives_back(&opening);
	if (virtio_blk_open(&blk, d) < 0) {
		driver_log(d, "WRONG -- the disk was not opened again (#914)");
		return -1;
	}
	if (driver_dma_alloc(d, 2 * PROBE_PAGE, &buf) != KERN_SUCCESS) {
		driver_log(d, "WRONG -- no memory for the disk's answers (#914)");
		virtio_blk_close(&blk);
		return -1;
	}
	pages[0] = buf.device_addr;
	pages[1] = buf.device_addr + PROBE_PAGE;
	k = (struct probed_disk){
		.d = d, .disk = &blk, .commands = &blk.commands,
		.sectors = blk.sectors, .sector_bytes = blk.sector_bytes,
		.move = move, .read_past = read_past, .hold = hold, .said = said,
	};
	if (fast) {
		of = 4;
		right += probe_many(&k) + probe_held_back(&k, pages)
			 + probe_refused(&k, pages);
	} else {
		of = 3;
		right += probe_slow(&k, pages) + probe_late(&k, pages);
	}

	/* The slow disk was given up on in the middle of a read: its page may be
	 * written until the device is reset, and is given back after that. */
	virtio_blk_close(&blk);
	driver_dma_free(d, &buf);
	if (probe_holds(d) != 0) {
		driver_log(d, "WRONG -- closed, and %u things of its are kept "
			   "(#914)", probe_holds(d));
		right = 0;
	}
	/* And the module stays: refused, the HAL would start it again. */
	driver_log(d, "%d of %d questions of its disks passed%s", right, of,
		   right == of ? "" : " -- WRONG");
	return 0;
}

/* A virtio disk by the modern interface alone: 1040h and what it is, 2 (§4.1.2). */
CHORA_DRIVES(CHORA_DRIVES_PCI_ID(0x1af4, 0x1042));

const struct chora_module_ops virtio_blk_probe_chora_ops = {
	.name	= "virtio_blk_probe",
	.attach	= virtio_blk_probe_attach,
};
