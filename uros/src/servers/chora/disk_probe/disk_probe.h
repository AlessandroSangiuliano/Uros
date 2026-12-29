/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * disk_probe -- the questions that a probe asks of a disk driver, whatever the
 * disk is on (#914): ahci_probe's and virtio_blk_probe's.
 *
 * 🔴 THEY WRITE, SO A PROBE KNOWS ITS DISKS BY THEIR SERIAL NUMBERS.  Those are the
 * harness's to give (run-x86_64.sh --probe-disks), and a disk with any other is
 * left alone: every controller of the machine's that nobody else drives may be
 * given to a probe, the one with somebody's files on it among them.
 *
 * Each answers 1 where the driver did as it should, and 0, WRONG, with a line.
 */

#ifndef _DISK_PROBE_H_
#define _DISK_PROBE_H_

#include "libdriver.h"

#define PROBE_FAST_SERIAL	"UROS-PROBE-FAST"
#define PROBE_SLOW_SERIAL	"UROS-PROBE-SLOW"	/* a command a second */
#define PROBE_PAGE		4096u

struct probed_disk {
	struct driver		*d;
	void			*disk;		/* what the calls below take */
	struct driver_commands	*commands;
	uint64_t		sectors;
	unsigned int		sector_bytes;

	/* As ahci_move() and virtio_blk_move() are. */
	kern_return_t		(*move)(void *disk, uint64_t lba,
					unsigned int sectors,
					const uint64_t *pages, int write,
					unsigned int ms);
	/* A page read past the end, which move() would not give the device. */
	kern_return_t		(*read_past)(void *disk, const uint64_t *page,
					     unsigned int ms);
	/* Its interrupts held back, or let come again. */
	void			(*hold)(void *disk, int held);
	/* What it said of the last command that it did not carry out. */
	void			(*said)(void *disk, char *to, size_t len);
};

/* What opens a driver's controller and what closes it. */
struct probed_opening {
	struct driver		*d;
	void			*what;
	int			(*open)(void *what);	/* -1: refused */
	void			(*close)(void *what);
};

/*
 * Every way out of open() that a refusal makes, taken: with the first thing that
 * it asks libdriver for refused, then the second, until it opens whole, and
 * closed.  Nothing that it had may be kept.  Closed as this begins and ends.
 */
int	probe_gives_back(const struct probed_opening *o);

/* How many things the module has of libdriver's at this moment. */
unsigned int	probe_holds(const struct driver *d);

/* Eight threads write and read back, as many commands at a time as it holds. */
int	probe_many(const struct probed_disk *k);

/* The rest are one command at a time, into `page', a page of the device's. */
int	probe_held_back(const struct probed_disk *k, const uint64_t *page);
int	probe_refused(const struct probed_disk *k, const uint64_t *page);

/*
 * Of the slow disk, with two pages: how much of the second that a command takes
 * the thread that gave it runs for; and a command given less time than that.
 * After it the first page is the device's, until it is reset.
 */
int	probe_slow(const struct probed_disk *k, const uint64_t *pages);
int	probe_late(const struct probed_disk *k, const uint64_t *pages);

#endif /* _DISK_PROBE_H_ */
