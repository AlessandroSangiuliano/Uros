/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * volume_test -- the partitions of chora's disks (#967): by what names they are found, who may
 * have what of one, and what becomes of them when their table is written again or their
 * driver ends.
 *
 * It asks the six disks of run-x86_64.sh --volume-disks, which scripts/volume_disks.py makes
 * and describes, three of an AHCI controller's and three of virtio's:
 *
 *   [1] each name of a partition leads to it, and to one port;
 *   [2] its window ends where it does, and nothing is written past it;
 *   [3] it is opened by a capability of its own kind, and its disk by one of a disk's;
 *   [4] another system's is read, and written by nobody whose manifest does not say so of
 *       that one;
 *   [5] one at a time has a block to write, by its partition or by the disk;
 *   [6] one that is let go of with writes under way is opened again once they are over;
 *   [7] a GPT is read by its second copy, an MBR is read, and of one that does not hold
 *       nothing is served;
 *   [8] a name that two of a driver's have is neither's, and one that two drivers' have is
 *       the first's;
 *   [9] a table that is written again is read again: a partition that is as it was keeps its
 *       port and its windows, and one that is not loses them;
 *  [10] a driver that is stopped and started again serves the same names;
 *  [11] what libblk has open is that partition or none: where its driver has gone, and its name
 *       is another's by then, nothing is written on that one (#968).
 *
 * What it must not write, and what it does, the harness compares afterwards with the disks
 * as they were.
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
#include <servers/netname_defs.h>
#include <servers/netname_wait.h>
#include <libcap.h>

#include "blk.h"			/* [11], and blk_queue.h's own beside it */
#include "blk_queue.h"
#include "blkq.h"			/* blkq.defs's client half */
#include "disk_use.h"
#include "hal.h"			/* hal.defs's */

#define PAGE		4096u
#define SECTOR		512u
#define READ		((uint32_t)CAP_OP_VOLUME_READ)
#define ALL		((uint32_t)(CAP_OP_VOLUME_READ | CAP_OP_VOLUME_WRITE))
#define THERE_MS	10000		/* for a name to be there */

#define ID(which)	"partuuid:96700000-0000-4000-8000-0000000000" which
#define WROTE		"volume_test wrote here"

static int	asked, passed;

static void
arm(int ok)
{
	asked++;
	passed += ok != 0;
}

/* ---- by name ---- */

/* The port of a name that is there, or is about to be. */
static mach_port_t
port_of(const char *name)
{
	mach_port_t	port = MACH_PORT_NULL;

	(void) netname_wait_for(name_server_port, name, THERE_MS, &port);
	return port;
}

/* And whether one is there now. */
static int
is_there(const char *name)
{
	mach_port_t	port = MACH_PORT_NULL;

	if (netname_look_up(name_server_port, "", (char *)name, &port) != NETNAME_SUCCESS)
		return 0;
	(void) mach_port_deallocate(mach_task_self(), port);
	return 1;
}

/* The capability that the last volume was opened by. */
static uint64_t	last_cap;

/* `name' opened for `ops' by a capability of `type' for `as', that allows `held'. */
static kern_return_t
open_by(const char *name, uint32_t type, const char *as, uint32_t ops, uint64_t held,
	mach_port_t *w)
{
	mach_port_t	port = port_of(name);
	struct uros_cap	cap;
	kern_return_t	kr;

	*w = MACH_PORT_NULL;
	if (port == MACH_PORT_NULL)
		return D_NO_SUCH_DEVICE;
	kr = cap_request(type, cap_name_hash(as), held, 0, &cap);
	if (kr == KERN_SUCCESS) {
		last_cap = cap.cap_id;
		kr = blkq_open(port, ops, cap, w);
	}
	(void) mach_port_deallocate(mach_task_self(), port);
	return kr;
}

static kern_return_t
open_volume(const char *name, uint32_t ops, mach_port_t *w)
{
	return open_by(name, RESOURCE_VOLUME, name, ops, ops, w);
}

static kern_return_t
open_disk(const char *name, uint32_t ops, mach_port_t *w)
{
	return open_by(name, RESOURCE_BLK_DEVICE, name, ops, ops, w);
}

static void
give_up(mach_port_t *w)
{
	if (*w != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), *w);
	*w = MACH_PORT_NULL;
}

/* Whether block `at' of the window begins with `text'. */
static int
reads(struct used *u, uint64_t at, const char *text)
{
	memset(u->b.va, 0, SECTOR);
	return one(u, BLK_READ, at, SECTOR, 0) == KERN_SUCCESS &&
	       memcmp(u->b.va, text, strlen(text)) == 0;
}

/* And whether the first block of the volume of that name does. */
static int
begins(const char *name, const char *text)
{
	struct used	u;
	mach_port_t	w;
	int		is = 0;

	memset(&u, 0, sizeof u);
	if (open_volume(name, READ, &w) == KERN_SUCCESS &&
	    use(w, 4, 1, &u) == KERN_SUCCESS)
		is = reads(&u, 0, text);
	let_go(&u);
	return is;
}

/* ---- [1] ---- */

static void
by_each_name(void)
{
	/* The place is where the harness puts the controller. */
	static const char *const	name[] = { "part:uros", ID("a3"), "serial:UROS-VA/3",
						   "ahci_disks@00:18.0/0/3" };
	mach_port_t		port[4];
	struct blkq_about	is;
	unsigned int		i, same = 0, right = 0, ok;

	for (i = 0; i < 4; i++) {
		port[i] = port_of(name[i]);
		same += port[i] != MACH_PORT_NULL && port[i] == port[0];
		right += begins(name[i], "A/3 first");
	}
	memset(&is, 0, sizeof is);
	(void) blkq_about(port[0], &is);
	ok = same == 4 && right == 4 && is.is == BLKQ_UROS_VOLUME && is.blocks == 8192 &&
	     is.block_bytes == SECTOR;
	arm(ok);
	printf("volume_test: [1] by four names, one port %u times and the partition's first "
	       "block %u; of %llu blocks, %s%s\n", same, right,
	       (unsigned long long)is.blocks, is.is == BLKQ_UROS_VOLUME ? "Uros's"
	       : "somebody else's, or a disk", ok ? "" : " -- WRONG");
	for (i = 0; i < 4; i++)
		give_up(&port[i]);
}

/* ---- [2] ---- */

static void
its_ends(void)
{
	/* A/3 has blocks 12288 to 20479 of the disk's. */
	static const struct { uint64_t block; uint32_t blocks; } past[] = {
		{ 8192, 1 }, { 8191, 2 }, { 8185, 8 }, { ~(uint64_t)0, 1 },
		{ ~(uint64_t)0, 8 }, { (uint64_t)0 - 12288, 1 }, { (uint64_t)0 - 8192, 8 },
		{ (uint64_t)1 << 55, 8 }, { (uint64_t)1 << 63, 1 },
	};
	const unsigned int	n = sizeof past / sizeof past[0];
	struct used		u;
	mach_port_t		w;
	unsigned int		i, refused = 0;
	kern_return_t		kr, wrote = KERN_FAILURE;
	int			first = 0, last = 0, next, ok;

	memset(&u, 0, sizeof u);
	kr = open_volume("part:uros", ALL, &w);
	if (kr == KERN_SUCCESS)
		kr = use(w, 4, 1, &u);
	if (kr == KERN_SUCCESS) {
		first = reads(&u, 0, "A/3 first");
		last = reads(&u, 8191, "A/3 last");
		memset(u.b.va, 'X', PAGE);
		for (i = 0; i < n; i++)
			refused += one(&u, i % 2 ? BLK_WRITE : BLK_READ, past[i].block,
				       past[i].blocks * SECTOR, 0) == D_INVALID_RECNUM;
		memset(u.b.va, 0, SECTOR);
		memcpy(u.b.va, WROTE, sizeof WROTE - 1);
		wrote = one(&u, BLK_WRITE, 8191, SECTOR, 0);
		if (wrote == KERN_SUCCESS)
			wrote = one(&u, BLK_FLUSH, 0, 0, 0);
	}
	let_go(&u);
	next = begins("part:next", "A/4 first");
	ok = kr == KERN_SUCCESS && first && last && refused == n && wrote == KERN_SUCCESS &&
	     next;
	arm(ok);
	printf("volume_test: [2] opened 0x%x, its first block and last are %s; %u requests of "
	       "%u past its end refused; its last written 0x%x, the first of the next is %s%s\n",
	       kr, first && last ? "its own" : "not its own",
	       refused, n, wrote, next ? "as it was" : "not what it was",
	       ok ? "" : " -- WRONG");
}

/* ---- [3] ---- */

static void
by_its_kind(void)
{
	mach_port_t	w[4];
	kern_return_t	disks, volumes, others, own;
	int		ok, i;

	disks = open_by("part:uros", RESOURCE_BLK_DEVICE, "part:uros", READ, READ, &w[0]);
	volumes = open_by("serial:UROS-VA", RESOURCE_VOLUME, "serial:UROS-VA", READ, READ,
			  &w[1]);
	others = open_by("part:uros", RESOURCE_VOLUME, "part:next", READ, READ, &w[2]);
	own = open_disk("serial:UROS-VA", READ, &w[3]);
	ok = disks == KERN_NO_ACCESS && volumes == KERN_NO_ACCESS &&
	     others == KERN_NO_ACCESS && own == KERN_SUCCESS;
	arm(ok);
	printf("volume_test: [3] a partition by a disk's capability 0x%x, a disk by a "
	       "partition's 0x%x, a partition by another's 0x%x, and a disk by its own 0x%x%s\n",
	       disks, volumes, others, own, ok ? "" : " -- WRONG");
	for (i = 0; i < 4; i++)
		give_up(&w[i]);
}

/* ---- [4] ---- */

static void
of_another_system(void)
{
	static const char *const	of[] = { "part:root", ID("a1"),
						 "partuuid:1a2b3c4d-01", "serial:UROS-VC/2" };
	mach_port_t	w = MACH_PORT_NULL, port;
	struct uros_cap	cap;
	struct used	u;
	struct blkq_about is;
	unsigned int	i, read = 0, only = 0, theirs = 0, none = 0;
	kern_return_t	kr;
	int		ok;

	for (i = 0; i < 4; i++) {
		read += open_volume(of[i], READ, &w) == KERN_SUCCESS;
		give_up(&w);
		only += open_volume(of[i], ALL, &w) == D_READ_ONLY;
		give_up(&w);
		/* What would let it be written, this task's manifest gives of one alone. */
		none += cap_request(RESOURCE_VOLUME, cap_name_hash(of[i]),
				    ALL | CAP_OP_VOLUME_OTHERS, 0, &cap) != KERN_SUCCESS;
		memset(&is, 0, sizeof is);
		port = port_of(of[i]);
		(void) blkq_about(port, &is);
		theirs += is.is == BLKQ_ANOTHERS_VOLUME;
		give_up(&port);
	}
	memset(&u, 0, sizeof u);
	kr = open_by(ID("a8"), RESOURCE_VOLUME, ID("a8"), ALL, ALL | CAP_OP_VOLUME_OTHERS,
		     &w);
	if (kr == KERN_SUCCESS)
		kr = use(w, 4, 1, &u);
	if (kr == KERN_SUCCESS) {
		memset(u.b.va, 0, SECTOR);
		memcpy(u.b.va, WROTE, sizeof WROTE - 1);
		kr = one(&u, BLK_WRITE, 0, SECTOR, 0);
		if (kr == KERN_SUCCESS)
			kr = one(&u, BLK_FLUSH, 0, 0, 0);
	}
	let_go(&u);
	ok = theirs == 4 && read == 4 && only == 4 && none == 4 && kr == KERN_SUCCESS;
	arm(ok);
	printf("volume_test: [4] of 4 partitions of other systems %u are said to be, %u read, "
	       "%u refused to be written, %u with no capability for that; the one that the "
	       "manifest names is written 0x%x%s\n", theirs, read, only, none, kr,
	       ok ? "" : " -- WRONG");
}

/* ---- [5] ---- */

static void
one_writer(void)
{
	mach_port_t	w[9] = { 0 };
	kern_return_t	k[11];
	mach_port_t	before = port_of("part:uros"), after;
	int		ok, i;

	k[0] = open_volume("part:uros", ALL, &w[0]);
	k[1] = open_volume(ID("a3"), ALL, &w[1]);	/* the same one */
	k[2] = open_volume("part:uros", READ, &w[1]);
	k[3] = open_disk("serial:UROS-VA", ALL, &w[2]);
	k[4] = open_disk("serial:UROS-VA", READ, &w[2]);
	k[5] = open_volume("part:next", ALL, &w[3]);
	for (i = 0; i < 4; i++)
		give_up(&w[i]);
	k[6] = open_disk("serial:UROS-VA", ALL, &w[4]);
	k[7] = open_volume("part:next", ALL, &w[5]);
	k[8] = open_volume("part:next", READ, &w[6]);
	for (i = 4; i < 7; i++)
		give_up(&w[i]);
	k[9] = open_volume("part:next", ALL, &w[7]);
	/* Who had it has it by nothing any more, though it holds the window still. */
	(void) cap_revoke(last_cap);
	k[10] = open_volume("part:next", ALL, &w[8]);
	give_up(&w[7]);
	give_up(&w[8]);
	after = port_of("part:uros");
	ok = k[0] == KERN_SUCCESS && k[1] == D_ALREADY_OPEN && k[2] == KERN_SUCCESS &&
	     k[3] == D_ALREADY_OPEN && k[4] == KERN_SUCCESS && k[5] == KERN_SUCCESS &&
	     k[6] == KERN_SUCCESS && k[7] == D_ALREADY_OPEN && k[8] == KERN_SUCCESS &&
	     k[9] == KERN_SUCCESS && k[10] == KERN_SUCCESS && before == after;
	arm(ok);
	printf("volume_test: [5] a partition to write 0x%x; again 0x%x, to read 0x%x, its disk "
	       "0x%x and 0x%x, the next one 0x%x; let go of, the disk to write 0x%x, a "
	       "partition of it 0x%x, to read 0x%x; then 0x%x, and 0x%x once that is revoked"
	       "%s\n", k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9], k[10],
	       ok ? "" : " -- WRONG");
	give_up(&before);
	give_up(&after);
}

/* ---- [6] ---- */

#define ROUNDS		20
#define UNDER_WAY	8

static void
opened_again(void)
{
	static struct blk_request	r[ROUNDS][UNDER_WAY];
	struct blk_request		*it[UNDER_WAY];
	struct used			old, now;
	mach_port_t			w;
	unsigned int			i, j, opened = 0, late = 0, wrong = 0;
	int64_t				t0, t, most = 0;
	int				ok;

	for (i = 0; i < ROUNDS; i++) {
		memset(&old, 0, sizeof old);
		memset(&now, 0, sizeof now);
		if (open_volume("part:next", ALL, &w) != KERN_SUCCESS ||
		    use(w, UNDER_WAY, UNDER_WAY, &old) != KERN_SUCCESS)
			break;
		memset(old.b.va, 2 * (int)i + 1, UNDER_WAY * PAGE);
		for (j = 0; j < UNDER_WAY; j++) {
			r[i][j] = (struct blk_request){ .op = BLK_WRITE,
				.buffer = old.number, .offset = j * PAGE,
				.block = 1000 + 8 * j, .bytes = PAGE };
			it[j] = &r[i][j];
		}
		(void) blk_submit(old.q, it, UNDER_WAY);
		/* As a task that dies does: nothing waited for, and nothing closed.  The
		 * queue stays behind, and the window is nobody's. */
		(void) mach_port_deallocate(mach_task_self(), blk_queue_window(old.q));
		t0 = now_us();
		if (open_volume("part:next", ALL, &w) != KERN_SUCCESS)
			break;
		t = now_us() - t0;
		if (t > most)
			most = t;
		opened++;
		/* Its answers are there to be read still, and each is over by now. */
		for (j = 0; j < UNDER_WAY; j++)
			late += !blk_done(old.q, &r[i][j]);
		(void) buffer_put(&old.b);
		if (use(w, UNDER_WAY, UNDER_WAY, &now) != KERN_SUCCESS)
			break;
		memset(now.b.va, 2 * (int)i + 2, UNDER_WAY * PAGE);
		(void) one(&now, BLK_WRITE, 1000, UNDER_WAY * PAGE, 0);
		rest(5);
		memset(now.b.va, 0, UNDER_WAY * PAGE);
		(void) one(&now, BLK_READ, 1000, UNDER_WAY * PAGE, 0);
		for (j = 0; j < UNDER_WAY * PAGE; j++)
			wrong += now.b.va[j] != 2 * i + 2;
		let_go(&now);
	}
	ok = i == ROUNDS && opened == ROUNDS && late == 0 && wrong == 0;
	arm(ok);
	printf("volume_test: [6] let go of with %u writes under way, a partition was opened to "
	       "write %u times of %u, after %lld us at the most, with %u of those not over yet; "
	       "%u bytes were theirs%s\n", UNDER_WAY, opened, ROUNDS, (long long)most, late,
	       wrong, ok ? "" : " -- WRONG");
}

/* ---- [7] ---- */

static void
other_tables(void)
{
	const int	second = begins("part:second", "B/1 first");
	const int	mbr = begins("partuuid:1a2b3c4d-01", "C/1 first") &&
			      begins("serial:UROS-VC/2", "C/2 first");
	mach_port_t	d = port_of("serial:UROS-VD");
	const int	none = !is_there("serial:UROS-VD/1") && !is_there("part:lost") &&
			       !is_there(ID("d1"));
	const int	ok = second && mbr && d != MACH_PORT_NULL && none;

	arm(ok);
	printf("volume_test: [7] a GPT whose first copy is gone is %s, an MBR is %s, and of a "
	       "GPT that does not hold the disk is %s and its partition %s%s\n",
	       second ? "read" : "not read", mbr ? "read" : "not read",
	       d != MACH_PORT_NULL ? "served" : "not served", none ? "is not" : "is there",
	       ok ? "" : " -- WRONG");
	give_up(&d);
}

/* ---- [8] ---- */

static void
names_twice(void)
{
	const int	twice = is_there("part:twice");
	const int	each = begins(ID("a5"), "A/5 first") && begins(ID("a6"), "A/6 first");
	const int	both = begins("part:both", "A/7 first") +
			       2 * begins("part:both", "E/1 first");
	const int	each2 = begins(ID("a7"), "A/7 first") && begins(ID("e1"), "E/1 first");
	const int	ok = !twice && each && (both == 1 || both == 2) && each2;

	arm(ok);
	printf("volume_test: [8] a name that two of a disk's have is %s, each found by its "
	       "identifier: %s; one that two drivers' have is %s, each found: %s%s\n",
	       twice ? "one's" : "neither's", each ? "yes" : "no",
	       both == 1 ? "the first controller's" : both == 2 ? "the second's" :
	       "neither's or both", each2 ? "yes" : "no", ok ? "" : " -- WRONG");
}

/* ---- [9] ---- */

/* One of the two tables that were put by on F, written where a table goes. */
static kern_return_t
table_put(int which)
{
	struct used	u;
	mach_port_t	w;
	kern_return_t	kr = open_disk("serial:UROS-VF", ALL, &w);
	const uint64_t	from = 16384 + 67 * which;
	struct { uint64_t from, to; uint32_t blocks; } part[] = {
		{ from, 0, 34 }, { from + 34, 32768 - 33, 33 } };
	int		i;

	memset(&u, 0, sizeof u);
	if (kr == KERN_SUCCESS)
		kr = use(w, 4, 5, &u);
	for (i = 0; i < 2 && kr == KERN_SUCCESS; i++) {
		kr = one(&u, BLK_READ, part[i].from, part[i].blocks * SECTOR, 0);
		if (kr == KERN_SUCCESS)
			kr = one(&u, BLK_WRITE, part[i].to, part[i].blocks * SECTOR, 0);
	}
	let_go(&u);
	return kr;
}

static int
is_dead(mach_port_t port)
{
	mach_port_type_t	type = 0;
	int64_t			t0 = now_us();

	do {
		(void) mach_port_type(mach_task_self(), port, &type);
		if (type & MACH_PORT_TYPE_DEAD_NAME)
			return 1;
		rest(10);
	} while (now_us() - t0 < 3000000);
	return 0;
}

static void
table_again(void)
{
	struct used	stays, goes;
	mach_port_t	w, w2 = MACH_PORT_NULL, before, moved, after = MACH_PORT_NULL;
	mach_port_t	moves = MACH_PORT_NULL;
	kern_return_t	put[3];
	int		had, first, came, kept, gone, elsewhere, ok;

	memset(&stays, 0, sizeof stays);
	memset(&goes, 0, sizeof goes);
	had = is_there("serial:UROS-VF/1") || is_there("part:stays");
	put[0] = table_put(0);
	before = port_of("part:stays");
	moves = port_of("part:moves");
	first = begins("part:stays", "F/1 first") && begins("part:goes", "F/2 first") &&
		begins("part:moves", "F/3 first of f.");
	if (open_volume("part:stays", READ, &w) == KERN_SUCCESS)
		(void) use(w, 4, 1, &stays);
	if (open_volume("part:goes", READ, &w2) == KERN_SUCCESS)
		(void) use(w2, 4, 1, &goes);
	/* While a partition is open to write, its table is not to be written. */
	put[1] = KERN_SUCCESS;
	if (open_volume("part:goes", ALL, &w) == KERN_SUCCESS)
		put[1] = table_put(1);
	give_up(&w);
	put[2] = table_put(1);
	came = begins("part:comes", "F/4 first");
	after = port_of("part:stays");
	moved = port_of("part:moves");
	kept = before == after && stays.q != NULL && reads(&stays, 0, "F/1 first");
	gone = goes.q != NULL && is_dead(blk_queue_window(goes.q)) && !is_there("part:goes");
	elsewhere = moved != moves && begins("part:moves", "F/3 first of f2");
	ok = !had && put[0] == KERN_SUCCESS && first && put[1] == D_ALREADY_OPEN &&
	     put[2] == KERN_SUCCESS && came && kept && gone && elsewhere;
	arm(ok);
	printf("volume_test: [9] a table written 0x%x, its 3 partitions %s; another, one open "
	       "to write 0x%x, none 0x%x: the new one %s, the same one %s its port and window, "
	       "the one gone %s, the one moved %s%s\n", put[0],
	       !had && first ? "are there" : "are not", put[1], put[2],
	       came ? "is there" : "is not", kept ? "has" : "has not",
	       gone ? "is found no more" : "is there still",
	       elsewhere ? "is where it is now" : "is where it was", ok ? "" : " -- WRONG");
	let_go(&stays);
	let_go(&goes);
	give_up(&before);
	give_up(&after);
	give_up(&moves);
	give_up(&moved);
}

/* ---- [10] ---- */

/* E's controller, where the harness puts it; and the class of what HAL starts there. */
#define E_SLOT		0x1a
#define SCSI		0x010000u

static void
driver_again(void)
{
	mach_port_t	hal = port_of("hal"), was = port_of("part:comes back"), is;
	mach_port_t	w = MACH_PORT_NULL;
	struct uros_cap	cap;
	kern_return_t	kr, stop = KERN_FAILURE, start = KERN_FAILURE;
	int64_t		t0;
	int		before, left, dead, after, ok;

	before = begins("part:comes back", "E/3 first");
	(void) open_volume("part:comes back", ALL, &w);
	kr = cap_request(RESOURCE_DRIVER_ADMIN, SCSI,
			 CAP_OP_DRIVER_STOP | CAP_OP_DRIVER_START, 0, &cap);
	if (kr == KERN_SUCCESS)
		stop = hal_stop_driver(hal, 0, E_SLOT, 0, (char *)&cap, sizeof cap);
	t0 = now_us();
	while (is_there("part:comes back") && now_us() - t0 < 5000000)
		rest(10);
	left = is_there("part:comes back") || is_there("serial:UROS-VE");
	dead = w != MACH_PORT_NULL && is_dead(w);
	if (kr == KERN_SUCCESS)
		start = hal_start_driver(hal, 0, E_SLOT, 0, (char *)&cap, sizeof cap);
	is = port_of("part:comes back");
	after = begins("part:comes back", "E/3 first") && begins(ID("e3"), "E/3 first") &&
		begins("serial:UROS-VE/1", "E/1 first");
	ok = before && stop == KERN_SUCCESS && !left && dead && start == KERN_SUCCESS &&
	     after && is != was;
	arm(ok);
	printf("volume_test: [10] a driver stopped, 0x%x, takes its names and windows with it: "
	       "%s; and started again, 0x%x, its partitions are %s%s\n", stop,
	       !left && dead ? "yes" : "no", start, after ? "found by the same" :
	       "not found", ok ? "" : " -- WRONG");
	give_up(&w);
	give_up(&hal);
	give_up(&was);
	give_up(&is);
}

/* ---- [11] ---- */

/* A's controller, and the class of it. */
#define A_SLOT		0x18
#define SATA		0x010601u

/* The two partitions called `both', each of another driver's, as the harness places them. */
static const struct by_both {
	unsigned int	slot;
	uint32_t	class;
	const char	*first, *own;
} both[] = {
	{ A_SLOT, SATA, "A/7 first", ID("a7") },
	{ E_SLOT, SCSI, "E/1 first", ID("e1") },
};

static kern_return_t
drive(mach_port_t hal, const struct by_both *b, int start)
{
	struct uros_cap	cap;
	kern_return_t	kr = cap_request(RESOURCE_DRIVER_ADMIN, b->class,
					 start ? CAP_OP_DRIVER_START : CAP_OP_DRIVER_STOP,
					 0, &cap);

	if (kr != KERN_SUCCESS)
		return kr;
	return start ? hal_start_driver(hal, 0, b->slot, 0, (char *)&cap, sizeof cap)
		     : hal_stop_driver(hal, 0, b->slot, 0, (char *)&cap, sizeof cap);
}

#define AT		16u		/* the block that is written of either */

static kern_return_t
libblk_writes(struct blk_dev *dev, const char *text)
{
	static char	sector[SECTOR];
	io_buf_len_t	done = 0;
	kern_return_t	kr;

	memset(sector, 0, sizeof sector);
	(void) strlcpy(sector, text, sizeof sector);
	kr = blk_write(dev, AT, sector, sizeof sector, &done);
	return kr == KERN_SUCCESS && done != sizeof sector ? KERN_FAILURE : kr;
}

/* Whether block AT of the partition of that identifier begins with `text'. */
static int
has_there(const char *own, const char *text)
{
	struct used	u;
	mach_port_t	w;
	int		is = -1;

	memset(&u, 0, sizeof u);
	if (open_volume(own, READ, &w) == KERN_SUCCESS &&
	    use(w, 4, 1, &u) == KERN_SUCCESS)
		is = reads(&u, AT, text);
	let_go(&u);
	return is;
}

/*
 * The name goes from one to the other: both drivers are stopped, and the one that had not the
 * name is started first.  Who has the first open by libblk still has its capability, which is
 * for the name, and so is as good for the other.
 */
static void
another_by_its_name(void)
{
	const struct by_both	*had = &both[begins("part:both", both[1].first)];
	const struct by_both	*has = had == both ? &both[1] : both;
	mach_port_t		hal = port_of("hal"), port;
	struct blk_dev		*dev = blk_open_cap(name_server_port, master, "part:both", 0);
	kern_return_t		ours = KERN_FAILURE, moved = KERN_SUCCESS, its[2];
	int			there, gone, others, kept, ok;

	if (dev != NULL)
		ours = libblk_writes(dev, "ours");
	there = has_there(had->own, "ours") == 1;
	if (drive(hal, had, 0) != KERN_SUCCESS || drive(hal, has, 0) != KERN_SUCCESS)
		moved = KERN_FAILURE;
	gone = !is_there("part:both");
	if (drive(hal, has, 1) != KERN_SUCCESS)
		moved = KERN_FAILURE;
	port = port_of("part:both");
	give_up(&port);
	if (drive(hal, had, 1) != KERN_SUCCESS)
		moved = KERN_FAILURE;
	port = port_of(had->own);
	give_up(&port);
	others = begins("part:both", has->first);

	its[0] = dev != NULL ? libblk_writes(dev, "not ours") : KERN_SUCCESS;
	its[1] = dev != NULL ? libblk_writes(dev, "not ours") : KERN_SUCCESS;
	kept = has_there(has->own, "not ours") == 0;
	ok = ours == KERN_SUCCESS && there && moved == KERN_SUCCESS && gone && others &&
	     its[0] != KERN_SUCCESS && its[1] != KERN_SUCCESS && kept &&
	     has_there(had->own, "ours") == 1;
	arm(ok);
	printf("volume_test: [11] libblk had \"part:both\" open, %s's, and wrote on it 0x%x; "
	       "its driver stopped, 0x%x, and the other's with it, and that one started "
	       "first, the name is %s: written by the same device twice more, 0x%x and 0x%x, "
	       "that one is %s%s\n", had == both ? "A" : "E", ours, moved,
	       others ? "the other's" : "not the other's", its[0], its[1],
	       kept ? "as it was" : "not what it was",
	       ok ? "" : " -- WRONG");
	if (dev != NULL)
		blk_close(dev);
	give_up(&hal);
}

int
main(void)
{
	mach_port_t	host = MACH_PORT_NULL, wired = MACH_PORT_NULL,
			paged = MACH_PORT_NULL, security = MACH_PORT_NULL;

	if (bootstrap_ports(bootstrap_port, &host, &master, &wired, &paged, &security)
	    != KERN_SUCCESS)
		return 1;
	printf_init(master);
	printf("volume_test: started\n");
	by_each_name();
	its_ends();
	by_its_kind();
	of_another_system();
	one_writer();
	opened_again();
	other_tables();
	names_twice();
	table_again();
	driver_again();
	another_by_its_name();
	printf("volume_test: %d of %d arms passed%s\n", passed, asked,
	       passed == asked && asked == 11 ? "" : " -- WRONG");
	return 0;
}
