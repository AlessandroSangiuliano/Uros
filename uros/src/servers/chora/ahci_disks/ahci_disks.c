/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * ahci_disks -- a module of chora: the disks of an AHCI controller, each served by a queue
 * to whoever may have it (#965).  The controller is ahci/'s, and the windows, the buffers
 * and the rings are libdriver's (driver_disk.h).
 */

#include "ahci_ports.h"
#include "chora_module.h"
#include "driver_disk.h"

#include <string.h>

static struct ahci_hba		hba;
static struct driver_disk	disk[AHCI_MAX_PORTS];

static const struct driver_disk_ops	ops = {
	.write	= ahci_write_command,
	.whole	= ahci_moved_whole,
};

static int
ahci_disks_attach(struct driver *d)
{
	unsigned int	i;

	if (ahci_open(&hba, d) < 0)
		return -1;
	/* One with no disk is held all the same: refused, the HAL would start this module
	 * on it again and again. */
	for (i = 0; i < hba.n; i++) {
		struct ahci_port	*p = &hba.port[i];
		struct driver_disk	*k = &disk[i];

		if (p->sectors == 0)
			continue;
		k->ops = &ops;
		k->arg = p;
		k->commands = &p->commands;
		k->blocks = p->sectors;
		k->block_bytes = p->sector_bytes;
		k->segments = AHCI_PAGES;
		k->keeps_writes = p->keeps_writes;
		k->flush_alone = p->queued;
		memcpy(k->serial, p->serial, sizeof p->serial);
		driver_disk_serve(d, k);
	}
	return 0;
}

/* Any AHCI controller. */
CHORA_DRIVES(CHORA_DRIVES_PCI_CLASS(0x010601, 0xffffff));

const struct chora_module_ops ahci_disks_chora_ops = {
	.name		= "ahci_disks",
	.attach		= ahci_disks_attach,
	.serve		= driver_disks_demux,
	.serve_max	= DRIVER_DISKS_SERVE_MAX,
};
