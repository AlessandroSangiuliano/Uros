/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * blkq_test -- chora's disks by the queues that they are served by (#965): who may have
 * what of one, and what becomes of a request.
 *
 * It asks six disks (run-x86_64.sh --queue-disks), three of an AHCI controller's and three
 * of virtio's, and of either kind:
 *
 *   [1] a disk is opened by whoever has a capability for it, for what that allows;
 *   [2] what is written is read back, by requests of every size and from every place in a
 *       buffer;
 *   [3] a window holds: a block past its end, one so large that adding to it wraps, and
 *       what is not a request at all, are each refused by name, and the disk around the
 *       window is as it was;
 *   [4] one made from a window has no more than that one has, lives on without it, and is
 *       gone, with what was made from it, when it is withdrawn;
 *   [5] requests that are given together wake the driver once;
 *   [6] a full queue holds back who submits, until the disk has answered;
 *   [7] eight threads at one queue each read what they wrote, and none sleeps past its
 *       answer;
 *   [8] a request for a block that the disk cannot read fails, and those beside it do not,
 *       its own window's or another's, nor those after it;
 *   [9] a flush reaches the disk;
 *  [10] a buffer whose capability is withdrawn is not the disk's any more, and the others
 *       are;
 *  [11] one that is freed with a request under way goes back when that request is over,
 *       with another window's still going;
 *  [12] a client that has more requests than it may has its window ended, and hears no more
 *       from it, and the others are served;
 *  [13] a client that dies leaves nothing, with requests under way;
 *  [14] who asks whether a request is over keeps nobody's answer from who sleeps for it;
 *  [15] a queue that is closed gives back the capabilities that were asked for it;
 *  [16] a window lasts as long as the capability that it was opened with, which is withdrawn,
 *       or has a time to live;
 *  [17] a window has eight buffers at the most, and those that it has are not lost to a
 *       ninth; and what is no buffer of whoever lends it is none;
 *  [18] a window ends when nobody has a right to it, and not when somebody who has one says
 *       so in the kernel's words.
 *
 * And it says what a read costs.
 */

#include <mach.h>
#include <mach/bootstrap.h>		/* bootstrap_ports() */
#include <mach/cap_name_hash.h>
#include <mach/cap_types.h>
#include <mach/clock.h>
#include <mach/clock_types.h>
#include <mach/mach_host.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/ndr.h>
#include <mach/notify.h>
#include <mach/thread_switch.h>
#include <mach_init.h>			/* name_server_port */
#include <device/device_types.h>	/* D_READ_ONLY and the others */
#include <flipc2.h>
#include <sa_mach.h>			/* printf_init() */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <servers/netname.h>
#include <servers/netname_defs.h>
#include <servers/netname_wait.h>
#include <libcap.h>

#include "blk_queue.h"
#include "blkq.h"			/* blkq.defs's client half */
#include "cap_server.h"			/* how many capabilities there are */
#include "device_master.h"
#include "disk_use.h"

#define PAGE		4096u
#define ALL		(CAP_OP_BLK_READ | CAP_OP_BLK_WRITE)
#define THERE_MS	30000		/* for a disk to be served */
#define CLIENT_NAME	"blkq_client_%d"
#define ORDER_ID	965
#define BAD_BLOCK	8192u		/* --queue-disks', of 512 bytes */
#define APART		64u		/* blocks: QEMU makes one read of two of virtio's
					 * where one begins as the other ends */

static int		asked, passed;

static void
arm(int ok)
{
	asked++;
	passed += ok != 0;
}

/* ---- what is in a buffer ---- */

/* What a sector holds, by where it is and who wrote it: no two alike. */
static void
fill(uint8_t *p, uint64_t block, unsigned int blocks, uint32_t who)
{
	uint32_t	*w = (uint32_t *)p;
	unsigned int	i;

	for (i = 0; i < blocks * 128; i++)
		w[i] = (uint32_t)(block * 128 + i) * 2654435761u ^ who;
}

static unsigned int
wrong_in(const uint8_t *p, uint64_t block, unsigned int blocks, uint32_t who)
{
	const uint32_t	*w = (const uint32_t *)p;
	unsigned int	i, n = 0;

	for (i = 0; i < blocks * 128; i++)
		n += w[i] != ((uint32_t)(block * 128 + i) * 2654435761u ^ who);
	return n;
}

/* ---- a disk, opened ---- */

struct kind {
	const char	*what;		/* "AHCI", "virtio" */
	const char	*fast, *slow, *bad;
};

static const struct kind	kinds[] = {
	{ "AHCI",		/* not judged here (#839) */
	  "serial:UROS-QA-FAST", "serial:UROS-QA-SLOW", "serial:UROS-QA-BAD" },
	{ "virtio",		/* not judged here (#839) */
	  "serial:UROS-QV-FAST", "serial:UROS-QV-SLOW", "serial:UROS-QV-BAD" },
};

static kern_return_t
open_as(const char *name, const char *as, uint32_t ops, uint32_t held, mach_port_t *w)
{
	mach_port_t	disk = MACH_PORT_NULL;
	struct uros_cap	cap;
	kern_return_t	kr;

	*w = MACH_PORT_NULL;
	kr = netname_wait_for(name_server_port, name, THERE_MS, &disk);
	if (kr == KERN_SUCCESS)
		kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(as), held, 0, &cap);
	if (kr == KERN_SUCCESS)
		kr = blkq_open(disk, ops, cap, w);
	if (disk != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), disk);
	return kr;
}

static kern_return_t
window_on(const char *name, uint32_t ops, mach_port_t *w)
{
	return open_as(name, name, ops, ops, w);
}

static kern_return_t
use_disk_for(uint32_t ops, const char *name, unsigned int depth, unsigned int pages,
	     struct used *u)
{
	mach_port_t	w;
	kern_return_t	kr = window_on(name, ops, &w);

	memset(u, 0, sizeof *u);
	return kr == KERN_SUCCESS ? use(w, depth, pages, u) : kr;
}

/* To read and write, which one at a time may have a disk opened for (#967). */
static kern_return_t
use_disk(const char *name, unsigned int depth, unsigned int pages, struct used *u)
{
	return use_disk_for(ALL, name, depth, pages, u);
}

/* ---- [1] ---- */

static void
who_may(const struct kind *k)
{
	mach_port_t	w[5] = { 0, 0, 0, 0, 0 }, disk = MACH_PORT_NULL;
	struct blkq_about is;
	struct used	u;
	struct uros_cap	nothing;
	kern_return_t	other, more, none, reads, wrote = KERN_SUCCESS, kr, made, only;
	int		ok;

	other = open_as(k->fast, k->slow, ALL, ALL, &w[0]);
	more = open_as(k->fast, k->fast, ALL, CAP_OP_BLK_READ, &w[1]);
	none = open_as(k->fast, k->fast, 0, ALL, &w[2]);
	/* One that nobody issued; and a window that only writes. */
	memset(&nothing, 0, sizeof nothing);
	made = netname_look_up(name_server_port, "", (char *)k->fast, &disk);
	if (made == KERN_SUCCESS) {
		made = blkq_open(disk, ALL, nothing, &w[4]);
		(void) mach_port_deallocate(mach_task_self(), disk);
	}
	only = use_disk_for(CAP_OP_BLK_WRITE, k->fast, 4, 1, &u);
	if (only == KERN_SUCCESS)
		only = one(&u, BLK_READ, 0, PAGE, 0);
	let_go(&u);
	reads = window_on(k->fast, CAP_OP_BLK_READ, &w[3]);
	memset(&is, 0, sizeof is);
	kr = reads == KERN_SUCCESS ? use(w[3], 4, 1, &u) : reads;
	if (kr == KERN_SUCCESS) {
		is = *blk_queue_about(u.q);
		kr = one(&u, BLK_READ, 0, PAGE, 0);
		wrote = one(&u, BLK_WRITE, 0, PAGE, 0);
		let_go(&u);
	}
	ok = other == KERN_NO_ACCESS && more == KERN_NO_ACCESS && made == KERN_NO_ACCESS
	     && only == KERN_NO_ACCESS && none == KERN_INVALID_ARGUMENT
	     && reads == KERN_SUCCESS
	     && kr == KERN_SUCCESS && wrote == D_READ_ONLY
	     && is.blocks * is.block_bytes == 32u << 20 && is.ops == CAP_OP_BLK_READ;
	arm(ok);
	printf("blkq_test: %s [1] a disk of %llu blocks of %u bytes, %u requests at a time "
	       "of %u bytes at the most\n", k->what, (unsigned long long)is.blocks,
	       is.block_bytes, is.depth, is.most_bytes);
	printf("blkq_test: %s [1] opened with another's capability 0x%x, with none 0x%x, to "
	       "write with one to read 0x%x, for nothing 0x%x; to read 0x%x, a read 0x%x and a "
	       "write 0x%x; to write, a read 0x%x%s\n", k->what, other, made, more, none, reads,
	       kr, wrote, only, ok ? "" : " -- WRONG");
}

/* ---- [2] ---- */

#define MOVE_PAGES	64u

static void
moves(const struct kind *k)
{
	/* In blocks of 512 bytes: how many, and from where in the buffer. */
	static const struct { uint32_t blocks, at; } part[] = {
		{ 8, 0 }, { 1, 8 }, { 2, 15 }, { 3, 21 }, { 256, 24 }, { 7, 280 },
		{ 112, 287 }, { 16, 400 }, { 96, 416 },
	};
	const unsigned int	parts = sizeof part / sizeof part[0];
	struct used		w, r;
	struct blk_request	req[sizeof part / sizeof part[0]], *it[parts];
	uint64_t		block = 1000;
	unsigned int		i, all, wrong = 0, refused = 0;
	kern_return_t		kr;
	int			ok;

	kr = use_disk(k->fast, 32, MOVE_PAGES, &w);
	if (kr == KERN_SUCCESS)
		kr = use_disk_for(CAP_OP_BLK_READ, k->fast, 32, MOVE_PAGES, &r);
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("blkq_test: %s [2] no window to move by: 0x%x -- WRONG\n",
		       k->what, kr);
		return;
	}
	for (i = 0; i < parts; i++) {
		fill(w.b.va + part[i].at * 512, block, part[i].blocks, 0x5A5A);
		req[i] = (struct blk_request){ .op = BLK_WRITE, .buffer = w.number,
			.offset = part[i].at * 512, .block = block,
			.bytes = part[i].blocks * 512 };
		it[i] = &req[i];
		block += part[i].blocks;
	}
	kr = blk_submit(w.q, it, parts);
	for (i = 0; i < parts; i++)
		refused += blk_wait(w.q, &req[i]) != KERN_SUCCESS
			   || req[i].moved != req[i].bytes;
	/* Read back by the other window, in other sizes, from other places. */
	memset(r.b.va, 0, r.b.size);
	for (all = (unsigned)(block - 1000), i = 0; i < all; i += 13) {
		const uint32_t	n = all - i < 13 ? all - i : 13;

		refused += one(&r, BLK_READ, 1000 + i, n * 512, 1536) != KERN_SUCCESS;
		wrong += wrong_in(r.b.va + 1536, 1000 + i, n, 0x5A5A);
	}
	ok = kr == KERN_SUCCESS && refused == 0 && wrong == 0;
	arm(ok);
	printf("blkq_test: %s [2] %u requests written at once, of 512 bytes to 128 KiB from "
	       "nine places in a buffer, and read back by another window, 13 blocks at a "
	       "time: %u refused, %u words wrong%s\n", k->what, parts, refused, wrong,
	       ok ? "" : " -- WRONG");
	let_go(&w);
	let_go(&r);
}

/* ---- [3] ---- */

/* A request as a client may write one, and what it has to be answered. */
struct odd {
	const char		*what;
	uint32_t		op;
	uint64_t		block;
	uint32_t		bytes;
	uint64_t		offset;
	uint32_t		buffer;		/* the number, and so much */
	kern_return_t		answer;
};

#define FIRST		2048u		/* the window, */
#define BLOCKS		64u

static void
a_window_holds(const struct kind *k)
{
	static const struct odd	odd[] = {
		{ "its last block", BLK_READ, BLOCKS - 1, 512, 0, 0, KERN_SUCCESS },
		{ "all of it", BLK_READ, 0, BLOCKS * 512, 0, 0, KERN_SUCCESS },
		{ "the block after it", BLK_WRITE, BLOCKS, 512, 0, 0, D_INVALID_RECNUM },
		{ "one past its end", BLK_WRITE, 1, BLOCKS * 512, 0, 0,
		  D_INVALID_RECNUM },
		{ "a block that wraps", BLK_WRITE, ~(uint64_t)0 - 6, 8 * 512, 0, 0,
		  D_INVALID_RECNUM },
		{ "one that wraps to the disk's first", BLK_WRITE,
		  ~(uint64_t)0 - FIRST + 1, 8 * 512, 0, 0, D_INVALID_RECNUM },
		{ "none", BLK_READ, 0, 0, 0, 0, D_INVALID_SIZE },
		{ "half a block", BLK_READ, 0, 256, 0, 0, D_INVALID_SIZE },
		{ "more than a request holds", BLK_READ, 0, 33 * PAGE, 0, 0,
		  D_INVALID_SIZE },
		{ "a place that is no block's", BLK_READ, 0, 512, 100, 0,
		  KERN_INVALID_ARGUMENT },
		{ "past its buffer", BLK_READ, 0, PAGE, 16 * PAGE - 512, 0,
		  KERN_INVALID_ARGUMENT },
		{ "a place that wraps", BLK_READ, 0, PAGE, ~(uint64_t)0 - 511, 0,
		  KERN_INVALID_ARGUMENT },
		{ "a buffer never lent", BLK_READ, 0, 512, 0, 1, KERN_INVALID_ARGUMENT },
		{ "a buffer that there is not", BLK_READ, 0, 512, 0, 1000,
		  KERN_INVALID_ARGUMENT },
		{ "no request", 77, 0, 512, 0, 0, D_INVALID_OPERATION },
	};
	const unsigned int	n = sizeof odd / sizeof odd[0];
	struct used		all, u;
	mach_port_t		narrow = MACH_PORT_NULL;
	unsigned int		number, i, as_said = 0, around = 0;
	kern_return_t		kr, got;
	int			ok;

	kr = use_disk(k->fast, 8, 32, &all);
	/* The disk around the window, and in it. */
	for (i = 0; kr == KERN_SUCCESS && i < 3; i++) {
		const uint64_t	at = i == 0 ? 0 : i == 1 ? FIRST - BLOCKS : FIRST + BLOCKS;

		fill(all.b.va, at, BLOCKS, 0x1111);
		kr = one(&all, BLK_WRITE, at, BLOCKS * 512, 0);
	}
	if (kr == KERN_SUCCESS)
		kr = blkq_narrow(blk_queue_window(all.q), FIRST, BLOCKS, ALL, &narrow,
				 &number);
	if (kr == KERN_SUCCESS)
		kr = use(narrow, 8, 16, &u);
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("blkq_test: %s [3] no window of %u blocks: 0x%x -- WRONG\n",
		       k->what, BLOCKS, kr);
		return;
	}
	for (i = 0; i < n; i++) {
		memset(u.b.va, 0xEE, u.b.size);
		u.number += odd[i].buffer;
		got = one(&u, odd[i].op, odd[i].block, odd[i].bytes, odd[i].offset);
		u.number -= odd[i].buffer;
		if (got == odd[i].answer)
			as_said++;
		else
			printf("blkq_test: %s [3] %s: answered 0x%x and not 0x%x\n",
			       k->what, odd[i].what, got, odd[i].answer);
	}
	for (i = 0; i < 3; i++) {
		const uint64_t	at = i == 0 ? 0 : i == 1 ? FIRST - BLOCKS : FIRST + BLOCKS;

		memset(all.b.va, 0, BLOCKS * 512);
		kr = one(&all, BLK_READ, at, BLOCKS * 512, 0);
		around += kr != KERN_SUCCESS ? 1 : wrong_in(all.b.va, at, BLOCKS, 0x1111);
	}
	ok = as_said == n && around == 0;
	arm(ok);
	printf("blkq_test: %s [3] a window of %u blocks, asked for %u things, two that it "
	       "has: %u answered as they should be, and %u words changed around it%s\n",
	       k->what, BLOCKS, n, as_said, around, ok ? "" : " -- WRONG");
	let_go(&u);
	let_go(&all);
}

/* ---- [4] ---- */

static void
made_from_it(const struct kind *k)
{
	mach_port_t	whole, w[3] = { 0, 0, 0 }, no;
	unsigned int	n1 = 0, n2 = 0, n3 = 0, number;
	struct used	one_, two, three;
	kern_return_t	kr, larger, past, wraps, reads, more, alone, after[3], again;
	int		ok;

	kr = window_on(k->fast, ALL, &whole);
	if (kr == KERN_SUCCESS)
		kr = blkq_narrow(whole, 100, 1000, ALL, &w[0], &n1);
	if (kr == KERN_SUCCESS)
		kr = blkq_narrow(w[0], 10, 100, CAP_OP_BLK_READ, &w[1], &n2);
	if (kr == KERN_SUCCESS)
		kr = blkq_narrow(whole, 5000, 100, ALL, &w[2], &n3);
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("blkq_test: %s [4] no windows of windows: 0x%x -- WRONG\n",
		       k->what, kr);
		return;
	}
	larger = blkq_narrow(w[0], 0, 1001, ALL, &no, &number);
	past = blkq_narrow(w[0], 1000, 1, ALL, &no, &number);
	wraps = blkq_narrow(w[0], ~(uint64_t)0, 2, ALL, &no, &number);
	more = blkq_narrow(w[1], 0, 10, ALL, &no, &number);
	reads = use(w[0], 4, 1, &one_);
	if (reads == KERN_SUCCESS)
		reads = use(w[1], 4, 1, &two);
	if (reads == KERN_SUCCESS)
		reads = use(w[2], 4, 1, &three);
	if (reads == KERN_SUCCESS)
		reads = one(&one_, BLK_READ, 999, 512, 0) != KERN_SUCCESS
			|| one(&two, BLK_READ, 99, 512, 0) != KERN_SUCCESS
			|| one(&three, BLK_READ, 99, 512, 0) != KERN_SUCCESS
			? KERN_FAILURE : KERN_SUCCESS;
	/* The first of them, and the one that was made from it; not the third. */
	kr = blkq_withdraw(whole, n1);
	again = blkq_withdraw(whole, n1);
	after[0] = one(&one_, BLK_READ, 0, 512, 0);
	after[1] = one(&two, BLK_READ, 0, 512, 0);
	(void) mach_port_deallocate(mach_task_self(), whole);
	rest(50);
	after[2] = one(&three, BLK_READ, 0, 512, 0);
	alone = after[2];
	ok = larger == KERN_INVALID_ARGUMENT && past == KERN_INVALID_ARGUMENT
	     && wraps == KERN_INVALID_ARGUMENT && more == KERN_INVALID_ARGUMENT
	     && reads == KERN_SUCCESS && kr == KERN_SUCCESS
	     && again == KERN_INVALID_ARGUMENT && after[0] == KERN_TERMINATED
	     && after[1] == KERN_TERMINATED && alone == KERN_SUCCESS;
	arm(ok);
	printf("blkq_test: %s [4] of a window a larger one 0x%x, one past its end 0x%x, one "
	       "that wraps 0x%x, one for more 0x%x; three made of it read, 0x%x; the first "
	       "withdrawn (0x%x) 0x%x, one made of that 0x%x, and the third, without the "
	       "whole, 0x%x%s\n", k->what, larger, past, wraps, more, reads, kr, after[0],
	       after[1], alone, ok ? "" : " -- WRONG");
	let_go(&one_);
	let_go(&two);
	let_go(&three);
}

/* ---- [5] and [6] ---- */

static void
woken_once(const struct kind *k)
{
	struct blk_request	r[16], *it[16];
	struct used		u;
	uint32_t		before, after, mine;
	unsigned int		i, bad = 0;
	kern_return_t		kr = use_disk(k->fast, 16, 16, &u);
	int			ok;

	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("blkq_test: %s [5] no queue: 0x%x -- WRONG\n", k->what, kr);
		return;
	}
	(void) one(&u, BLK_READ, 0, 512, 0);
	rest(50);			/* and its thread sleeps */
	blk_queue_wakes(u.q, &before, &mine);
	for (i = 0; i < 16; i++) {
		r[i] = (struct blk_request){ .op = BLK_READ, .buffer = u.number,
			.offset = i * PAGE, .block = 8 * i, .bytes = PAGE };
		it[i] = &r[i];
	}
	kr = blk_submit(u.q, it, 16);
	blk_queue_wakes(u.q, &after, &mine);
	for (i = 0; i < 16; i++)
		bad += blk_wait(u.q, &r[i]) != KERN_SUCCESS;
	ok = kr == KERN_SUCCESS && bad == 0 && after - before == 1;
	arm(ok);
	printf("blkq_test: %s [5] 16 requests given together woke the driver %u time(s), "
	       "and %u of them failed%s\n", k->what, after - before, bad,
	       ok ? "" : " -- WRONG");
	let_go(&u);
}

/* The slow disk, which carries out a request a second: a queue of two, and four. */
static void
held_back(const struct kind *k)
{
	struct blk_request	r[4], *it[4];
	struct used		u;
	unsigned int		i, bad = 0;
	int64_t			t0, submitted, all;
	kern_return_t		kr = use_disk(k->slow, 2, 4, &u);
	int			ok;

	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("blkq_test: %s [6] no queue: 0x%x -- WRONG\n", k->what, kr);
		return;
	}
	for (i = 0; i < 4; i++) {
		r[i] = (struct blk_request){ .op = BLK_READ, .buffer = u.number,
			.offset = i * PAGE, .block = APART * i, .bytes = PAGE };
		it[i] = &r[i];
	}
	t0 = now_us();
	kr = blk_submit(u.q, it, 4);
	submitted = now_us() - t0;
	for (i = 0; i < 4; i++)
		bad += blk_wait(u.q, &r[i]) != KERN_SUCCESS;
	all = now_us() - t0;
	/* The fourth goes in with the second answer, a second or so after the first. */
	ok = kr == KERN_SUCCESS && bad == 0 && blk_queue_depth(u.q) == 2
	     && submitted > 500000 && all > submitted + 500000;
	arm(ok);
	printf("blkq_test: %s [6] four requests to a queue of %u, whose disk carries out one a "
	       "second: submitted after %lld ms, and over after %lld, %u failed%s\n",
	       k->what, blk_queue_depth(u.q), (long long)submitted / 1000,
	       (long long)all / 1000, bad, ok ? "" : " -- WRONG");
	let_go(&u);
}

/* ---- [7] ---- */

#define THREADS		8
#define ROUNDS		64
#define AT_ONCE		4

struct mover {
	struct used	*u;
	unsigned int	number, failed, wrong;
};

static void *
mover(void *arg)
{
	struct mover		*m = arg;
	struct blk_request	r[AT_ONCE], *it[AT_ONCE];
	unsigned int		round, i;
	int			write;

	for (i = 0; i < AT_ONCE; i++)
		it[i] = &r[i];
	for (round = 0; round < ROUNDS; round++)
		for (write = 1; write >= 0; write--) {
			for (i = 0; i < AT_ONCE; i++) {
				const uint64_t	block = 8192 + 8 * (m->number * ROUNDS
							* AT_ONCE + round * AT_ONCE + i);
				const uint64_t	at = (m->number * AT_ONCE + i) * PAGE;

				if (write)
					fill(m->u->b.va + at, block, 8, m->number);
				else
					memset(m->u->b.va + at, 0, PAGE);
				r[i] = (struct blk_request){ .op = write ? BLK_WRITE
					: BLK_READ, .buffer = m->u->number, .offset = at,
					.block = block, .bytes = PAGE };
			}
			/* Half of the threads by the two calls, and half by the one. */
			if (m->number % 2 == 0)
				(void) blk_submit(m->u->q, it, AT_ONCE);
			else
				(void) blk_carry_out(m->u->q, it, AT_ONCE);
			for (i = 0; i < AT_ONCE; i++) {
				m->failed += blk_wait(m->u->q, &r[i]) != KERN_SUCCESS;
				if (!write)
					m->wrong += wrong_in(m->u->b.va + r[i].offset,
							     r[i].block, 8, m->number);
			}
		}
	return NULL;
}

static void
many(const struct kind *k)
{
	struct mover	m[THREADS];
	pthread_t	t[THREADS];
	struct used	u;
	unsigned int	i, failed = 0, wrong = 0, made = 0, late;
	int64_t		t0;
	kern_return_t	kr = use_disk(k->fast, 32, THREADS * AT_ONCE, &u);
	int		ok;

	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("blkq_test: %s [7] no queue: 0x%x -- WRONG\n", k->what, kr);
		return;
	}
	t0 = now_us();
	for (i = 0; i < THREADS; i++) {
		m[i] = (struct mover){ &u, i, 0, 0 };
		made += pthread_create(&t[i], NULL, mover, &m[i]) == 0;
	}
	for (i = 0; i < made; i++) {
		(void) pthread_join(t[i], NULL);
		failed += m[i].failed;
		wrong += m[i].wrong;
	}
	t0 = now_us() - t0;
	late = blk_queue_overslept(u.q);
	ok = made == THREADS && failed == 0 && wrong == 0 && late == 0;
	arm(ok);
	printf("blkq_test: %s [7] %u threads at one queue wrote %u blocks of 4 KiB and read "
	       "them back in %lld ms: %u requests failed, %u words wrong, %u slept past an "
	       "answer%s\n", k->what, made, THREADS * ROUNDS * AT_ONCE, (long long)t0 / 1000,
	       failed, wrong, late, ok ? "" : " -- WRONG");
	let_go(&u);
}

/* ---- [8] and [9] ---- */

static void
one_bad(const struct kind *k)
{
	struct blk_request	r[16], *it[2][8];
	struct used		u, v, *whose[2] = { &u, &v };
	unsigned int		i, round, others = 0, its = 0, wrong = 0;
	kern_return_t		kr = use_disk(k->bad, 16, 16, &u), after = KERN_FAILURE,
				alone;
	int			ok;

	if (kr == KERN_SUCCESS
	    && (kr = use_disk_for(CAP_OP_BLK_READ, k->bad, 16, 16, &v)) != KERN_SUCCESS)
		let_go(&u);
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("blkq_test: %s [8] no two queues: 0x%x -- WRONG\n", k->what, kr);
		return;
	}
	for (round = 0; round < 4; round++) {
		/* One of each window's after the other's, the bad one now this one's and
		 * now that one's. */
		for (i = 0; i < 16; i++) {
			r[i] = (struct blk_request){ .op = BLK_READ,
				.buffer = whose[i % 2]->number,
				.offset = i * PAGE, .bytes = PAGE,
				.block = i == 5 + round ? BAD_BLOCK : 8 * i };
			it[i % 2][i / 2] = &r[i];
		}
		memset(u.b.va, 0xEE, u.b.size);
		memset(v.b.va, 0xEE, v.b.size);
		(void) blk_submit(u.q, it[0], 8);
		(void) blk_submit(v.q, it[1], 8);
		for (i = 0; i < 16; i++) {
			unsigned int	b;

			kr = blk_wait(whose[i % 2]->q, &r[i]);
			if (i == 5 + round) {
				its += kr == D_IO_ERROR;
				continue;
			}
			others += kr != KERN_SUCCESS;
			/* The disk was made empty. */
			for (b = 0; b < PAGE; b++)
				wrong += whose[i % 2]->b.va[i * PAGE + b] != 0;
		}
	}
	let_go(&v);
	alone = one(&u, BLK_READ, BAD_BLOCK, PAGE, 0);
	after = one(&u, BLK_READ, 0, PAGE, 0);
	ok = its == 4 && others == 0 && wrong == 0 && alone == D_IO_ERROR
	     && after == KERN_SUCCESS;
	arm(ok);
	printf("blkq_test: %s [8] four times 16 reads together, half of them another "
	       "window's, one of a block that the disk cannot read: that one refused %u "
	       "times of 4, %u of the others failed, %u bytes of theirs wrong; that block "
	       "by itself 0x%x, and one after it 0x%x%s\n", k->what, its, others, wrong,
	       alone, after, ok ? "" : " -- WRONG");

	/* The same disk says so of a flush, which is how one is seen to have come to it;
	 * QEMU flushes nothing where nothing was written. */
	kr = one(&u, BLK_WRITE, 0, PAGE, 0);
	if (kr == KERN_SUCCESS)
		kr = one(&u, BLK_FLUSH, 0, 0, 0);
	i = blk_queue_about(u.q)->keeps_writes;
	let_go(&u);
	after = use_disk(k->fast, 2, 1, &u);
	if (after == KERN_SUCCESS)
		after = one(&u, BLK_WRITE, 0, PAGE, 0);
	if (after == KERN_SUCCESS)
		after = one(&u, BLK_FLUSH, 0, 0, 0);
	if (after == KERN_SUCCESS)
		after = one(&u, BLK_READ, 0, PAGE, 0);
	let_go(&u);
	ok = i != 0 && kr == D_IO_ERROR && after == KERN_SUCCESS;
	arm(ok);
	printf("blkq_test: %s [9] a flush, of a disk that %s what is written in a cache: "
	       "0x%x where it cannot empty it, and 0x%x where it can%s\n", k->what,
	       i ? "keeps" : "does not say that it keeps", kr, after,
	       ok ? "" : " -- WRONG");
}

/* ---- [10] and [11] ---- */

static void
withdrawn(const struct kind *k)
{
	struct used	u;
	struct buffer	b;
	struct uros_cap	mine, its;
	uint64_t	bytes = 0;
	unsigned int	number = 0;
	kern_return_t	kr, before = KERN_FAILURE, after = KERN_FAILURE,
			other = KERN_FAILURE, gone = KERN_FAILURE;
	int		ok;

	kr = use_disk(k->fast, 4, 1, &u);
	if (kr == KERN_SUCCESS)
		kr = buffer_get(&b, 1);
	if (kr == KERN_SUCCESS)
		kr = cap_request(RESOURCE_DMA_BUFFER, b.region, CAP_OP_DMA_DEVICE_READ
				 | CAP_OP_DMA_DEVICE_WRITE, 0, &mine);
	if (kr == KERN_SUCCESS)
		kr = cap_derive_for(&mine, CAP_OP_DMA_DEVICE_WRITE, 0,
				    blk_queue_window(u.q), &its);
	if (kr == KERN_SUCCESS)
		kr = blkq_lend(blk_queue_window(u.q), its, &number, &bytes);
	if (kr == KERN_SUCCESS) {
		struct used	v = { u.q, b, number };

		before = one(&v, BLK_READ, 0, PAGE, 0);
		gone = one(&v, BLK_WRITE, 0, PAGE, 0);	/* it was lent to be written */
		(void) cap_revoke(mine.cap_id);
		after = one(&v, BLK_READ, 0, PAGE, 0);
		other = one(&u, BLK_READ, 0, PAGE, 0);
		(void) blkq_take_back(blk_queue_window(u.q), number);
	}
	ok = kr == KERN_SUCCESS && bytes == PAGE && before == KERN_SUCCESS
	     && gone == KERN_PROTECTION_FAILURE && after != KERN_SUCCESS
	     && other == KERN_SUCCESS;
	arm(ok);
	printf("blkq_test: %s [10] a buffer of %llu bytes lent for the disk to write: read "
	       "into 0x%x, written from 0x%x; its capability withdrawn, read into 0x%x, and "
	       "another one 0x%x%s\n", k->what, (unsigned long long)bytes, before, gone,
	       after, other, ok ? "" : " -- WRONG");
	(void) buffer_put(&b);
	let_go(&u);
}

/*
 * How many buffers more this task may have.  It may have sixteen, and one that was freed
 * while a device was at work in it is among them until the device's driver has said that
 * it is done with it: so this says whether one waits, wherever its pages go after.
 */
#define SHARE		17
static unsigned int
may_have(void)
{
	struct buffer	b[SHARE];
	unsigned int	n = 0, i;

	while (n < SHARE && buffer_get(&b[n], 1) == KERN_SUCCESS)
		n++;
	for (i = 0; i < n; i++)
		(void) buffer_put(&b[i]);
	return n;
}

/*
 * Two windows on the slow disk.  The first has one request, and its buffer is freed at
 * once; the second has three after it.
 */
static void
freed_under_way(const struct kind *k)
{
	struct blk_request	r, *it = &r, o[3], *ot[3] = { &o[0], &o[1], &o[2] };
	struct used		u, v;
	kern_return_t		kr, its, freed;
	unsigned int		i, before, early, late, left;
	int64_t			t0, back;
	int			ok;

	kr = use_disk(k->slow, 4, 1, &u);
	if (kr == KERN_SUCCESS)
		kr = use_disk_for(CAP_OP_BLK_READ, k->slow, 4, 3, &v);
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("blkq_test: %s [11] no two windows: 0x%x -- WRONG\n", k->what, kr);
		return;
	}
	/* What the disk may do at once is done with. */
	(void) one(&v, BLK_READ, 0, 512, 0);
	r = (struct blk_request){ .op = BLK_READ, .buffer = u.number, .bytes = PAGE };
	for (i = 0; i < 3; i++)
		o[i] = (struct blk_request){ .op = BLK_READ, .buffer = v.number,
			.offset = i * PAGE, .block = APART * (i + 1), .bytes = PAGE };
	t0 = now_us();
	(void) blk_submit(u.q, &it, 1);
	rest(20);
	(void) blk_submit(v.q, ot, 3);
	before = may_have();
	freed = buffer_put(&u.b);
	early = may_have();
	its = blk_wait(u.q, &r);
	/* The answer and the driver's word to the kernel are made by one thread, one after
	 * the other. */
	do {
		late = may_have();
		back = now_us() - t0;
	} while (late <= before && back < 6000000);
	for (left = 0, i = 0; i < 3; i++)
		left += !blk_done(v.q, &o[i]);
	for (i = 0; i < 3; i++)
		(void) blk_wait(v.q, &o[i]);
	/* What the read came to is not asked: an engine may refuse it its buffer. */
	ok = freed == KERN_SUCCESS && early == before && late == before + 1 && left != 0;
	arm(ok);
	printf("blkq_test: %s [11] a buffer freed (0x%x) with a read under way, 0x%x, was %s: "
	       "%u more to be had, and %u after %lld ms, %u of another window's 3 requests "
	       "still under way%s\n", k->what, freed, its, early > before ? "the kernel's "
	       "at once" : "nobody's until the disk was done",
	       before, late, (long long)back / 1000, left, ok ? "" : " -- WRONG");
	let_go(&u);
	let_go(&v);
}

/* ---- [12] ---- */

/* By hand, for the library does not do it: more requests than the queue is deep, the
 * answers never read. */
static void
more_than_its_depth(const struct kind *k)
{
	struct used		u, v;
	mach_port_t		w, e[2] = { MACH_PORT_NULL, MACH_PORT_NULL };
	flipc2_channel_t	ask = NULL, hear = NULL;
	vm_address_t		at[2] = { 0, 0 };
	struct flipc2_desc	*d;
	unsigned int		bytes = 0, depth = 0, i, answers = 0, more = 0;
	mach_port_type_t	type = 0;
	kern_return_t		kr, other;
	int64_t			t0;
	int			ok;

	(void) u;
	kr = window_on(k->fast, ALL, &w);
	if (kr == KERN_SUCCESS)
		kr = blkq_queue(w, 4, &e[0], &e[1], &bytes, &depth);
	for (i = 0; kr == KERN_SUCCESS && i < 2; i++)
		kr = vm_map(mach_task_self(), &at[i], bytes, 0, TRUE, e[i], 0, FALSE,
			    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
			    VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS
	    || flipc2_channel_attach_remote(at[0], bytes, &ask) != FLIPC2_SUCCESS
	    || flipc2_channel_attach_remote(at[1], bytes, &hear) != FLIPC2_SUCCESS) {
		arm(0);
		printf("blkq_test: %s [12] no queue: 0x%x -- WRONG\n", k->what, kr);
		return;
	}
	/* A flush of a buffer that is not there is refused without the disk: each is an
	 * answer that waits.  Five of them, where four may. */
	for (i = 0; i < depth + 1; i++) {
		d = flipc2_produce_reserve(ask);
		memset(d, 0, sizeof *d);
		d->opcode = 99;
		d->cookie = i;
		flipc2_produce_commit(ask);
		rest(20);
	}
	while (flipc2_consume_peek_at(hear, answers) != NULL)
		answers++;
	flipc2_consume_release_n(hear, answers);
	/* And one that would have been in order. */
	d = flipc2_produce_reserve(ask);
	memset(d, 0, sizeof *d);
	d->opcode = 99;
	flipc2_produce_commit(ask);
	/* The window is no more, and that says so to who waits. */
	t0 = now_us();
	do {
		rest(20);
		(void) mach_port_type(mach_task_self(), w, &type);
	} while (!(type & MACH_PORT_TYPE_DEAD_NAME) && now_us() - t0 < 5000000);
	rest(200);
	for (i = 0; (d = flipc2_consume_peek_at(hear, i)) != NULL; i++)
		more += d->status != KERN_TERMINATED;
	other = use_disk(k->fast, 4, 1, &v);
	if (other == KERN_SUCCESS)
		other = one(&v, BLK_READ, 0, PAGE, 0);
	ok = depth == 4 && answers == 4 && more == 0 && (type & MACH_PORT_TYPE_DEAD_NAME)
	     && other == KERN_SUCCESS;
	arm(ok);
	printf("blkq_test: %s [12] five requests at a queue of %u, no answer read: %u "
	       "answered, and %u after that; the window %s, and another's read is 0x%x%s\n",
	       k->what, depth, answers, more, type & MACH_PORT_TYPE_DEAD_NAME ? "ended"
	       : "is there still", other, ok ? "" : " -- WRONG");
	let_go(&v);
	(void) mach_port_deallocate(mach_task_self(), w);
	(void) mach_port_deallocate(mach_task_self(), e[0]);
	(void) mach_port_deallocate(mach_task_self(), e[1]);
	(void) flipc2_channel_detach(ask);
	(void) flipc2_channel_detach(hear);
}

/* ---- [13] ---- */

/* What a client that dies is told, which of the kinds; and what it says it has. */
struct order {
	mach_msg_header_t	head;
	uint32_t		kind;
	uint32_t		has;
	char			trailer[64];
};

#define CLIENT_WINDOWS	20
#define CLIENT_BUSY	3		/* of them, with two requests each */

/* A client: windows with queues, each with requests under way at the slow disk, and then
 * nothing more. */
static int
client(int number)
{
	mach_port_t	mine = MACH_PORT_NULL, sig = MACH_PORT_NULL, w;
	struct order	o;
	struct buffer	b;
	char		name[32];
	unsigned int	i;

	snprintf(name, sizeof name, CLIENT_NAME, number);
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine)
	    != KERN_SUCCESS || urmach_netname_signature(&sig) != KERN_SUCCESS
	    || netname_check_in(name_server_port, name, sig, mine) != NETNAME_SUCCESS)
		return 0;
	memset(&o, 0, sizeof o);
	if (mach_msg(&o.head, MACH_RCV_MSG, 0, sizeof o, mine, MACH_MSG_TIMEOUT_NONE,
		     MACH_PORT_NULL) != MACH_MSG_SUCCESS || o.head.msgh_id != ORDER_ID)
		return 0;
	/* One buffer lent to them all, each time by a capability of its own. */
	o.has = 0;
	if (buffer_get(&b, 1) == KERN_SUCCESS)
		for (i = 0; i < CLIENT_WINDOWS; i++) {
			struct blk_request	r[2], *it[2] = { &r[0], &r[1] };
			struct blk_queue	*q;
			uint32_t		n = 0;

			if (window_on(kinds[o.kind].slow, CAP_OP_BLK_READ, &w)
			    != KERN_SUCCESS
			    || blk_queue_open(w, 2, &q) != KERN_SUCCESS
			    || blk_queue_lend(q, b.region, &n) != KERN_SUCCESS)
				break;
			r[0] = (struct blk_request){ .op = BLK_READ, .buffer = n,
				.block = APART * 2 * i, .bytes = 512 };
			r[1] = r[0];
			r[1].block += APART;
			if (i < CLIENT_BUSY && blk_submit(q, it, 2) != KERN_SUCCESS)
				break;
			o.has++;
		}
	o.head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(o.head.msgh_bits), 0);
	o.head.msgh_size = offsetof(struct order, trailer);
	o.head.msgh_remote_port = o.head.msgh_remote_port;
	o.head.msgh_local_port = MACH_PORT_NULL;
	(void) mach_msg(&o.head, MACH_SEND_MSG, o.head.msgh_size, 0, MACH_PORT_NULL,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	(void) task_terminate(mach_task_self());
	return 0;
}

static void
dies(const struct kind *k, int number)
{
	mach_port_t	c = MACH_PORT_NULL, reply = mach_reply_port();
	mach_port_t	w[3 * CLIENT_WINDOWS];
	struct order	o;
	struct used	u;
	char		name[32];
	unsigned int	n = 0;
	int64_t		t0;
	kern_return_t	kr, other;
	int		ok;

	snprintf(name, sizeof name, CLIENT_NAME, number + 1);
	other = use_disk(k->slow, 4, 1, &u);
	kr = netname_wait_for(name_server_port, name, THERE_MS, &c);
	memset(&o, 0, sizeof o);
	o.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					  MACH_MSG_TYPE_MAKE_SEND_ONCE);
	o.head.msgh_size = offsetof(struct order, trailer);
	o.head.msgh_remote_port = c;
	o.head.msgh_local_port = reply;
	o.head.msgh_id = ORDER_ID;
	o.kind = (uint32_t)number;
	if (kr == KERN_SUCCESS)
		kr = mach_msg(&o.head, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
			      o.head.msgh_size, sizeof o, reply, THERE_MS, MACH_PORT_NULL);
	/* As many windows as it had are to be had again, and more than would be left if
	 * its own were there still: the driver has 64. */
	t0 = now_us();
	while (kr == KERN_SUCCESS && n < 3 * CLIENT_WINDOWS
	       && now_us() - t0 < 30000000) {
		if (window_on(k->slow, CAP_OP_BLK_READ, &w[n]) == KERN_SUCCESS)
			n++;
		else
			rest(100);
	}
	t0 = now_us() - t0;
	if (other == KERN_SUCCESS)
		other = one(&u, BLK_READ, 0, PAGE, 0);
	ok = kr == KERN_SUCCESS && o.has == CLIENT_WINDOWS && n == 3 * CLIENT_WINDOWS
	     && other == KERN_SUCCESS;
	arm(ok);
	printf("blkq_test: %s [13] a client with %u windows, and two requests under way in "
	       "each of %u, died (0x%x): %u windows were had after it, in %lld ms, and "
	       "another's read is 0x%x%s\n", k->what, o.has, CLIENT_BUSY, kr, n,
	       (long long)t0 / 1000, other, ok ? "" : " -- WRONG");
	while (n-- > 0)
		(void) mach_port_deallocate(mach_task_self(), w[n]);
	let_go(&u);
	(void) mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
	if (c != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), c);
}

/* ---- [14] ---- */

#define BESIDE		400

struct asker {
	struct blk_queue	*q;
	volatile int		stop;
	unsigned int		times, over;
};

/* It asks after a request that nobody made, and reads everybody else's answers. */
static void *
asker(void *arg)
{
	struct asker		*a = arg;
	struct blk_request	none;

	memset(&none, 0, sizeof none);
	while (!a->stop) {
		a->over += blk_done(a->q, &none) != 0;
		if (++a->times % 64 == 0)
			(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
	}
	return NULL;
}

static void
asked_beside(const struct kind *k)
{
	struct asker	a;
	struct used	u;
	pthread_t	t;
	unsigned int	i, failed = 0, late = 0;
	int64_t		t0;
	kern_return_t	kr = use_disk(k->fast, 4, 1, &u);
	int		ok;

	memset(&a, 0, sizeof a);
	a.q = u.q;
	if (kr != KERN_SUCCESS || pthread_create(&t, NULL, asker, &a) != 0) {
		arm(0);
		printf("blkq_test: %s [14] no queue, or nobody to ask: 0x%x -- WRONG\n",
		       k->what, kr);
		return;
	}
	t0 = now_us();
	/* One that sleeps past its answer sleeps for a second: some say enough. */
	for (i = 0; i < BESIDE && late < 8; i++) {
		failed += one(&u, BLK_READ, APART * i, PAGE, 0) != KERN_SUCCESS;
		late = blk_queue_overslept(u.q);
	}
	t0 = now_us() - t0;
	a.stop = 1;
	(void) pthread_join(t, NULL);
	ok = i == BESIDE && failed == 0 && late == 0 && a.times != 0 && a.over == 0;
	arm(ok);
	printf("blkq_test: %s [14] %u reads, one after the other, while another thread asked "
	       "%u times whether one of its own was over: %lld ms, %u failed, and %u slept "
	       "past an answer%s\n", k->what, i, a.times, (long long)t0 / 1000, failed, late,
	       ok ? "" : " -- WRONG");
	let_go(&u);
}

/* ---- [15] ---- */

#define TIMES		8

/* All that there are, of every task: nothing else asks for one while this test runs, but
 * for what a task that died had, which goes. */
static natural_t
capabilities(void)
{
	natural_t	n = 0, issued, watches, untold, family;

	return mig_cap_census(cap_server_port(), &n, &issued, &watches, &untold, &family)
	       == KERN_SUCCESS ? n : 0;
}

static void
given_back(const struct kind *k)
{
	mach_port_t	w, part;
	struct used	u;
	natural_t	open = 0, before, after;
	unsigned int	i, number, failed = 0;
	kern_return_t	kr = window_on(k->fast, ALL, &w);
	int		ok;

	before = capabilities();
	/* By a window made from that one, for which none is asked. */
	for (i = 0; kr == KERN_SUCCESS && i < TIMES; i++) {
		kr = blkq_narrow(w, 0, 1024, ALL, &part, &number);
		if (kr == KERN_SUCCESS)
			kr = use(part, 4, 1, &u);
		if (kr != KERN_SUCCESS)
			break;
		failed += one(&u, BLK_READ, 0, PAGE, 0) != KERN_SUCCESS;
		open = capabilities();
		let_go(&u);
	}
	after = capabilities();
	ok = kr == KERN_SUCCESS && failed == 0 && before != 0 && open > before
	     && after <= before;
	arm(ok);
	printf("blkq_test: %s [15] a queue made and closed %u times, with a buffer lent to it "
	       "(0x%x, %u reads failed): %u capabilities before, %u with the last one open, "
	       "and %u after%s\n", k->what, i, kr, failed, before, open, after,
	       ok ? "" : " -- WRONG");
	if (w != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), w);
}

/* ---- [16] ---- */

#define LIVES_MS	400

/* A window that reads while its capability is good, and what a read is once it is not: the
 * capability withdrawn by whoever asked for it, or `lives_ms' over.  How long after is in
 * *late, from when it was not good any more. */
static kern_return_t
outlived(const struct kind *k, uint32_t lives_ms, kern_return_t *before, int64_t *late)
{
	mach_port_t	disk = MACH_PORT_NULL, w = MACH_PORT_NULL;
	struct uros_cap	cap;
	struct used	u;
	kern_return_t	kr, now = KERN_FAILURE;
	int64_t		t0 = 0, until;

	*before = KERN_FAILURE;
	*late = 0;
	memset(&u, 0, sizeof u);
	kr = netname_wait_for(name_server_port, k->fast, THERE_MS, &disk);
	if (kr == KERN_SUCCESS)
		kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(k->fast),
				 CAP_OP_BLK_READ, lives_ms, &cap);
	if (kr == KERN_SUCCESS) {
		t0 = now_us();
		kr = blkq_open(disk, CAP_OP_BLK_READ, cap, &w);
	}
	if (disk != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), disk);
	if (kr == KERN_SUCCESS)
		kr = use(w, 2, 1, &u);
	if (kr != KERN_SUCCESS)
		return kr;
	*before = one(&u, BLK_READ, 0, PAGE, 0);
	until = t0 + lives_ms * 1000;
	if (lives_ms == 0) {
		(void) cap_revoke(cap.cap_id);
		until = now_us();
	}
	while (now_us() < until)
		rest(10);
	do {
		now = one(&u, BLK_READ, 0, PAGE, 0);
		*late = now_us() - until;
	} while (now == KERN_SUCCESS && lives_ms != 0 && *late < 5000000 && (rest(10), 1));
	let_go(&u);
	return now;
}

static void
as_long_as_its_capability(const struct kind *k)
{
	kern_return_t	good[2], after[2];
	int64_t		late[2];
	int		ok;

	after[0] = outlived(k, 0, &good[0], &late[0]);
	after[1] = outlived(k, LIVES_MS, &good[1], &late[1]);
	ok = good[0] == KERN_SUCCESS && after[0] != KERN_SUCCESS && good[1] == KERN_SUCCESS
	     && after[1] != KERN_SUCCESS;
	arm(ok);
	printf("blkq_test: %s [16] a window read, 0x%x, and read once its capability was "
	       "withdrawn, 0x%x; another's of %d ms, 0x%x, and 0x%x %lld ms after its end%s\n",
	       k->what, good[0], after[0], LIVES_MS, good[1], after[1],
	       (long long)late[1] / 1000, ok ? "" : " -- WRONG");
}

/* ---- [17] ---- */

static void
eight_at_the_most(const struct kind *k)
{
	struct used	u;
	struct buffer	b[BLKQ_BUFFERS];
	struct uros_cap	disks, its;
	uint32_t	number[BLKQ_BUFFERS], none = 0;
	uint64_t	bytes;
	unsigned int	i, n = 0, good = 0, got = 0;
	kern_return_t	kr = use_disk(k->fast, 4, 1, &u), ninth = KERN_FAILURE,
			no_buffer = KERN_FAILURE;
	int		ok;

	/* The window has one already. */
	for (i = 0; kr == KERN_SUCCESS && i < BLKQ_BUFFERS; i++) {
		if (buffer_get(&b[i], 1) != KERN_SUCCESS)
			break;
		got++;
		ninth = blk_queue_lend(u.q, b[i].region, &number[i]);
		if (ninth != KERN_SUCCESS)
			break;
		n++;
	}
	for (i = 0; i < n; i++) {
		struct used	v = { u.q, b[i], number[i] };

		good += one(&v, BLK_READ, i * 8, PAGE, 0) == KERN_SUCCESS;
	}
	/* And in the place of one, a capability of this task's for something else. */
	if (kr == KERN_SUCCESS && n != 0) {
		(void) blk_queue_take_back(u.q, number[0]);
		no_buffer = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(k->slow),
					CAP_OP_BLK_READ, 0, &disks);
		if (no_buffer == KERN_SUCCESS)
			no_buffer = cap_derive_for(&disks, CAP_OP_BLK_READ, 0,
						   blk_queue_window(u.q), &its);
		if (no_buffer == KERN_SUCCESS) {
			no_buffer = blkq_lend(blk_queue_window(u.q), its, &none, &bytes);
			(void) cap_revoke(disks.cap_id);
		} else
			kr = no_buffer;
	}
	ok = kr == KERN_SUCCESS && n == BLKQ_BUFFERS - 1 && got == BLKQ_BUFFERS
	     && ninth == KERN_NO_SPACE && good == n && no_buffer != KERN_SUCCESS;
	arm(ok);
	printf("blkq_test: %s [17] %u buffers lent to a window that had one (0x%x), and one more "
	       "0x%x; %u of them read into after it; and a capability for a disk lent as one, "
	       "0x%x%s\n", k->what, n, kr, ninth, good, no_buffer, ok ? "" : " -- WRONG");
	let_go(&u);
	for (i = 0; i < got; i++)
		(void) buffer_put(&b[i]);
}

/* ---- [18] ---- */

/* The kernel's notice as it lays it out, and this task its sender.  The window is asked
 * something after it, at the same port, so that the notice has been read by then. */
static void
a_notice_of_ours(const struct kind *k)
{
	struct {
		mach_msg_header_t	head;
		NDR_record_t		ndr;
		natural_t		count;
	}		n;
	struct used	u;
	uint64_t	bytes = 0;
	uint32_t	number = 0;
	kern_return_t	kr = use_disk(k->fast, 4, 1, &u), sent = KERN_FAILURE;
	kern_return_t	asked_after = KERN_FAILURE, after = KERN_FAILURE;
	struct uros_cap	nothing;
	int		ok;

	if (kr == KERN_SUCCESS)
		kr = one(&u, BLK_READ, 0, PAGE, 0);
	if (kr == KERN_SUCCESS) {
		memset(&n, 0, sizeof n);
		n.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		n.head.msgh_size = sizeof n;
		n.head.msgh_remote_port = blk_queue_window(u.q);
		n.head.msgh_id = MACH_NOTIFY_NO_SENDERS;
		n.ndr = NDR_record;
		n.count = 1;
		sent = mach_msg(&n.head, MACH_SEND_MSG, sizeof n, 0, MACH_PORT_NULL,
				MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		memset(&nothing, 0, sizeof nothing);
		asked_after = blkq_lend(blk_queue_window(u.q), nothing, &number, &bytes);
		after = one(&u, BLK_READ, 0, PAGE, 0);
	}
	ok = kr == KERN_SUCCESS && sent == KERN_SUCCESS && asked_after != KERN_SUCCESS
	     && asked_after != MACH_SEND_INVALID_DEST && after == KERN_SUCCESS;
	arm(ok);
	printf("blkq_test: %s [18] a window (0x%x) told that nobody has a right to it, by who "
	       "has one (0x%x): asked something after it, 0x%x, and read, 0x%x%s\n", k->what,
	       kr, sent, asked_after, after, ok ? "" : " -- WRONG");
	let_go(&u);
}

/* ---- what it costs ---- */

#define READS		2000

static void
costs(const struct kind *k)
{
	struct blk_request	r[32], *it[32];
	struct used		u;
	unsigned int		i, j;
	int64_t			t0, alone, together;

	if (use_disk(k->fast, 32, 32, &u) != KERN_SUCCESS)
		return;
	t0 = now_us();
	for (i = 0; i < READS; i++)
		(void) one(&u, BLK_READ, 8 * (i % 4096), PAGE, 0);
	alone = now_us() - t0;
	for (j = 0; j < 32; j++)
		it[j] = &r[j];
	t0 = now_us();
	for (i = 0; i < READS / 32; i++) {
		for (j = 0; j < 32; j++)
			r[j] = (struct blk_request){ .op = BLK_READ, .buffer = u.number,
				.offset = j * PAGE, .block = 8 * (i * 32 + j),
				.bytes = PAGE };
		(void) blk_submit(u.q, it, 32);
		for (j = 0; j < 32; j++)
			(void) blk_wait(u.q, &r[j]);
	}
	together = now_us() - t0;
	printf("blkq_test: %s: a read of 4 KiB takes %lld ns one at a time, and %lld with 32 "
	       "under way\n", k->what, (long long)alone * 1000 / READS,
	       (long long)together * 1000 / (READS / 32 * 32));
	let_go(&u);
}

int
main(int argc, char **argv)
{
	mach_port_t	host = MACH_PORT_NULL, wired, paged, security;
	unsigned int	i;

	if (bootstrap_ports(bootstrap_port, &host, &master, &wired, &paged, &security)
	    != KERN_SUCCESS)
		return 1;
	printf_init(master);
	if (argc == 3 && strcmp(argv[1], "client") == 0)
		return client(argv[2][0] - '0');
	printf("blkq_test: started\n");
	for (i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
		const struct kind	*k = &kinds[i];

		who_may(k);
		moves(k);
		a_window_holds(k);
		made_from_it(k);
		woken_once(k);
		held_back(k);
		many(k);
		one_bad(k);
		withdrawn(k);
		freed_under_way(k);
		more_than_its_depth(k);
		dies(k, (int)i);
		asked_beside(k);
		given_back(k);
		as_long_as_its_capability(k);
		eight_at_the_most(k);
		a_notice_of_ours(k);
		costs(k);
	}
	printf("blkq_test: %d of %d arms passed%s\n", passed, asked,
	       passed == asked && asked == 36 ? "" : " -- WRONG");
	return 0;
}
