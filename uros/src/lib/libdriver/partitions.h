/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * partitions.h -- which partitions a disk has, by the table that is on it (#967): a GPT,
 * or the four entries of an MBR (#418).
 *
 * Pure: the disk is read by a function of the caller's, and nothing is allocated, kept or
 * asked of a system, so that a driver and a test on the build machine read the same way.
 *
 * 🔴 ANYBODY MAY HAVE WRITTEN WHAT IS ON A DISK, and who reads it here programs a device's
 * DMA.  So a number of the table's is compared before it is used; the bytes that are
 * compared are the ones that are used, for the next time a disk may answer otherwise; and a
 * table that does not hold gives no partition.
 *
 * Nothing is ever written.  A GPT whose first copy is damaged is read by its second, and
 * is repaired by whoever has the disk to write.
 */

#ifndef _PARTITIONS_H_
#define _PARTITIONS_H_

#include <stdint.h>

/*
 * The type that a GPT gives to a partition of Uros's: what is of any other is somebody
 * else's.  ⚠️ It is on disks.  It never changes.
 */
#define PARTITION_TYPE_UROS	"7f12d6f7-a523-48bb-b52c-4902db1c0058"

#define PARTITIONS_MAX		128	/* in use in a table; one with more is not read */
#define PARTITIONS_READ_MAX	4096	/* bytes asked of the disk at a time */

#define PARTITION_ID_BYTES	37	/* a GUID as it is written, and a 0 */
#define PARTITION_NAME_BYTES	109	/* 36 units of UTF-16 as UTF-8, and a 0 */

struct partitions_disk {
	uint64_t	blocks;
	uint32_t	block_bytes;
	/*
	 * `bytes' of the disk, from `block' on, to `to': whole blocks, all of them on it,
	 * and PARTITIONS_READ_MAX at the most.  0, or not 0 where it did not answer.
	 */
	int		(*read)(void *arg, uint64_t block, void *to, uint32_t bytes);
	void		*arg;
};

struct partition {
	unsigned int	number;		/* of its entry in the table, from 1 */
	const char	*refused;	/* why it is not to be served, or NULL */
	uint64_t	first, last;	/* of its blocks; on the disk, unless refused */
	int		ours;		/* of PARTITION_TYPE_UROS */
	char		type[PARTITION_ID_BYTES];	/* a GUID; an MBR's, as 0x83 */
	char		id[PARTITION_ID_BYTES];		/* a GUID; an MBR's, as
							 * 1a2b3c4d-01; "": none */
	char		name[PARTITION_NAME_BYTES];	/* UTF-8; "": none, or not text */
};

enum partitions_table {
	PARTITIONS_NONE,		/* no table: the disk is one piece */
	PARTITIONS_MBR,
	PARTITIONS_GPT,
	PARTITIONS_WRONG,		/* there is one, and it does not hold */
	PARTITIONS_UNREAD		/* its first block could not be read */
};

struct partitions {
	enum partitions_table	table;
	/* Of a GPT, why its first copy does not hold, and why its second does not: NULL for
	 * the one that was read. */
	const char		*wrong[2];
	unsigned int		n;
	struct partition	p[PARTITIONS_MAX];	/* as the table has them */
	uint8_t			room[PARTITIONS_READ_MAX];
};

void	partitions_read(const struct partitions_disk *d, struct partitions *t);

#endif /* _PARTITIONS_H_ */
