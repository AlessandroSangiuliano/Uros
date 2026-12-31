/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * driver_disk.h -- a module's disks, served to whoever may have them (#965).
 *
 * A module that drives a disk says how large it is and how it is given a command, and
 * serves it: driver_disk_serve() from its attach(), and driver_disks_demux as its
 * serve().  The rest is here: the disk's partitions, by the table that is on it (#967), the
 * ports and names, the windows and who may have them, what each may ask, the buffers that
 * are lent, and the rings that requests and answers go by.  <blkq_types.h> and blkq.defs,
 * in libblk, say what a client sees.
 *
 *	A client's ring -> its window's thread: read, checked, given a slot, given to the
 *	device -> the interrupt's thread: over, answered on the other ring.
 */

#ifndef _DRIVER_DISK_H_
#define _DRIVER_DISK_H_

#include "libdriver.h"

#define DRIVER_DISK_SEGMENTS	32	/* of one command, at the most */

enum driver_disk_what {
	DRIVER_DISK_READ,
	DRIVER_DISK_WRITE,
	DRIVER_DISK_FLUSH		/* and none of what follows */
};

/* What a command is to do, all of it checked: blocks that the disk has. */
struct driver_disk_command {
	enum driver_disk_what	what;
	uint32_t		blocks;
	uint64_t		block;		/* the first, of the disk's own */
	uint32_t		bytes;
	unsigned int		segments;
	struct driver_segment	segment[DRIVER_DISK_SEGMENTS];
};

struct driver_disk_ops {
	/*
	 * Write the command where the device reads its number `slot', which is taken
	 * from the disk's `commands'; it is given to the device after this.  0 where the
	 * disk takes no command any more.
	 */
	int	(*write)(void *arg, unsigned int slot,
			 const struct driver_disk_command *c);
	/*
	 * The device says that it has carried it out: whether it moved all of it, where
	 * it says how much.  NULL where its word is all there is.
	 */
	int	(*whole)(void *arg, unsigned int slot,
			 const struct driver_disk_command *c);
};

struct driver_disk {
	/* What the module says. */
	const struct driver_disk_ops	*ops;
	void				*arg;
	struct driver_commands		*commands;
	uint64_t			blocks;
	uint32_t			block_bytes;
	unsigned int			segments;	/* of a command: 2 or more */
	int				read_only;
	int				keeps_writes;	/* in a cache, until a flush */
	int				flush_alone;	/* it takes no flush beside
							 * other commands */
	char				serial[24];

	/* And what is kept here. */
	struct driver_disk		*next;
	unsigned int			number;
	struct volume			*whole;		/* volumes.h; NULL: not served */
	uint64_t			said;		/* of its table, in the log */
};

/*
 * Serve it, once chora serves anything: from attach(), for each disk, which stays where
 * it is for as long as the task lives.
 */
void		driver_disk_serve(struct driver *d, struct driver_disk *k);

/* The module's serve(), and how large a message of it can be. */
boolean_t	driver_disks_demux(mach_msg_header_t *in, mach_msg_header_t *out);
#define DRIVER_DISKS_SERVE_MAX	512

/* chora's: its ports are served from now on, and what was asked for before is done. */
void		driver_disks_publish(struct driver *d);

#endif /* _DRIVER_DISK_H_ */
