/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * disk_test -- every disk that the drivers of this machine serve, read back at each boot
 * (#968).  block_device_server asked this of itself; here who asks is not who serves.
 *
 * It asks the HAL which driver has each storage controller, and finds the driver's disks by
 * the names that they have for their place, MODULE@BB:DD.F/N.  It reads each disk's table by
 * itself, an MBR or a GPT, and asks:
 *
 *   [1] that its first block ends as one with a table does, and that the disk is no smaller
 *       than what its table gives away;
 *   [2] that each partition of the table is served, of as many blocks, and that the first of
 *       them are the ones that the disk has where the table says;
 *   [3] that no two of those places hold the same: a driver that answered every read out of
 *       one buffer would have them so;
 *   [4] that an ext2, where a partition begins with one, is no larger than the partition:
 *       mke2fs wrote the one number and the table has the other.
 *
 * Where there is none it is not asked, and a read that lands elsewhere finds none either.  So
 * it says how many it found, and who made the disks knows how many there are: the harness
 * holds the one to the other (scripts/disks-attached.sh, #1125).
 *
 * And it says what a read costs.  It writes nothing, so it may be run where the disks are
 * somebody's; and there it is given the name of the one volume that this system is to write,
 * where it keeps its log (#915), and asks besides:
 *
 *   [5] that each partition that its table gives to another system is not opened to be
 *       written, and that no capability is had to write another's by where it is;
 *   [6] that the volume is served, and that somebody has it to write.
 */

#include <mach.h>
#include <mach/bootstrap.h>		/* bootstrap_ports() */
#include <mach/cap_name_hash.h>
#include <mach/cap_types.h>
#include <mach_init.h>			/* name_server_port */
#include <device/device_types.h>	/* D_READ_ONLY and the others */
#include <sa_mach.h>			/* printf_init() */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <servers/netname.h>
#include <servers/netname_wait.h>
#include <libcap.h>

#include "blk_queue.h"
#include "blkq.h"			/* blkq.defs's client half */
#include "chora.h"			/* chora.defs's */
#include "disk_use.h"
#include "hal.h"			/* hal.defs's */
#include "hal_device.h"			/* struct hal_device_info */

#define PAGE		4096u
#define THERE_MS	30000		/* for a driver, and for a partition, to be there */
#define DISKS_MAX	32		/* as many as a controller has ports */
#define PARTITIONS_MAX	32		/* that are asked about, of a disk */
#define PLACES_MAX	128
#define NAME_MAX_	80

static int		asked, passed;

/* The one volume that is to be written, where that is asked; and of the others how many are
 * another system's, and refused to be written. */
static const char	*log_volume;
static unsigned int	anothers, kept;
/* Of all the disks: the partitions read back, and those with an ext2. */
static unsigned int	read_back, with_ext2;

static void
arm(int ok)
{
	asked++;
	passed += ok != 0;
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	       (uint32_t)p[3] << 24;
}

static uint64_t
le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

/* ---- a disk, or a partition, by its name ---- */

/* Opened to be read, with a buffer of 32 KiB; `about' is what it says of itself. */
static kern_return_t
open_to_read(const char *name, uint32_t type, int ms, struct used *u,
	     struct blkq_about *about)
{
	mach_port_t	port = MACH_PORT_NULL, w = MACH_PORT_NULL;
	struct uros_cap	cap;
	kern_return_t	kr;

	memset(u, 0, sizeof *u);
	if (ms == 0)
		kr = netname_look_up(name_server_port, "", (char *)name, &port);
	else
		kr = netname_wait_for(name_server_port, name, ms, &port);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = cap_request(type, cap_name_hash(name), CAP_OP_BLK_READ, 0, &cap);
	if (kr == KERN_SUCCESS)
		kr = blkq_open(port, CAP_OP_BLK_READ, cap, &w);
	(void) mach_port_deallocate(mach_task_self(), port);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = use(w, 4, 8, u);
	if (kr == KERN_SUCCESS)
		*about = *blk_queue_about(u->q);
	else
		let_go(u);
	return kr;
}

/* ---- to be written ---- */

/* What an open to write is answered, with a capability for `ops' of it; `cap' is what
 * cap_server says. */
static kern_return_t
open_to_write(const char *name, uint64_t ops, kern_return_t *cap_kr)
{
	mach_port_t	port = MACH_PORT_NULL, w = MACH_PORT_NULL;
	struct uros_cap	cap;
	kern_return_t	kr;

	kr = netname_look_up(name_server_port, "", (char *)name, &port);
	*cap_kr = cap_request(RESOURCE_VOLUME, cap_name_hash(name), ops, 0, &cap);
	if (kr == KERN_SUCCESS && *cap_kr == KERN_SUCCESS)
		kr = blkq_open(port, CAP_OP_BLK_WRITE, cap, &w);
	else if (kr == KERN_SUCCESS)
		kr = *cap_kr;
	if (w != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), w);
	if (port != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), port);
	return kr;
}

#define TO_WRITE	(CAP_OP_VOLUME_READ | CAP_OP_VOLUME_WRITE)

/* A partition, by where it is: another system's is not to be written by whoever has no more
 * than any of this one's, nor is there more to be had. */
static void
not_to_be_written(const char *name, const struct blkq_about *was)
{
	kern_return_t	cap, more, kr;

	if (was->is != BLKQ_ANOTHERS_VOLUME)
		return;
	anothers++;
	kr = open_to_write(name, TO_WRITE, &cap);
	(void) open_to_write(name, TO_WRITE | CAP_OP_VOLUME_OTHERS, &more);
	kept += kr == D_READ_ONLY && more != KERN_SUCCESS;
	printf("disk_test:   %s, another system's: opened to write 0x%x, a capability to "
	       "write another's 0x%x\n", name, kr, more);
}

static void
ask_the_log(void)
{
	mach_port_t	port = MACH_PORT_NULL;
	kern_return_t	cap = KERN_FAILURE, kr;
	int		ok;

	arm(kept == anothers);
	printf("disk_test: [5] of %u partitions that are another system's, %u are not to be "
	       "written by who asks%s\n", anothers, kept, kept == anothers ? "" : " -- WRONG");
	/* The file system on it is served once its server has it. */
	kr = netname_wait_mount_for(name_server_port, "/log", THERE_MS, &port);
	if (kr == KERN_SUCCESS) {
		(void) mach_port_deallocate(mach_task_self(), port);
		kr = open_to_write(log_volume, TO_WRITE | CAP_OP_VOLUME_OTHERS, &cap);
	}
	ok = cap == KERN_SUCCESS && kr == D_ALREADY_OPEN;
	arm(ok);
	printf("disk_test: [6] \"%s\", with /log on it: a capability to write it 0x%x, and "
	       "opened with that 0x%x, where %u says that somebody has it to write%s\n",
	       log_volume, cap, kr, D_ALREADY_OPEN, ok ? "" : " -- WRONG");
}

/* ---- the table, read here and not asked for ---- */

struct entry {
	unsigned int	number;
	uint64_t	first, blocks;
};

/*
 * What the disk's table gives away: how many entries, or -1 where it could not be read.  An
 * MBR's first four alone, and of those no container of others.
 */
static int
table_of(struct used *u, uint32_t block, struct entry *e, const char **kind)
{
	const uint8_t	*p = u->b.va;
	uint64_t	at;
	uint32_t	size, of;
	unsigned int	i;
	int		n = 0;

	*kind = "no table";
	if (one(u, BLK_READ, 0, block, 0) != KERN_SUCCESS)
		return -1;
	if (p[510] != 0x55 || p[511] != 0xaa)
		return 0;
	if (p[446 + 4] != 0xee) {
		*kind = "an MBR";
		for (i = 0; i < 4; i++) {
			const uint8_t	*q = p + 446 + 16 * i;

			if (le32(q + 12) == 0 || q[4] == 0 || q[4] == 0x05 ||
			    q[4] == 0x0f || q[4] == 0x85)
				continue;
			e[n++] = (struct entry){ i + 1, le32(q + 8), le32(q + 12) };
		}
		return n;
	}
	*kind = "a GPT";
	if (one(u, BLK_READ, 1, block, 0) != KERN_SUCCESS || memcmp(p, "EFI PART", 8) != 0)
		return -1;
	at = le64(p + 72);
	of = le32(p + 80);
	size = le32(p + 84);
	if (size < 128 || size > PAGE || of > 4096)
		return -1;
	for (i = 0; i < of && n < PARTITIONS_MAX; i++) {
		const uint64_t	byte = (uint64_t)i * size;
		const uint8_t	*q = p + byte % block;

		if (byte % block == 0 &&
		    one(u, BLK_READ, at + byte / block, block, 0) != KERN_SUCCESS)
			return -1;
		if (byte % block + 48 > block || (le64(q) | le64(q + 8)) == 0)
			continue;
		e[n++] = (struct entry){ i + 1, le64(q + 32),
					 le64(q + 40) - le64(q + 32) + 1 };
	}
	return n;
}

/* ---- what each place holds ---- */

static struct place {
	uint64_t	sum;
	char		name[NAME_MAX_];
} places[PLACES_MAX];
static unsigned int	n_places, alike;

/* The page that a place begins with, against all those before it.  One of zeros is like
 * any other, and says nothing. */
static void
place_holds(const char *name, const uint8_t *p)
{
	uint64_t	sum = 14695981039346656037ull;
	unsigned int	i, any = 0;

	for (i = 0; i < PAGE; i++) {
		sum = (sum ^ p[i]) * 1099511628211ull;
		any |= p[i];
	}
	if (!any || n_places == PLACES_MAX)
		return;
	for (i = 0; i < n_places; i++)
		if (places[i].sum == sum) {
			alike++;
			printf("disk_test:   %s and %s begin with the same bytes\n",
			       places[i].name, name);
		}
	places[n_places].sum = sum;
	strlcpy(places[n_places].name, name, sizeof places[0].name);
	n_places++;
}

/* An ext2's size in bytes by its superblock, with its label; 0 where there is none. */
static uint64_t
ext2_in(const uint8_t *p, char label[17])
{
	const uint8_t	*sb = p + 1024;
	unsigned int	i;

	if (sb[56] != 0x53 || sb[57] != 0xef || le32(sb + 24) > 6)
		return 0;
	for (i = 0; i < 16; i++)
		label[i] = sb[120 + i] >= ' ' && sb[120 + i] < 0x7f ? (char)sb[120 + i] : 0;
	label[16] = '\0';
	return (uint64_t)le32(sb + 4) * (1024u << le32(sb + 24));
}

/* ---- and what it costs ---- */

#define ROUNDS		64u
#define ROUND_BYTES	32768u

/* The same 2 MiB over and over: what the machine takes, and not the medium. */
static void
cost(const char *name, struct used *u, const struct blkq_about *about)
{
	const uint32_t	blocks = ROUND_BYTES / about->block_bytes;
	int64_t		each[ROUNDS], t;
	unsigned int	i, j;

	if (about->blocks < blocks || about->most_bytes < ROUND_BYTES)
		return;
	for (i = 0; i < 8; i++)
		(void) one(u, BLK_READ, i * blocks % (about->blocks - blocks + 1),
			   ROUND_BYTES, 0);
	for (i = 0; i < ROUNDS; i++) {
		t = now_us();
		if (one(u, BLK_READ, i * blocks % (about->blocks - blocks + 1),
			ROUND_BYTES, 0) != KERN_SUCCESS)
			return;
		t = now_us() - t;
		for (j = i; j > 0 && each[j - 1] > t; j--)
			each[j] = each[j - 1];
		each[j] = t;
	}
	printf("disk_test: %s: %u reads of 32 KiB, one at a time: the median %lld us, the "
	       "quickest %lld\n", name, ROUNDS, (long long)each[ROUNDS / 2],
	       (long long)each[0]);
}

/* ---- a disk ---- */

#define SAME_TRIES	50

/*
 * Whether a partition begins with what the disk has in its place; its page is left in its
 * buffer.  Two reads are two moments, and ext_server, as it mounts a file system, writes its
 * superblock in that page (#290).  So where they differ the partition is read again: what is
 * as it was is not on the disk, and what has changed meanwhile is asked again.
 */
static int
as_on_the_disk(struct used *part, struct used *disk, uint64_t first)
{
	const uint8_t	*p = part->b.va;
	unsigned int	i;

	for (i = 0; i < SAME_TRIES; i++) {
		if (one(part, BLK_READ, 0, PAGE, 0) != KERN_SUCCESS ||
		    one(disk, BLK_READ, first, PAGE, 0) != KERN_SUCCESS)
			return 0;
		if (memcmp(p, disk->b.va, PAGE) == 0)
			return 1;
		if (one(part, BLK_READ, 0, PAGE, PAGE) != KERN_SUCCESS ||
		    memcmp(p, p + PAGE, PAGE) == 0)
			return 0;
		rest(20);
	}
	return 0;
}

/* Whether there is a disk of that name. */
static int
ask_disk(const char *name)
{
	static struct entry	e[PARTITIONS_MAX];
	struct blkq_about	is;
	struct used		disk, part;
	const char		*kind;
	kern_return_t		kr;
	unsigned int		served = 0, sized = 0, there = 0, ext2 = 0, fits = 0;
	uint64_t		end = 0;
	int			n, i, ok;

	kr = open_to_read(name, RESOURCE_BLK_DEVICE, 0, &disk, &is);
	if (kr == NETNAME_NOT_CHECKED_IN)
		return 0;
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("disk_test: [1] %s was not opened to be read: 0x%x -- WRONG\n", name,
		       kr);
		return 1;
	}
	n = table_of(&disk, is.block_bytes, e, &kind);
	for (i = 0; i < n; i++)
		if (e[i].first + e[i].blocks > end)
			end = e[i].first + e[i].blocks;
	ok = n > 0 && end <= is.blocks;
	if (n == 0)
		printf("disk_test: [1] %s NOT ASKED -- there is no table on it: %llu blocks of "
		       "%u bytes\n", name, (unsigned long long)is.blocks, is.block_bytes);
	else {
		arm(ok);
		printf("disk_test: [1] %s: %llu blocks of %u bytes, and %s with %d "
		       "partition(s), the last of which ends at %llu%s\n", name,
		       (unsigned long long)is.blocks, is.block_bytes, kind, n,
		       (unsigned long long)end, ok ? "" : " -- WRONG");
	}
	if (one(&disk, BLK_READ, 0, PAGE, 0) == KERN_SUCCESS)
		place_holds(name, disk.b.va);
	for (i = 0; i < n; i++) {
		char			of[NAME_MAX_], label[17] = "";
		struct blkq_about	was;
		uint64_t		bytes;

		(void) snprintf(of, sizeof of, "%s/%u", name, e[i].number);
		kr = open_to_read(of, RESOURCE_VOLUME, THERE_MS, &part, &was);
		if (kr != KERN_SUCCESS) {
			printf("disk_test:   %s, which the table has, was not opened: "
			       "0x%x\n", of, kr);
			continue;
		}
		served++;
		sized += was.blocks == e[i].blocks;
		if (e[i].blocks * is.block_bytes >= PAGE)
			there += as_on_the_disk(&part, &disk, e[i].first);
		place_holds(of, part.b.va);
		bytes = ext2_in(part.b.va, label);
		if (bytes != 0) {
			ext2++;
			fits += bytes <= e[i].blocks * is.block_bytes;
			printf("disk_test:   %s has an ext2 of %llu KiB in %llu, \"%s\"\n",
			       of, (unsigned long long)bytes / 1024,
			       (unsigned long long)e[i].blocks * is.block_bytes / 1024,
			       label);
		}
		let_go(&part);
		if (log_volume != NULL)
			not_to_be_written(of, &was);
	}
	if (n > 0) {
		ok = served == (unsigned)n && sized == served && there == served;
		arm(ok);
		printf("disk_test: [2] %s: %u of %d partitions are served, %u as long as the "
		       "table says and %u with the bytes that the disk has there%s\n", name,
		       served, n, sized, there, ok ? "" : " -- WRONG");
	}
	if (ext2 > 0) {
		arm(fits == ext2);
		printf("disk_test: [4] %s: %u of its %u ext2 are no larger than their "
		       "partitions%s\n", name, fits, ext2, fits == ext2 ? "" : " -- WRONG");
	}
	read_back += served;
	with_ext2 += ext2;
	cost(name, &disk, &is);
	let_go(&disk);
	return 1;
}

/* ---- a controller ---- */

/*
 * How many disks its driver serves, once it serves: chora answers on its control port when
 * the names of its disks are out.  -1 where no driver has it.
 */
static int
ask_controller(mach_port_t hal, const struct hal_device_info *dev)
{
	urmach_task_name_data_t	driver = "";
	mach_msg_type_number_t	len = sizeof driver;
	mach_port_t		control = MACH_PORT_NULL;
	module_name_t		module;
	mach_msg_type_number_t	n = sizeof module;
	unsigned int		bdf, i;
	char			name[NAME_MAX_];
	kern_return_t		kr;
	int			disks = 0, state = HAL_DRIVER_NONE, starts = 0;

	kr = hal_get_driver_state(hal, dev->bus, dev->slot, dev->func, &state, &starts);
	if (kr != KERN_SUCCESS || state == HAL_DRIVER_NONE) {
		printf("disk_test: %02x:%02x.%x, of class %06x, NOT ASKED -- no driver of "
		       "the HAL's has it\n", dev->bus, dev->slot, dev->func,
		       dev->class_rev >> 8);
		return -1;
	}
	/* Its task has the name that its disks have, from when it runs. */
	for (i = 0; i < THERE_MS / 20 && strchr(driver, '@') == NULL; i++) {
		if (i != 0)
			rest(20);
		len = sizeof driver;
		(void) hal_get_device_driver(hal, dev->bus, dev->slot, dev->func, driver,
					     &len);
	}
	kr = netname_wait_for(name_server_port, driver, THERE_MS, &control);
	if (kr == KERN_SUCCESS)
		kr = chora_status(control, module, &n, &bdf);
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("disk_test: [1] %s, the driver of %02x:%02x.%x, does not answer: 0x%x "
		       "-- WRONG\n", driver, dev->bus, dev->slot, dev->func, kr);
		return 0;
	}
	(void) mach_port_deallocate(mach_task_self(), control);
	for (i = 0; i < DISKS_MAX; i++) {
		(void) snprintf(name, sizeof name, "%s/%u", driver, i);
		disks += ask_disk(name);
	}
	printf("disk_test: %s serves %d disk(s)\n", driver, disks);
	return disks;
}

int
main(int argc, char **argv)
{
	mach_port_t		host = MACH_PORT_NULL, wired, paged, security;
	mach_port_t		hal = MACH_PORT_NULL;
	struct hal_device_info	*dev;
	vm_offset_t		buf = 0;
	mach_msg_type_number_t	bytes = 0;
	unsigned int		n = 0, i;
	int			disks = 0, controllers = 0, d;

	if (bootstrap_ports(bootstrap_port, &host, &master, &wired, &paged, &security)
	    != KERN_SUCCESS)
		return 1;
	printf_init(master);
	printf("disk_test: started\n");
	if (argc > 1)
		log_volume = argv[1];
	if (netname_wait_for(name_server_port, "hal", THERE_MS, &hal) != KERN_SUCCESS ||
	    hal_list_devices(hal, &buf, &bytes, &n) != KERN_SUCCESS) {
		printf("disk_test: no HAL to ask -- WRONG\n");
		printf("disk_test: 0 of 1 arms passed -- WRONG\n");
		return 1;
	}
	dev = (struct hal_device_info *)buf;
	for (i = 0; i < n && (i + 1) * sizeof *dev <= bytes; i++) {
		if (dev[i].class_rev >> 24 != 0x01)
			continue;
		d = ask_controller(hal, &dev[i]);
		controllers += d >= 0;
		disks += d > 0 ? d : 0;
	}
	if (n_places > 1) {
		arm(alike == 0);
		printf("disk_test: [3] of %u places that begin with anything, %u begin as "
		       "another does%s\n", n_places, alike, alike == 0 ? "" : " -- WRONG");
	}
	if (log_volume != NULL)
		ask_the_log();
	if (disks == 0)
		printf("disk_test: NOT ASKED -- %d storage controller(s) with a driver, and no "
		       "disk\n", controllers);
	else
		printf("disk_test: read back %u partition(s), %u with an ext2 file system "
		       "(#1125)\n", read_back, with_ext2);
	printf("disk_test: %d disk(s) of %d controller(s): %d of %d arms passed%s\n", disks,
	       controllers, passed, asked, passed == asked ? "" : " -- WRONG");
	return 0;
}
