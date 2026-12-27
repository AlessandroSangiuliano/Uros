/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * ahci_ports -- an AHCI controller, its ports and their disks, over libdriver
 * (#914).
 *
 * What a module of chora needs of the device: the controller reset, every port
 * with a disk on it started and the disk identified, and commands given to a
 * disk, as many at a time as it holds, each slept for until the interrupt says
 * that it is over.  Whom the disks are for is the module's: its own threads in
 * ahci_probe, the holders of a queue in #966.
 *
 * Written from Serial ATA AHCI 1.3.1.  A section is named where it decides.
 */

#ifndef _AHCI_PORTS_H_
#define _AHCI_PORTS_H_

#include "libdriver.h"
#include "ahci.h"		/* the registers and what lies in memory */

#define AHCI_PAGE		4096u
#define AHCI_PAGES		PRDT_PER_SLOT	/* one command's, at the most */

struct ahci_hba;

struct ahci_port {
	struct ahci_hba		*hba;
	unsigned int		number;		/* the controller's, from 0 */

	uint64_t		sectors;	/* 0: no disk of ours here */
	unsigned int		sector_bytes;
	unsigned int		depth;		/* commands at a time */
	int			queued;		/* by native command queuing */
	int			dead;		/* it would not start again */
	char			model[41];
	char			serial[21];

	struct driver_commands	commands;
	struct driver_dma	lists;		/* the command list, and FISes */
	struct driver_dma	tables;		/* a command table for each slot */
	uint32_t		raised;		/* PxIS, taken by the handler */
	struct {
		uint32_t	is, tfd, serr;
	}			error;		/* the last fatal one's */
};

struct ahci_hba {
	struct driver		*d;
	volatile uint8_t	*regs;
	vm_size_t		size;
	uint32_t		cap;
	unsigned int		slots;
	unsigned int		n;		/* ports below, disk or none */
	struct ahci_port	port[AHCI_MAX_PORTS];
};

/*
 * Take the controller chora claimed: reset, its interrupt taken, and each port
 * with an ATA disk on it brought up.  How many disks, or -1, said.
 */
int		ahci_open(struct ahci_hba *h, struct driver *d);

/*
 * One command: `fis' as the disk is to have it, but for what names its slot, and
 * `bytes' to move to or from the pages at `pages', the device's addresses.
 * Slept for, `ms' at the most.  libdriver.h says what the answers are: after
 * KERN_OPERATION_TIMED_OUT the pages are the device's still.
 */
kern_return_t	ahci_command(struct ahci_port *p, struct ata_fis_h2d *fis,
			     const uint64_t *pages, unsigned int bytes, int write,
			     unsigned int ms);

/*
 * Read or write `sectors' from `lba' on.  KERN_INVALID_ARGUMENT for none, for
 * more than AHCI_PAGES hold, and for any past the disk's end.
 */
kern_return_t	ahci_move(struct ahci_port *p, uint64_t lba, unsigned int sectors,
			  const uint64_t *pages, int write, unsigned int ms);

/* For a test: the port's interrupts held back, or let come again. */
void		ahci_hold_interrupts(struct ahci_port *p, int held);

#endif /* _AHCI_PORTS_H_ */
