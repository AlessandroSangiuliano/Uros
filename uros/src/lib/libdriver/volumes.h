/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * volumes.h -- between disk.c, which gives windows, and volumes.c, which says on what
 * (#967).  No module includes it.
 */

#ifndef _VOLUMES_H_
#define _VOLUMES_H_

#include "driver_disk.h"

/* How a volume is found: by where it is, and by what its disk and its table say of it. */
enum { BY_PLACE, BY_SERIAL, BY_ID, BY_NAME, VOLUME_NAMES };

#define VOLUME_NAME_MAX		80	/* netname_name_t's */

/*
 * Blocks of a disk that may be opened: all of them, or a partition.
 */
struct volume {
	struct volume		*next;		/* of all the disks of this task */
	struct driver_disk	*disk;
	unsigned int		number;		/* of its entry in the table; 0: the whole */
	uint64_t		first, blocks;	/* of the disk's */
	int			ours;		/* the table says that it is Uros's */
	mach_port_t		port;
	struct volume_name {
		char		is[VOLUME_NAME_MAX];	/* "": it has none */
		uint64_t	id;		/* a capability's, for it */
		int		out;		/* it is found by it; */
		int		said;		/* or why it is not is in the log */
	}			name[VOLUME_NAMES];
};

/*
 * All of it chora's control thread's.  make(): the disks', once, before anything is served.
 * again(): the table of `k' may have been written; whoever had a partition that is no more
 * where it was has lost it.
 */
void		volumes_make(struct driver *d, struct driver_disk *disks);
void		volumes_again(struct driver_disk *k);
struct volume	*volume_of(mach_port_t port);

/* disk.c's: every window on it ends. */
void		windows_end_on(const struct volume *v);

#endif /* _VOLUMES_H_ */
