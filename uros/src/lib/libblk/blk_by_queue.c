/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * A device of blk.h's by the queue of a disk that chora serves (#965).
 *
 * What a caller names is moved by the disk itself where that memory was lent to it, and
 * otherwise by way of pages of this file's own, which are lent when the device is opened:
 * a request is put together the same, and what goes by a copy is copied before it is given
 * or after it is answered.  All that one call asks for is under way together, as far as the
 * queue and those pages go.
 */

#include <mach.h>
#include <device/device_types.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blk_by_queue.h"
#include "blk_queue.h"
#include "blkq.h"			/* blkq.defs's client half */
#include "device_master.h"		/* the pages' */

#define PAGE		4096u
#define DEPTH		32		/* requests at a time, of all the threads */
#define TOGETHER	16		/* and of one call */
#define COPY_PAGES	64		/* a bit each */

struct by_queue {
	struct blk_queue	*q;
	mach_port_t		device_port;
	unsigned int		most;		/* bytes, from a page's start */

	vm_address_t		copies, kva;	/* the pages that copies go through */
	uint32_t		number;
	pthread_mutex_t		lock;
	pthread_cond_t		freed;
	uint64_t		taken;
	uint64_t		lost;		/* and of those, the disk's for good */
};

/* A part of what was asked for, that is one request. */
struct part {
	struct blk_request	r;
	vm_address_t		at;		/* the caller's memory, */
	vm_address_t		copy;		/* and where it is copied, or 0 */
	unsigned int		piece;
};

/* ---- the pages that copies go through ---- */

static uint64_t
run_of(unsigned int pages, unsigned int first)
{
	return (pages == 64 ? ~(uint64_t)0 : ((uint64_t)1 << pages) - 1) << first;
}

/* `pages' of them in a row, or 0; waited for if `wait', which is only for whoever has
 * none, and for as long as there are some that will be given back. */
static vm_address_t
copy_get(struct by_queue *w, unsigned int pages, int wait)
{
	unsigned int	i;
	vm_address_t	at = 0;
	int		to_come;

	pthread_mutex_lock(&w->lock);
	for (;;) {
		to_come = 0;
		for (i = 0; at == 0 && i + pages <= COPY_PAGES; i++) {
			if ((w->taken & run_of(pages, i)) == 0) {
				w->taken |= run_of(pages, i);
				at = w->copies + i * PAGE;
			}
			to_come |= (w->lost & run_of(pages, i)) == 0;
		}
		if (at != 0 || !wait || !to_come)
			break;
		(void)pthread_cond_wait(&w->freed, &w->lock);
	}
	pthread_mutex_unlock(&w->lock);
	return at;
}

/* Given back; or `lost', with a request that never ended, and those that wait for them
 * wait for others. */
static void
copy_put(struct by_queue *w, vm_address_t at, unsigned int pages, int lost)
{
	const uint64_t	run = run_of(pages, (unsigned int)((at - w->copies) / PAGE));

	pthread_mutex_lock(&w->lock);
	if (lost)
		w->lost |= run;
	else
		w->taken &= ~run;
	(void)pthread_cond_broadcast(&w->freed);
	pthread_mutex_unlock(&w->lock);
}

static unsigned int
pages_of(uint32_t bytes)
{
	return (bytes + PAGE - 1) / PAGE;
}

/* ---- pieces ---- */

/* Given, and waited for.  A piece fails with the first of its parts that does. */
static void
carry_out(struct by_queue *w, struct part *part, unsigned int n, struct blk_piece *p)
{
	struct blk_request	*it[TOGETHER] = { NULL };
	unsigned int		i;

	for (i = 0; i < n; i++)
		it[i] = &part[i].r;
	(void)blk_carry_out(w->q, it, n);
	for (i = 0; i < n; i++) {
		struct part	*t = &part[i];
		kern_return_t	kr = t->r.kr;

		if (kr == KERN_SUCCESS && t->r.moved != t->r.bytes)
			kr = D_IO_ERROR;
		if (kr != KERN_SUCCESS && p[t->piece].kr == KERN_SUCCESS)
			p[t->piece].kr = kr;
		if (t->copy == 0)
			continue;
		if (kr == KERN_SUCCESS && t->r.op == BLK_READ)
			memcpy((void *)t->at, (const void *)t->copy, t->r.bytes);
		/* One that never ended is the disk's still, and so is where it goes. */
		copy_put(w, t->copy, pages_of(t->r.bytes),
			 kr == KERN_OPERATION_TIMED_OUT);
	}
}

static void
by_queue_move(struct blk_dev *dev, int write, struct blk_piece *p, unsigned int count)
{
	struct by_queue	*w = dev->bd_of_way;
	struct part	part[TOGETHER];
	unsigned int	i, n = 0;

	for (i = 0; i < count; i++) {
		const struct blk_lent	*l = blk_lent_at(dev, p[i].at, p[i].bytes);
		vm_size_t		done;
		uint32_t		now;

		p[i].kr = p[i].bytes % dev->bd_rec_size == 0 ? KERN_SUCCESS
							     : D_INVALID_SIZE;
		if (p[i].kr != KERN_SUCCESS)
			continue;
		if (l != NULL && (p[i].at - l->va) % BLKQ_ALIGN != 0)
			l = NULL;
		for (done = 0; done < p[i].bytes; done += now) {
			struct part		*t = &part[n];
			const vm_address_t	at = p[i].at + done;
			const vm_size_t		left = p[i].bytes - done;

			now = l != NULL && (at - l->va) % PAGE != 0 ? w->most - PAGE
								     : w->most;
			if (now > left)
				now = (uint32_t)left;
			t->copy = 0;
			if (l == NULL) {
				/* Not waited for with others' in hand: those are
				 * carried out first. */
				t->copy = copy_get(w, pages_of(now), n == 0);
				if (t->copy == 0 && n != 0) {
					carry_out(w, part, n, p);
					n = 0;
					t = &part[0];
					t->copy = copy_get(w, pages_of(now), 1);
				}
				if (t->copy == 0) {
					if (p[i].kr == KERN_SUCCESS)
						p[i].kr = KERN_RESOURCE_SHORTAGE;
					break;
				}
				if (write)
					memcpy((void *)t->copy, (const void *)at, now);
			}
			t->at = at;
			t->piece = i;
			t->r = (struct blk_request){
				.op = write ? BLK_WRITE : BLK_READ,
				.buffer = l != NULL ? l->number : w->number,
				.offset = l != NULL ? at - l->va : t->copy - w->copies,
				.block = p[i].recnum + done / dev->bd_rec_size,
				.bytes = now,
			};
			if (++n == TOGETHER) {
				carry_out(w, part, n, p);
				n = 0;
			}
		}
	}
	if (n != 0)
		carry_out(w, part, n, p);
}

static kern_return_t
by_queue_lend(struct blk_dev *dev, uint64_t region, uint32_t *number)
{
	return blk_queue_lend(((struct by_queue *)dev->bd_of_way)->q, region, number);
}

static kern_return_t
by_queue_flush(struct blk_dev *dev)
{
	struct by_queue		*w = dev->bd_of_way;
	struct blk_request	r = { .op = BLK_FLUSH }, *it = &r;
	kern_return_t		kr;

	if (!blk_queue_about(w->q)->keeps_writes)
		return KERN_SUCCESS;
	kr = blk_carry_out(w->q, &it, 1);
	return kr == KERN_SUCCESS ? r.kr : kr;
}

/* The window first: its driver is done with the pages when nothing is under way, and the
 * kernel waits for it by itself. */
static void
by_queue_close(struct blk_dev *dev)
{
	struct by_queue	*w = dev->bd_of_way;

	blk_queue_close(w->q);
	(void)device_dma_free(w->device_port, DEVICE_DMA_NO_BDF, w->kva,
			      COPY_PAGES * PAGE);
	(void)pthread_mutex_destroy(&w->lock);
	(void)pthread_cond_destroy(&w->freed);
	free(w);
}

static const struct blk_way	by_queue = {
	.lend	= by_queue_lend,
	.move	= by_queue_move,
	.flush	= by_queue_flush,
	.close	= by_queue_close,
};

/* ---- opened ---- */

int
blk_is_queued(mach_port_t port, uint32_t *cap_type, uint64_t *all_ops)
{
	struct blkq_about	what;

	if (blkq_about(port, &what) != KERN_SUCCESS)
		return 0;
	*cap_type = RESOURCE_BLK_DEVICE;
	*all_ops = CAP_OP_BLK_READ | CAP_OP_BLK_WRITE;
	if (what.is != BLKQ_A_DISK) {
		*cap_type = RESOURCE_VOLUME;
		*all_ops = CAP_OP_VOLUME_READ | CAP_OP_VOLUME_WRITE;
		if (what.is != BLKQ_UROS_VOLUME)
			*all_ops |= CAP_OP_VOLUME_OTHERS;
	}
	return 1;
}

static int
copies_make(struct by_queue *w)
{
	vm_address_t		*list = NULL;
	mach_msg_type_number_t	n = 0;
	uint64_t		region = 0;
	kern_return_t		kr;

	kr = device_dma_alloc_sg(w->device_port, DEVICE_DMA_NO_BDF, COPY_PAGES,
				 mach_task_self(), &w->kva, &w->copies, &list, &n,
				 &region);
	if (kr != KERN_SUCCESS)
		return 0;
	(void)vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
	if (blk_queue_lend(w->q, region, &w->number) == KERN_SUCCESS)
		return 1;
	(void)device_dma_free(w->device_port, DEVICE_DMA_NO_BDF, w->kva,
			      COPY_PAGES * PAGE);
	return 0;
}

struct blk_dev *
blk_open_queued(const char *name, mach_port_t port, const struct uros_cap *cap,
		mach_port_t device_port)
{
	mach_port_t	window = MACH_PORT_NULL;
	struct by_queue	*w = NULL;
	struct blk_dev	*dev = NULL;
	kern_return_t	kr;

	kr = blkq_open(port, (uint32_t)cap->allowed_ops
			     & (CAP_OP_BLK_READ | CAP_OP_BLK_WRITE), *cap, &window);
	(void)mach_port_deallocate(mach_task_self(), port);
	if (kr == KERN_SUCCESS) {
		w = malloc(sizeof *w);
		if (w == NULL) {
			(void)mach_port_deallocate(mach_task_self(), window);
			kr = KERN_RESOURCE_SHORTAGE;
		}
	}
	if (kr == KERN_SUCCESS) {
		memset(w, 0, sizeof *w);
		w->device_port = device_port;
		kr = blk_queue_open(window, DEPTH, &w->q);
	}
	if (kr == KERN_SUCCESS && !copies_make(w)) {
		blk_queue_close(w->q);
		kr = KERN_RESOURCE_SHORTAGE;
	}
	if (kr == KERN_SUCCESS) {
		const struct blkq_about	*is = blk_queue_about(w->q);

		(void)pthread_mutex_init(&w->lock, NULL);
		(void)pthread_cond_init(&w->freed, NULL);
		w->most = is->most_bytes < COPY_PAGES * PAGE / 2 ? is->most_bytes
								 : COPY_PAGES * PAGE / 2;
		/* blk.h counts in 32 bits: of a larger disk, what those reach. */
		dev = blk_dev_make(name, blk_queue_window(w->q), is->block_bytes,
				   is->blocks > UINT32_MAX ? UINT32_MAX
				   : (unsigned int)is->blocks);
		if (dev != NULL) {
			dev->bd_way = &by_queue;
			dev->bd_of_way = w;
			dev->bd_read_only = !(is->ops & CAP_OP_BLK_WRITE);
			return dev;
		}
		blk_queue_close(w->q);
		(void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, w->kva,
				      COPY_PAGES * PAGE);
		kr = KERN_RESOURCE_SHORTAGE;
	}
	free(w);
	printf("blk: '%s' was not opened by its queue (kr=%d)%s\n", name, kr,
	       kr == D_ALREADY_OPEN ? ": somebody has it to write already" : "");
	return NULL;
}
