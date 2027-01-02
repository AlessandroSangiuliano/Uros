/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/* virtio_blk.c -- see virtio_blk.h. */

#include "virtio_blk.h"

#include <mach.h>
#include <string.h>

/* What the disk offers and this takes (§5.2.3).  Not FLUSH, which is for a driver
 * that sends flushes: one that does not take it may count on a device that writes
 * through (§5.2.5.1). */
#define F_SEG_MAX		((uint64_t)1 << 2)
#define F_RO			((uint64_t)1 << 5)
#define F_BLK_SIZE		((uint64_t)1 << 6)
#define F_FLUSH			((uint64_t)1 << 9)

/* struct virtio_blk_config (§5.2.4). */
#define CONFIG_CAPACITY		0u	/* 64 bits, in sectors of 512 */
#define CONFIG_SEG_MAX		12u
#define CONFIG_BLK_SIZE		20u

#define STATUS_OK		0u
#define STATUS_NONE		0xFFu	/* ours, for one that is not back */
#define GET_ID_MS		10000
#define GET_ID_BYTES		20u

/*
 * A slot's part of the memory: what the device reads before the data, the byte
 * that it writes after it, and the chain that ties them, where the queue's own
 * descriptors need not (§2.7.5.3).
 */
struct slot {
	struct {
		uint32_t	type;
		uint32_t	reserved;
		uint64_t	sector;
	}			request;
	uint8_t			status;
	uint8_t			pad[15];
	struct virtq_desc	chain[VIRTIO_BLK_PAGES + 2];
};
_Static_assert(sizeof(struct slot) % 16 == 0, "a table begins on 16 bytes");

/* The descriptors of one request in the queue itself, without INDIRECT_DESC. */
#define CHAIN			(VIRTIO_BLK_PAGES + 2)

static struct slot *
slot_of(const struct virtio_blk *b, unsigned int s)
{
	return (struct slot *)((uintptr_t)b->memory.va + b->slots_at) + s;
}

static uint64_t
slot_at(const struct virtio_blk *b, unsigned int s, size_t in)
{
	return b->memory.device_addr + b->slots_at + s * sizeof(struct slot) + in;
}

static uint16_t
head_of(const struct virtio_blk *b, unsigned int s)
{
	return (uint16_t)(b->indirect ? s : s * CHAIN);
}

static void
blk_give(void *arg, unsigned int s)
{
	struct virtio_blk	*b = arg;

	virtio_queue_give(&b->q, head_of(b, s));
}

/*
 * The device says which it is done with by the chain, in the order that it was
 * done with them, and so each is known for the one that it is: a request that was
 * given up on and comes back late is nobody else's answer (#730).
 */
static uint64_t
blk_over(void *arg, uint64_t given, uint64_t *failed)
{
	struct virtio_blk	*b = arg;
	uint64_t		over = 0;
	uint32_t		head, wrote;
	unsigned int		s;

	/* How much it wrote is not asked: the status says whether it did. */
	while (virtio_queue_done(&b->q, &head, &wrote)) {
		s = b->indirect ? head : head / CHAIN;
		if (s >= DRIVER_COMMANDS_MAX || !(given & ((uint64_t)1 << s)))
			continue;
		over |= (uint64_t)1 << s;
		if (*(volatile uint8_t *)&slot_of(b, s)->status != STATUS_OK) {
			b->status = slot_of(b, s)->status;
			*failed |= (uint64_t)1 << s;
		}
	}
	return over;
}

static const struct driver_commands_ops blk_commands = { blk_give, blk_over };

static void
blk_rang(void *arg)
{
	driver_commands_look(&((struct virtio_blk *)arg)->commands);
}

/* A request of `type': its data and its status tied to it in a chain, what the device
 * reads first, and then what it writes (§2.7.4.2). */
static void
write_request(struct virtio_blk *b, unsigned int s, uint32_t type, uint64_t sector,
	      const struct driver_segment *seg, unsigned int segments)
{
	struct slot		*slot = slot_of(b, s);
	struct virtq_desc	*c = b->indirect ? slot->chain
						 : b->q.desc + head_of(b, s);
	const unsigned int	base = b->indirect ? 0 : head_of(b, s);
	const uint16_t		ways = type != VIRTIO_BLK_T_OUT
				       ? VIRTQ_DESC_F_NEXT | VIRTQ_DESC_F_WRITE
				       : VIRTQ_DESC_F_NEXT;
	unsigned int		i;

	slot->request.type = type;
	slot->request.reserved = 0;
	slot->request.sector = sector;
	slot->status = STATUS_NONE;

	c[0] = (struct virtq_desc){
		slot_at(b, s, offsetof(struct slot, request)),
		sizeof slot->request, VIRTQ_DESC_F_NEXT, (uint16_t)(base + 1) };
	for (i = 1; i <= segments; i++)
		c[i] = (struct virtq_desc){ seg[i - 1].at, seg[i - 1].bytes, ways,
					    (uint16_t)(base + i + 1) };
	c[i] = (struct virtq_desc){
		slot_at(b, s, offsetof(struct slot, status)), 1,
		VIRTQ_DESC_F_WRITE, 0 };
	if (b->indirect)
		b->q.desc[s] = (struct virtq_desc){
			slot_at(b, s, offsetof(struct slot, chain)),
			(uint32_t)((i + 1) * sizeof(struct virtq_desc)),
			VIRTQ_DESC_F_INDIRECT, 0 };
}

kern_return_t
virtio_blk_request(struct virtio_blk *b, uint32_t type, uint64_t sector,
		   const uint64_t *pages, unsigned int bytes, unsigned int ms)
{
	struct driver_segment	seg[VIRTIO_BLK_PAGES];
	unsigned int		i, left = bytes;
	kern_return_t		kr;
	int			s;

	if (bytes > b->pages * VIRTIO_BLK_PAGE)
		return KERN_INVALID_ARGUMENT;
	for (i = 0; left != 0; i++) {
		seg[i] = (struct driver_segment){ pages[i], left < VIRTIO_BLK_PAGE
						  ? left : VIRTIO_BLK_PAGE, 0 };
		left -= seg[i].bytes;
	}
	s = driver_command_begin(&b->commands);
	if (s < 0)
		return KERN_RESOURCE_SHORTAGE;
	write_request(b, (unsigned int)s, type, sector, seg, i);
	driver_command_give(&b->commands, (unsigned int)s);
	kr = driver_command_wait(&b->commands, (unsigned int)s, ms);
	driver_command_end(&b->commands, (unsigned int)s);
	return kr;
}

int
virtio_blk_write_command(void *arg, unsigned int slot,
			 const struct driver_disk_command *c)
{
	struct virtio_blk	*b = arg;

	write_request(b, slot, c->what == DRIVER_DISK_READ ? VIRTIO_BLK_T_IN
		      : c->what == DRIVER_DISK_WRITE ? VIRTIO_BLK_T_OUT
		      : VIRTIO_BLK_T_FLUSH,
		      c->block * (b->sector_bytes / VIRTIO_BLK_SECTOR), c->segment,
		      c->segments);
	return 1;
}

kern_return_t
virtio_blk_move(struct virtio_blk *b, uint64_t lba, unsigned int sectors,
		const uint64_t *pages, int write, unsigned int ms)
{
	if (sectors == 0 ||
	    sectors > b->pages * VIRTIO_BLK_PAGE / b->sector_bytes ||
	    lba >= b->sectors || sectors > b->sectors - lba)
		return KERN_INVALID_ARGUMENT;
	if (write && b->read_only)
		return KERN_NO_ACCESS;
	return virtio_blk_request(b, write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN,
				  lba * (b->sector_bytes / VIRTIO_BLK_SECTOR),
				  pages, sectors * b->sector_bytes, ms);
}

/* What the disk says of itself, by its configuration and a first request. */
static int
identify(struct virtio_blk *b)
{
	struct driver	*d = b->v.d;
	uint64_t	at = slot_at(b, b->commands.n, 0);
	kern_return_t	kr;

	b->read_only = (b->v.features & F_RO) != 0;
	/* One that was not agreed with on flushes has a write down when it says that it
	 * is done (§5.2.6.2). */
	b->keeps_writes = (b->v.features & F_FLUSH) != 0;
	b->sector_bytes = b->v.features & F_BLK_SIZE
			  ? virtio_config32(&b->v, CONFIG_BLK_SIZE)
			  : VIRTIO_BLK_SECTOR;
	if (b->sector_bytes < VIRTIO_BLK_SECTOR ||
	    b->sector_bytes > VIRTIO_BLK_PAGE ||
	    (b->sector_bytes & (b->sector_bytes - 1)) != 0) {
		driver_log(d, "its blocks are of %u bytes: not driven",
			   b->sector_bytes);
		return 0;
	}
	b->sectors = virtio_config64(&b->v, CONFIG_CAPACITY)
		     / (b->sector_bytes / VIRTIO_BLK_SECTOR);
	kr = virtio_blk_request(b, VIRTIO_BLK_T_GET_ID, 0, &at, GET_ID_BYTES,
				GET_ID_MS);
	if (kr == KERN_SUCCESS) {
		memcpy(b->serial, slot_of(b, b->commands.n), GET_ID_BYTES);
		driver_text(b->serial);
	} else if (kr == KERN_OPERATION_TIMED_OUT) {
		driver_log(d, "it was asked who it is, and did not answer in %u ms",
			   GET_ID_MS);
		return 0;
	}
	driver_log(d, "serial \"%s\", %llu sectors of %u bytes%s, %u requests at a "
		   "time of %u pages at the most, %s", b->serial,
		   (unsigned long long)b->sectors, b->sector_bytes,
		   b->read_only ? ", only read" : "", b->commands.n, b->pages,
		   b->indirect ? "each a chain of its own" :
		   "chained in the queue");
	return 1;
}

/* What virtio_blk_open() does once the device is open: whatever way out it takes,
 * virtio_blk_close() gives back what it had. */
static int
bring_up(struct virtio_blk *b)
{
	struct driver	*d = b->v.d;
	unsigned int	most, size, slots;

	most = virtio_queue_most(&b->v, 0);
	b->indirect = (b->v.features & VIRTIO_F_INDIRECT_DESC) != 0;
	b->pages = VIRTIO_BLK_PAGES;
	if (b->v.features & F_SEG_MAX &&
	    virtio_config32(&b->v, CONFIG_SEG_MAX) < b->pages)
		b->pages = virtio_config32(&b->v, CONFIG_SEG_MAX);

	/* With a chain in each slot one descriptor a request is enough, and the
	 * queue is cut to as many as are ever given; without, a request takes as
	 * many descriptors as it can have parts. */
	for (size = 1; size * 2 <= most &&
	     (!b->indirect || size < DRIVER_COMMANDS_MAX); size *= 2)
		;
	/* No chain is longer than its queue (§2.7.5.3.1). */
	if (size > 2 && b->pages > size - 2)
		b->pages = size - 2;
	slots = b->indirect ? size : size / CHAIN;
	if (slots > DRIVER_COMMANDS_MAX)
		slots = DRIVER_COMMANDS_MAX;
	if (size <= 2 || size > most || slots == 0 || b->pages == 0) {
		driver_log(d, "its queue has %u entries, too few for a request",
			   most);
		return 0;
	}

	/* The queue, the slots, and one more for what identify() asks. */
	b->slots_at = (unsigned int)virtio_queue_bytes(size);
	if (driver_dma_alloc(d, b->slots_at + (slots + 1) * sizeof(struct slot),
			     &b->memory) != KERN_SUCCESS) {
		driver_log(d, "no memory for %u requests", slots);
		return 0;
	}
	driver_commands_depth(&b->commands, slots);
	if (!virtio_queue_start(&b->v, &b->q, 0, size,
				(void *)(uintptr_t)b->memory.va,
				b->memory.device_addr))
		return 0;
	virtio_ready(&b->v);
	return identify(b);
}

int
virtio_blk_open(struct virtio_blk *b, struct driver *d)
{
	memset(b, 0, sizeof *b);
	/* Before the interrupt, which looks at them, and which others can ring where
	 * it is a line that the disk shares. */
	if (driver_commands_init(&b->commands, d, &blk_commands, b,
				 DRIVER_COMMANDS_MAX) != KERN_SUCCESS)
		return -1;
	if (virtio_open(&b->v, d, VIRTIO_F_INDIRECT_DESC | F_SEG_MAX | F_RO
			| F_BLK_SIZE | F_FLUSH, blk_rang, b) > 0 && bring_up(b))
		return 1;
	virtio_blk_close(b);
	return -1;
}

/* The reset first, after which the device has nothing of ours to read or write. */
void
virtio_blk_close(struct virtio_blk *b)
{
	int	at_rest;

	if (b->v.d == NULL)
		return;
	at_rest = virtio_reset(&b->v);
	virtio_close(&b->v);
	driver_commands_end(&b->commands);
	if (at_rest)
		driver_dma_free(b->v.d, &b->memory);
	else
		driver_dma_leave(b->v.d, &b->memory);
}
