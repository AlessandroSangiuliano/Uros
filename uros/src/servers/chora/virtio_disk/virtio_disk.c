/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * virtio_disk -- a module of chora: a virtio disk, served by a queue to whoever may have it
 * (#965).  The disk is virtio/'s, and the windows, the buffers and the rings are
 * libdriver's (driver_disk.h).
 */

#include "chora_module.h"
#include "driver_disk.h"
#include "virtio_blk.h"

#include <string.h>

static struct virtio_blk	blk;
static struct driver_disk	disk;

static const struct driver_disk_ops	ops = { .write = virtio_blk_write_command };

static int
virtio_disk_attach(struct driver *d)
{
	if (virtio_blk_open(&blk, d) < 0)
		return -1;
	disk.ops = &ops;
	disk.arg = &blk;
	disk.commands = &blk.commands;
	disk.blocks = blk.sectors;
	disk.block_bytes = blk.sector_bytes;
	disk.segments = blk.pages;
	disk.read_only = blk.read_only;
	disk.keeps_writes = blk.keeps_writes;
	memcpy(disk.serial, blk.serial, sizeof blk.serial);
	driver_disk_serve(d, &disk);
	return 0;
}

/* A virtio disk by its modern interface: 1040h and what it is, 2 (§4.1.2); or 1001h, one
 * with the legacy interface beside it (§4.1.2.1), as QEMU's are unless they are told not. */
CHORA_DRIVES(CHORA_DRIVES_PCI_ID(0x1af4, 0x1042),
	     CHORA_DRIVES_PCI_ID(0x1af4, 0x1001));

const struct chora_module_ops virtio_disk_chora_ops = {
	.name		= "virtio_disk",
	.attach		= virtio_disk_attach,
	.serve		= driver_disks_demux,
	.serve_max	= DRIVER_DISKS_SERVE_MAX,
};
