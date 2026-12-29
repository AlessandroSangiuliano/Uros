/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * ahci_probe -- a test module of chora, for an AHCI controller with two disks of
 * its own on it: disk_probe's questions, asked of ahci_ports, which the module
 * that serves disks is made of too (#914, #966).  What it writes on, and what it
 * leaves alone, is in disk_probe.h.
 *
 * ⚠️ A test module: what it was asked to see and did not is a WRONG.  Its count of
 * the six questions is the last thing that it says of its disks.
 */

#include "ahci_ports.h"
#include "chora_module.h"
#include "disk_probe.h"

#include <stdio.h>
#include <string.h>

static struct ahci_hba	hba;

static int
open_hba(void *what)
{
	return ahci_open(&hba, what);
}

static void
close_hba(void *what)
{
	(void)what;
	ahci_close(&hba);
}

static kern_return_t
move(void *disk, uint64_t lba, unsigned int sectors, const uint64_t *pages,
     int write, unsigned int ms)
{
	return ahci_move(disk, lba, sectors, pages, write, ms);
}

/* ahci_move() refuses it by itself, so the disk is said to be longer. */
static kern_return_t
read_past(void *disk, const uint64_t *page, unsigned int ms)
{
	struct ahci_port	*p = disk;
	uint64_t		end = p->sectors;
	kern_return_t		kr;

	p->sectors += 1024;
	kr = ahci_move(p, end + 8, AHCI_PAGE / p->sector_bytes, page, 0, ms);
	p->sectors = end;
	return kr;
}

static void
hold(void *disk, int held)
{
	ahci_hold_interrupts(disk, held);
}

static void
said(void *disk, char *to, size_t len)
{
	const struct ahci_port	*p = disk;

	(void)snprintf(to, len, "PxIS 0x%08x and PxTFD 0x%08x",
		       (unsigned)p->error.is, (unsigned)p->error.tfd);
}

static struct ahci_port *
with_serial(const char *serial)
{
	unsigned int	i;

	for (i = 0; i < hba.n; i++)
		if (hba.port[i].sectors != 0 &&
		    strcmp(hba.port[i].serial, serial) == 0)
			return &hba.port[i];
	return NULL;
}

static struct probed_disk
probed(struct driver *d, struct ahci_port *p)
{
	return (struct probed_disk){
		.d = d, .disk = p, .commands = &p->commands,
		.sectors = p->sectors, .sector_bytes = p->sector_bytes,
		.move = move, .read_past = read_past, .hold = hold, .said = said,
	};
}

static int
ahci_probe_attach(struct driver *d)
{
	const struct probed_opening	opening = { d, d, open_hba, close_hba };
	struct ahci_port		*fast, *slow;
	struct probed_disk		k;
	struct driver_dma		buf;
	uint64_t			pages[2];
	int				disks = ahci_open(&hba, d), right = 0;

	if (disks > 0 && with_serial(PROBE_FAST_SERIAL) != NULL) {
		ahci_close(&hba);
		right = probe_gives_back(&opening);
		disks = ahci_open(&hba, d);
	}
	if (disks < 0) {
		driver_log(d, "WRONG -- the controller was not opened (#914)");
		return -1;
	}
	fast = with_serial(PROBE_FAST_SERIAL);
	slow = with_serial(PROBE_SLOW_SERIAL);
	if (fast == NULL && slow == NULL) {
		/* Held, idle, rather than refused: the HAL would start this module
		 * on it again and again. */
		driver_log(d, "%d disks here and none of the probe's: nothing was "
			   "read from them or written to them", disks);
		return 0;
	}
	if (fast == NULL || slow == NULL ||
	    driver_dma_alloc(d, 2 * AHCI_PAGE, &buf) != KERN_SUCCESS) {
		driver_log(d, "WRONG -- one of the probe's two disks, or memory for "
			   "it, is missing (#914)");
		ahci_close(&hba);
		return -1;
	}
	pages[0] = buf.device_addr;
	pages[1] = buf.device_addr + AHCI_PAGE;

	k = probed(d, fast);
	right += probe_many(&k) + probe_held_back(&k, pages)
		 + probe_refused(&k, pages);
	k = probed(d, slow);
	right += probe_slow(&k, pages) + probe_late(&k, pages);

	/* The slow disk was given up on in the middle of a read: its page may be
	 * written until the controller is reset, and is given back after that. */
	ahci_close(&hba);
	driver_dma_free(d, &buf);
	if (probe_holds(d) != 0) {
		driver_log(d, "WRONG -- closed, and %u things of its are kept "
			   "(#914)", probe_holds(d));
		right = 0;
	}
	/* And the module stays: refused, the HAL would start it again. */
	driver_log(d, "%d of 6 questions of its disks passed%s", right,
		   right == 6 ? "" : " -- WRONG");
	return 0;
}

/* Any AHCI controller. */
CHORA_DRIVES(CHORA_DRIVES_PCI_CLASS(0x010601, 0xffffff));

const struct chora_module_ops ahci_probe_chora_ops = {
	.name	= "ahci_probe",
	.attach	= ahci_probe_attach,
};
