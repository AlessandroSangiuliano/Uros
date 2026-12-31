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
 *
 * 🔑 AND THE QUEUE IS THAT OF NOW (#968).  Its driver may die, and the HAL start another in
 * its place; then the same volume is opened again, by its name and with the same capability,
 * and what was not answered is asked again of the new one, from the same memory.  Done
 * twice it is as done once: nobody has been told that it is over, so nobody has asked for
 * anything that is to come after it.
 *
 * It is the same volume or none: a name leads to whoever has it, and what was meant for one
 * partition is not written on another that has come by its name.
 */

#include <mach.h>
#include <device/device_types.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mach/mach_traps.h>
#include <mach/thread_switch.h>
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>

#include "blk_by_queue.h"
#include "blk_driver.h"
#include "blk_queue.h"
#include "blkq.h"			/* blkq.defs's client half */
#include "device_master.h"		/* the pages' */

#define PAGE		4096u
#define DEPTH		32		/* requests at a time, of all the threads */
#define TOGETHER	16		/* and of one call */
#define COPY_PAGES	64		/* a bit each */
#define LOOK_MS		10		/* for a driver that is to come */

struct by_queue {
	mach_port_t		device_port;
	struct uros_cap		cap;		/* what it is opened with, each time, */
	uint32_t		ops;
	struct blkq_about	is;		/* and what it was the first */
	unsigned int		most;		/* bytes, from a page's start */

	pthread_mutex_t		turn;		/* the queue's: */
	pthread_cond_t		turned;
	struct blk_queue	*q;		/* NULL: there is none now */
	unsigned int		at_it;		/* threads, which it waits for to go */
	unsigned int		which;		/* of those that there have been */
	int			opening;	/* a thread is at having the next */

	vm_address_t		copies, kva;	/* the pages that copies go through */
	uint64_t		region;
	uint32_t		number;
	pthread_mutex_t		lock;
	pthread_cond_t		freed;
	uint64_t		taken;
	uint64_t		lost;		/* and of those, the disk's for good */
};

/* A part of what was asked for, that is one request. */
struct part {
	struct blk_request	r;		/* the first: a request's part is itself */
	const struct blk_lent	*lent;		/* its buffer; NULL: the copies' */
	vm_address_t		at;		/* the caller's memory, */
	vm_address_t		copy;		/* and where it is copied, or 0 */
	unsigned int		piece;
};
_Static_assert(offsetof(struct part, r) == 0, "ask() has a part by its request");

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

/* ---- the queue of now ---- */

/* What a message to a window that is no more is answered. */
static int
window_ended(kern_return_t kr)
{
	return kr == KERN_TERMINATED || kr == MACH_SEND_INVALID_DEST ||
	       kr == MIG_SERVER_DIED || kr == MACH_RCV_PORT_DIED;
}

/* A queue on the volume at `port', with the copies' pages lent. */
static struct blk_queue *
queue_on(struct by_queue *w, mach_port_t port, kern_return_t *why)
{
	mach_port_t		window = MACH_PORT_NULL;
	struct blk_queue	*q = NULL;

	*why = blkq_open(port, w->ops, w->cap, &window);
	if (*why == KERN_SUCCESS)
		*why = blk_queue_open(window, DEPTH, &q);
	if (*why != KERN_SUCCESS)
		return NULL;
	*why = blk_queue_lend(q, w->region, &w->number);
	if (*why == KERN_SUCCESS)
		return q;
	blk_queue_close(q);
	return NULL;
}

static int
is_the_same(const struct blkq_about *was, const struct blkq_about *is)
{
	return is->blocks == was->blocks && is->block_bytes == was->block_bytes &&
	       is->most_bytes >= was->most_bytes && is->is == was->is &&
	       is->identity == was->identity &&
	       memcmp(is->serial, was->serial, sizeof is->serial) == 0;
}

/*
 * The port that the volume is found at, by its name; and where nobody has the name, waited
 * for if `wait', for as long as there is to be a driver that would.  What ends the wait is
 * what the HAL says of that, and no time (#520): the driver is asked after first, so that
 * one that serves already, and has no such name, has none.
 */
static mach_port_t
found_again(const struct blk_dev *dev, const struct by_queue *w, int wait)
{
	for (;;) {
		const enum blk_driver	is = wait ? blk_driver_of(w->is.device)
						  : BLK_DRIVER_NONE;
		const mach_port_t	port = blk_find(name_server_port, dev->bd_name, 0);

		if (MACH_PORT_VALID(port))
			return port;
		if (!wait || is != BLK_DRIVER_TO_COME)
			return MACH_PORT_NULL;
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, LOOK_MS);
	}
}

/* What was lent to the queue before, to this one. */
static kern_return_t
lent_again(struct blk_dev *dev, struct blk_queue *q)
{
	kern_return_t	kr = KERN_SUCCESS;
	unsigned int	i;

	for (i = 0; kr == KERN_SUCCESS && i < dev->bd_n_lent; i++)
		kr = blk_queue_lend(q, dev->bd_lent[i].region, &dev->bd_lent[i].number);
	return kr;
}

/* By the thread that has said that it is `opening': nobody is at any queue. */
static struct blk_queue *
open_again(struct blk_dev *dev, int wait)
{
	struct by_queue		*w = dev->bd_of_way;
	struct blk_queue	*q = NULL;
	kern_return_t		kr = KERN_TERMINATED;
	mach_port_t		port;

	/* A driver may die at any of what it is asked, and there is another to come. */
	do {
		port = found_again(dev, w, wait);
		if (!MACH_PORT_VALID(port))
			break;
		q = queue_on(w, port, &kr);
		(void)mach_port_deallocate(mach_task_self(), port);
		if (q != NULL && !is_the_same(&w->is, blk_queue_about(q))) {
			blk_queue_close(q);
			printf("blk: '%s' is open no more: what has that name now is another "
			       "one (#968)\n", dev->bd_name);
			return NULL;
		}
		if (q != NULL && (kr = lent_again(dev, q)) != KERN_SUCCESS) {
			blk_queue_close(q);
			q = NULL;
		}
	} while (q == NULL && wait && window_ended(kr));
	if (q != NULL) {
		dev->bd_port = blk_queue_window(q);
		printf("blk: '%s' is open again, by the driver that was started in the place "
		       "of its own (#968)\n", dev->bd_name);
	} else if (wait)
		printf("blk: '%s' is open no more: its driver has ended, and %s (kr=0x%x) "
		       "(#968)\n", dev->bd_name, MACH_PORT_VALID(port) ? "the next does "
		       "not give it" : "there is none to come", kr);
	return q;
}

/* The queue, for the calling thread to be at, and which it is.  Where there is none, since
 * no driver was to come, one is looked for once.  NULL: there is none still. */
static struct blk_queue *
queue_have(struct blk_dev *dev, unsigned int *which)
{
	struct by_queue		*w = dev->bd_of_way;
	struct blk_queue	*q;
	int			looked = 0;

	pthread_mutex_lock(&w->turn);
	while (w->q == NULL && !(looked && !w->opening)) {
		if (w->opening) {
			(void)pthread_cond_wait(&w->turned, &w->turn);
			continue;
		}
		looked = w->opening = 1;
		pthread_mutex_unlock(&w->turn);
		q = open_again(dev, 0);
		pthread_mutex_lock(&w->turn);
		w->q = q;
		w->which++;
		w->opening = 0;
		(void)pthread_cond_broadcast(&w->turned);
	}
	q = w->q;
	*which = w->which;
	w->at_it += q != NULL;
	pthread_mutex_unlock(&w->turn);
	return q;
}

static void
queue_leave(struct by_queue *w)
{
	pthread_mutex_lock(&w->turn);
	if (--w->at_it == 0)
		(void)pthread_cond_broadcast(&w->turned);
	pthread_mutex_unlock(&w->turn);
}

/* That one is no more, says a thread that was at it and has left.  Whether there is another:
 * the first to say so has it, and the others wait for that. */
static int
queue_lost(struct blk_dev *dev, unsigned int which)
{
	struct by_queue		*w = dev->bd_of_way;
	struct blk_queue	*q;
	int			there;

	pthread_mutex_lock(&w->turn);
	while (w->which == which) {
		if (w->opening) {
			(void)pthread_cond_wait(&w->turned, &w->turn);
			continue;
		}
		w->opening = 1;
		q = w->q;
		w->q = NULL;
		while (w->at_it != 0)
			(void)pthread_cond_wait(&w->turned, &w->turn);
		pthread_mutex_unlock(&w->turn);
		blk_queue_close(q);
		q = open_again(dev, 1);
		pthread_mutex_lock(&w->turn);
		w->q = q;
		w->which++;
		w->opening = 0;
		(void)pthread_cond_broadcast(&w->turned);
	}
	there = w->q != NULL;
	pthread_mutex_unlock(&w->turn);
	return there;
}

/*
 * The requests given, all of them, and waited for; and those that a driver did not live to
 * answer asked again, of the next.  Each is its part's, by which its buffer is known: the
 * same one has another number with another driver.
 */
static void
ask(struct blk_dev *dev, struct blk_request **it, unsigned int n)
{
	struct by_queue		*w = dev->bd_of_way;
	struct blk_queue	*q;
	unsigned int		which, i, left;

	while (n != 0) {
		q = queue_have(dev, &which);
		if (q == NULL) {
			for (i = 0; i < n; i++) {
				it[i]->kr = KERN_TERMINATED;
				it[i]->moved = 0;
			}
			return;
		}
		for (i = 0; i < n; i++) {
			const struct part	*t = (const struct part *)it[i];

			it[i]->buffer = t->lent != NULL ? t->lent->number : w->number;
		}
		(void)blk_carry_out(q, it, n);
		queue_leave(w);
		for (left = i = 0; i < n; i++)
			if (it[i]->kr == KERN_TERMINATED)
				it[left++] = it[i];
		n = left;
		if (n != 0 && !queue_lost(dev, which))
			return;
	}
}

/* ---- pieces ---- */

/* Given, and waited for.  A piece fails with the first of its parts that does. */
static void
carry_out(struct blk_dev *dev, struct part *part, unsigned int n, struct blk_piece *p)
{
	struct by_queue		*w = dev->bd_of_way;
	struct blk_request	*it[TOGETHER] = { NULL };
	unsigned int		i;

	for (i = 0; i < n; i++)
		it[i] = &part[i].r;
	ask(dev, it, n);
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
					carry_out(dev, part, n, p);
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
			t->lent = l;
			t->r = (struct blk_request){
				.op = write ? BLK_WRITE : BLK_READ,
				.offset = l != NULL ? at - l->va : t->copy - w->copies,
				.block = p[i].recnum + done / dev->bd_rec_size,
				.bytes = now,
			};
			if (++n == TOGETHER) {
				carry_out(dev, part, n, p);
				n = 0;
			}
		}
	}
	if (n != 0)
		carry_out(dev, part, n, p);
}

static kern_return_t
by_queue_lend(struct blk_dev *dev, uint64_t region, uint32_t *number)
{
	struct by_queue		*w = dev->bd_of_way;
	struct blk_queue	*q;
	unsigned int		which;
	kern_return_t		kr;

	do {
		q = queue_have(dev, &which);
		if (q == NULL)
			return KERN_TERMINATED;
		kr = blk_queue_lend(q, region, number);
		queue_leave(w);
	} while (window_ended(kr) && queue_lost(dev, which));
	return kr;
}

static kern_return_t
by_queue_flush(struct blk_dev *dev)
{
	const struct by_queue	*w = dev->bd_of_way;
	struct part		t = { .r = { .op = BLK_FLUSH } };
	struct blk_request	*it = &t.r;

	if (!w->is.keeps_writes)
		return KERN_SUCCESS;
	ask(dev, &it, 1);
	return t.r.kr;
}

static void
by_queue_free(struct by_queue *w)
{
	if (w->kva != 0)
		(void)device_dma_free(w->device_port, DEVICE_DMA_NO_BDF, w->kva,
				      COPY_PAGES * PAGE);
	(void)pthread_mutex_destroy(&w->turn);
	(void)pthread_cond_destroy(&w->turned);
	(void)pthread_mutex_destroy(&w->lock);
	(void)pthread_cond_destroy(&w->freed);
	memset(&w->cap, 0, sizeof w->cap);
	free(w);
}

/* The window first: its driver is done with the pages when nothing is under way, and the
 * kernel waits for it by itself. */
static void
by_queue_close(struct blk_dev *dev)
{
	struct by_queue	*w = dev->bd_of_way;

	if (w->q != NULL)
		blk_queue_close(w->q);
	by_queue_free(w);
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

static kern_return_t
copies_make(struct by_queue *w)
{
	vm_address_t		*list = NULL;
	mach_msg_type_number_t	n = 0;
	kern_return_t		kr;

	kr = device_dma_alloc_sg(w->device_port, DEVICE_DMA_NO_BDF, COPY_PAGES,
				 mach_task_self(), &w->kva, &w->copies, &list, &n,
				 &w->region);
	if (kr == KERN_SUCCESS)
		(void)vm_deallocate(mach_task_self(), (vm_address_t)list,
				    n * sizeof *list);
	else
		w->kva = 0;
	return kr;
}

struct blk_dev *
blk_open_queued(const char *name, mach_port_t port, const struct uros_cap *cap,
		mach_port_t device_port)
{
	struct by_queue	*w = malloc(sizeof *w);
	struct blk_dev	*dev = NULL;
	kern_return_t	kr = KERN_RESOURCE_SHORTAGE;

	if (w != NULL) {
		memset(w, 0, sizeof *w);
		(void)pthread_mutex_init(&w->turn, NULL);
		(void)pthread_cond_init(&w->turned, NULL);
		(void)pthread_mutex_init(&w->lock, NULL);
		(void)pthread_cond_init(&w->freed, NULL);
		w->device_port = device_port;
		w->cap = *cap;
		w->ops = (uint32_t)cap->allowed_ops
			 & (CAP_OP_BLK_READ | CAP_OP_BLK_WRITE);
		kr = copies_make(w);
	}
	if (kr == KERN_SUCCESS)
		w->q = queue_on(w, port, &kr);
	if (kr == KERN_SUCCESS) {
		w->is = *blk_queue_about(w->q);
		w->most = w->is.most_bytes < COPY_PAGES * PAGE / 2 ? w->is.most_bytes
								   : COPY_PAGES * PAGE / 2;
		/* blk.h counts in 32 bits: of a larger disk, what those reach. */
		dev = blk_dev_make(name, blk_queue_window(w->q), w->is.block_bytes,
				   w->is.blocks > UINT32_MAX ? UINT32_MAX
				   : (unsigned int)w->is.blocks);
		if (dev != NULL) {
			dev->bd_way = &by_queue;
			dev->bd_of_way = w;
			dev->bd_read_only = !(w->is.ops & CAP_OP_BLK_WRITE);
			return dev;
		}
		blk_queue_close(w->q);
		kr = KERN_RESOURCE_SHORTAGE;
	}
	if (w != NULL)
		by_queue_free(w);
	printf("blk: '%s' was not opened by its queue (kr=%d)%s\n", name, kr,
	       kr == D_ALREADY_OPEN ? ": somebody has it to write already" : "");
	return NULL;
}
