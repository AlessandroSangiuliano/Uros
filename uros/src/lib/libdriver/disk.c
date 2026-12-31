/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * A module's disks, served (#965): driver_disk.h says what a module gives, and
 * <blkq_types.h> and blkq.defs what a client is given.  What there is to open, volumes.c
 * knows: a disk's whole, and its partitions (#967).
 *
 * Three kinds of thread meet here.  chora's control thread serves the ports: it makes the
 * windows and ends them, and nobody else does.  Each window with a queue has a thread of
 * its own, which takes requests off the ring and gives them to the disk; it is this one
 * that sleeps when the disk has all that it holds.  And whoever sees a command over, the
 * interrupt's thread in nearly every case, answers it.
 *
 * 🔴 WHAT A CLIENT WROTE IS READ ONCE, and what was read is what is checked and used: the
 * ring is memory that it writes all the while (#715).
 *
 * 🔴 AND NOTHING HERE WAITS FOR A CLIENT.  A request is the client's until it has taken the
 * answer off its ring, and it may have `depth' of them: so there is a record here for each,
 * and room for its answer, whatever the client does.  One that has more has broken the only
 * rule there is, and its window ends: whoever waits at it learns so from its port.
 */

#include "volumes.h"

#include <mach.h>
#include <mach/cap_name_hash.h>
#include <mach/mach_interface.h>
#include <mach/mach_traps.h>		/* urmach_cap_verify(), _epoch() */
#include <mach/notify.h>
#include <mach/thread_switch.h>
#include <mach/urmach_futex.h>
#include <mach/urmach_identity.h>	/* urmach_msg_sender() */
#include <device/device_types.h>	/* D_IO_ERROR and the others */
#include <flipc2.h>
#include <libcap.h>			/* cap_self() */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blkq_types.h"
#include "blkq_server.h"		/* blkq.defs's server half */

#define PAGE		4096u
#define WINDOWS_MAX	64		/* of this device's, all disks together */
#define MOVE_MS		30000		/* what a disk is given for a request, */
#define FLUSH_MS	60000		/* and for one that empties its cache */
#define SLOT_MS		1000		/* asleep for a slot, before a look around */
#define LOOKS		64		/* at the ring, before sleeping on it: more
					 * is worth nothing (docs/flipc2.md 6.0) */
#define ALL_OPS		((uint32_t)(CAP_OP_BLK_READ | CAP_OP_BLK_WRITE))

/* What a volume was opened with.  Every window that comes of it holds while it does. */
struct grant {
	unsigned int		windows;	/* that rest on it */
	struct uros_cap		cap;
	uint64_t		presenter;
	uint32_t		type;
	uint32_t		op;
	uint64_t		id;
	uint32_t		epoch;		/* the revocations', when it last held */
	kern_return_t		refused;
};

enum state { FREE, GIVEN, AGAIN };

/* A request that was taken and not answered. */
struct request {
	struct queue			*q;
	unsigned int			state;
	uint64_t			cookie;
	uint32_t			opcode;
	struct driver_disk_command	c;
	struct driver_lent		*lent;		/* held; NULL: a flush */
	uint64_t			offset;		/* in it */
	int				alone;		/* it is, this time */
	unsigned int			slot;		/* while GIVEN, */
	uint32_t			number;
	int64_t				late_at;
};

/* What a window's thread is told, in `told': a bit each. */
enum { STOP = 1, ASK_AGAIN = 2 };

struct queue {
	struct window		*w;
	flipc2_channel_t	requests, answers;
	unsigned int		depth;
	uint32_t		taken;		/* so far, as the rings count */
	volatile uint32_t	told;		/* slept on once it is broken */
	volatile uint32_t	in_use;		/* by requests under way, and by who
						 * tells it something; slept on at its
						 * end, for it goes when it is 0 */

	pthread_mutex_t		lock;		/* the ring of answers, whose
						 * producers are two threads */
	/* A clock is asked seldom: when the time stamp counter says that a good
	 * part of a second is gone. */
	uint64_t		tsc;
	int64_t			ms;

	struct request		r[BLKQ_DEPTH_MAX];
};

struct window {
	struct window		*next;
	struct driver_disk	*disk;
	const struct volume	*volume;	/* that was opened; until this has ended */
	uint64_t		first, blocks;	/* of the disk's */
	uint32_t		ops;
	int			whole;		/* of the disk's: its table is in reach */
	unsigned int		number;		/* never used twice */
	unsigned int		maker;		/* the one it was made from, or 0 */
	struct grant		*grant;
	mach_port_t		port;
	struct queue		*queue;		/* or NULL */
	pthread_mutex_t		lock;		/* the buffers, */
	struct driver_lent	*buffer[BLKQ_BUFFERS];
};

static struct driver		*the_driver;
static struct driver_disk	*disks;
static unsigned int		n_disks;

/* The control thread's. */
static struct window		*windows;
static struct window		*ending;	/* their threads have not finished */
static unsigned int		n_windows;	/* of both */
static unsigned int		last_number;
static uint64_t			sender;		/* of the message served */

static void	parked_again(struct driver_disk *k);

static pthread_mutex_t		grants_lock = PTHREAD_MUTEX_INITIALIZER;

/* For the log. */
static const char *
called(const struct driver_disk *k)
{
	return k->whole->name[BY_PLACE].is;
}

/* ---- what a disk was opened with ---- */

/* Whether it holds still: asked again when anything has been revoked since. */
static kern_return_t
grant_holds(struct grant *g)
{
	uint32_t	now = (uint32_t)urmach_cap_epoch();
	kern_return_t	kr;

	if (__atomic_load_n(&g->epoch, __ATOMIC_ACQUIRE) == now)
		return KERN_SUCCESS;
	pthread_mutex_lock(&grants_lock);
	if (g->refused == KERN_SUCCESS)
		g->refused = urmach_cap_verify(&g->cap, g->presenter, g->type,
					       g->op, g->id);
	kr = g->refused;
	if (kr == KERN_SUCCESS)
		__atomic_store_n(&g->epoch, now, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&grants_lock);
	return kr;
}

static void
grant_let_go(struct grant *g)
{
	unsigned int	left;

	pthread_mutex_lock(&grants_lock);
	left = --g->windows;
	pthread_mutex_unlock(&grants_lock);
	if (left == 0)
		free(g);
}

/* ---- answers ---- */

static void
answer(struct queue *q, uint64_t cookie, uint32_t opcode, kern_return_t kr,
       uint32_t bytes)
{
	struct flipc2_desc	*a;

	pthread_mutex_lock(&q->lock);
	a = flipc2_produce_reserve(q->answers);
	/* There is room, unless the client says that it has read what is not there:
	 * then it has lost an answer. */
	if (a != NULL) {
		memset(a, 0, sizeof *a);
		a->opcode = opcode;
		a->cookie = cookie;
		a->data_length = kr == KERN_SUCCESS ? bytes : 0;
		a->status = (uint32_t)kr;
		flipc2_produce_commit(q->answers);
	}
	pthread_mutex_unlock(&q->lock);
}

/*
 * 🔴 WHOEVER TOUCHES A QUEUE IS COUNTED, if it is not the queue's own thread: that one
 * frees it when it has been told to stop and nobody is counted any more.  Nothing of it is
 * read after leave().
 */
static void
enter(struct queue *q)
{
	(void)__atomic_add_fetch(&q->in_use, 1, __ATOMIC_SEQ_CST);
}

static void
leave(struct queue *q)
{
	const uint32_t	stops = __atomic_load_n(&q->told, __ATOMIC_SEQ_CST) & STOP;

	/* The wake is by the address alone, whatever is there by then; one that was
	 * told to stop since looks again by itself. */
	if (__atomic_sub_fetch(&q->in_use, 1, __ATOMIC_SEQ_CST) == 0 && stops)
		(void)urmach_futex((unsigned int *)(uintptr_t)&q->in_use,
				   URMACH_FUTEX_WAKE | URMACH_FUTEX_PRIVATE, 1, 0,
				   NULL);
}

/* A request that was taken is over.  Its record first, which the client may need for
 * the next as soon as it has this answer. */
static void
finish(struct request *r, kern_return_t kr)
{
	struct queue		*q = r->q;
	struct driver_lent	*lent = r->lent;
	const uint64_t		cookie = r->cookie;
	const uint32_t		opcode = r->opcode, bytes = r->c.bytes;

	__atomic_store_n(&r->state, FREE, __ATOMIC_RELEASE);
	if (lent != NULL)
		driver_lent_drop(the_driver, lent);
	answer(q, cookie, opcode, kr, bytes);
	leave(q);
}

/* The queue's thread is to look at `told', wherever it sleeps.  The caller is counted. */
static void
tell(struct queue *q, uint32_t what)
{
	(void)__atomic_fetch_or(&q->told, what, __ATOMIC_SEQ_CST);
	flipc2_rouse_consumer(q->requests, &q->told);
	(void)urmach_futex((unsigned int *)(uintptr_t)&q->told,
			   URMACH_FUTEX_WAKE | URMACH_FUTEX_PRIVATE, 1, 0, NULL);
}

/* ---- requests, given ---- */

/*
 * The command of `r' is over, as whoever saw it says.
 *
 * 🔑 IT MAY HAVE FAILED FOR ANOTHER'S SAKE.  After some errors a disk's port has dropped
 * all that it had, and which command was at fault it says of none.  So one that failed
 * beside others is asked again by itself, once, and what it is answered then is its own.
 */
static void
over(void *its, unsigned int slot, kern_return_t kr, unsigned int beside)
{
	struct request		*r = its;
	struct driver_disk	*k = r->q->w->disk;
	kern_return_t		held = KERN_SUCCESS;

	if (kr == KERN_SUCCESS && k->ops->whole != NULL &&
	    !k->ops->whole(k->arg, slot, &r->c))
		kr = KERN_FAILURE;
	/* One that never ended is the disk's still, and so are its slot and its
	 * buffer. */
	if (kr != KERN_OPERATION_TIMED_OUT) {
		driver_command_end(k->commands, slot);
		if (r->lent != NULL)
			held = driver_lent_end(the_driver, r->lent);
	}
	if (kr == KERN_FAILURE && beside != 0 && held == KERN_SUCCESS && !r->alone) {
		struct queue	*q = r->q;

		enter(q);	/* the request may be over before tell() is */
		__atomic_store_n(&r->state, AGAIN, __ATOMIC_RELEASE);
		tell(q, ASK_AGAIN);
		leave(q);
		return;
	}
	finish(r, kr == KERN_FAILURE ? D_IO_ERROR : kr != KERN_SUCCESS ? kr : held);
}

static inline uint64_t
tsc(void)
{
	uint32_t	lo, hi;

	__asm__ volatile("rdtsc" : "=a" (lo), "=d" (hi));
	return (uint64_t)hi << 32 | lo;
}

/* The time in ms, to within some tenths of a second. */
static int64_t
about_now(struct queue *q)
{
	uint64_t	t = tsc();

	if (q->ms < 0 || t - q->tsc > (uint64_t)1 << 30) {
		q->ms = driver_now_ms();
		q->tsc = t;
	}
	return q->ms;
}

static uint32_t	look_at_the_clock(struct queue *q);

/*
 * A slot of the disk's: this is where the window's thread sleeps while the disk is full.
 *
 * 🔴 NOT FOR GOOD.  What fills it may be this thread's own requests, whose deadlines nobody
 * else looks after; and where an interrupt was lost, nobody else asks the disk.
 */
static int
slot_for(struct queue *q, int alone)
{
	struct driver_commands	*c = q->w->disk->commands;
	int			kept = 0, slot;

	while ((slot = driver_command_begin_within(c, alone, SLOT_MS, &kept))
	       == DRIVER_COMMAND_NOT_YET) {
		driver_commands_look(c);
		(void)look_at_the_clock(q);
	}
	return slot;
}

/*
 * ── A buffer that the device does not reach (#417) ───────────────────
 *
 * Where nothing translates, a client's memory lies where it lies, and a controller of 32
 * bits reaches 4 GiB and no more.  What it does not reach goes through memory of this
 * task's that it does, a piece at a time, and the kernel carries the bytes between that and
 * the buffer: this task has no client's memory mapped.  block_device_server did so, and
 * x86-64 has it no more (#968).
 *
 * It is seldom and slow, so it is kept simple: the window's thread does all of it and waits,
 * and there is one such piece of memory for all of the device's disks.
 */
#define CARRIED_PAGES	16u		/* at a time, at the most */

static struct {
	pthread_mutex_t		lock;	/* held for as long as a request is carried */
	struct driver_dma	through;	/* its size 0: there is none */
	int			said;
} carrier = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* With its lock held.  As large as can be had now. */
static kern_return_t
carrier_have(struct driver_disk *k)
{
	kern_return_t	kr = KERN_SUCCESS;
	unsigned int	pages;

	for (pages = CARRIED_PAGES; carrier.through.size == 0 && pages != 0; pages /= 2) {
		kr = driver_dma_alloc(the_driver, pages * PAGE, &carrier.through);
		if (kr != KERN_SUCCESS)
			carrier.through.size = 0;
	}
	if (kr == KERN_SUCCESS && !carrier.said) {
		carrier.said = 1;
		driver_log(the_driver, "%s: a buffer that a client lent lies past the "
			   "device's reach, 0x%llx: its bytes are carried by the kernel, "
			   "%u at a time, now and whenever one does (#417)", called(k),
			   (unsigned long long)the_driver->dma_reach,
			   (unsigned)carrier.through.size);
	}
	return kr;
}

/* One command, slept for. */
static kern_return_t
moved(struct queue *q, const struct driver_disk_command *c, int alone)
{
	struct driver_disk	*k = q->w->disk;
	kern_return_t		kr = KERN_FAILURE;
	const int		slot = slot_for(q, alone);

	if (slot < 0)
		return KERN_FAILURE;
	if (k->ops->write(k->arg, (unsigned int)slot, c)) {
		driver_command_give(k->commands, (unsigned int)slot);
		kr = driver_command_wait(k->commands, (unsigned int)slot, MOVE_MS);
		if (kr == KERN_SUCCESS && k->ops->whole != NULL &&
		    !k->ops->whole(k->arg, (unsigned int)slot, c))
			kr = KERN_FAILURE;
	}
	driver_command_end(k->commands, (unsigned int)slot);
	return kr;
}

static void
carry(struct request *r)
{
	const int			reads = r->c.what == DRIVER_DISK_READ;
	const uint32_t			block_bytes = r->q->w->disk->block_bytes;
	struct driver_disk_command	c = r->c;
	uint32_t			done;
	kern_return_t			kr;

	pthread_mutex_lock(&carrier.lock);
	kr = carrier_have(r->q->w->disk);
	for (done = 0; kr == KERN_SUCCESS && done < r->c.bytes; done += c.bytes) {
		const vm_address_t	at = (vm_address_t)carrier.through.va;

		c.bytes = r->c.bytes - done;
		if (c.bytes > carrier.through.size)
			c.bytes = (uint32_t)carrier.through.size;
		c.block = r->c.block + done / block_bytes;
		c.blocks = c.bytes / block_bytes;
		c.segments = 1;
		c.segment[0] = (struct driver_segment){ carrier.through.device_addr,
							c.bytes, 0 };
		if (!reads)
			kr = driver_lent_carry(the_driver, r->lent, 0, r->offset + done,
					       c.bytes, at);
		if (kr != KERN_SUCCESS)
			break;
		kr = moved(r->q, &c, 0);
		if (kr == KERN_FAILURE)
			kr = moved(r->q, &c, 1);	/* for another's sake, it may be */
		if (kr == KERN_OPERATION_TIMED_OUT) {
			/* The disk's still: the next has another. */
			driver_dma_leave(the_driver, &carrier.through);
			carrier.through.size = 0;
		}
		if (kr == KERN_SUCCESS && reads)
			kr = driver_lent_carry(the_driver, r->lent, 1, r->offset + done,
					       c.bytes, at);
	}
	pthread_mutex_unlock(&carrier.lock);
	finish(r, kr == KERN_FAILURE ? D_IO_ERROR : kr);
}

/* Given to the disk. */
static void
give(struct request *r)
{
	struct queue		*q = r->q;
	struct driver_disk	*k = q->w->disk;
	kern_return_t		kr = KERN_SUCCESS;
	int			slot;

	if (r->lent != NULL) {
		r->c.segments = k->segments < DRIVER_DISK_SEGMENTS
				? k->segments : DRIVER_DISK_SEGMENTS;
		kr = driver_lent_begin(the_driver, r->lent,
				       r->c.what == DRIVER_DISK_READ
				       ? CAP_OP_DMA_DEVICE_WRITE
				       : CAP_OP_DMA_DEVICE_READ, r->offset,
				       r->c.bytes, r->c.segment, &r->c.segments);
		if (kr == KERN_RESOURCE_SHORTAGE) {
			carry(r);	/* it has no more parts than it may: judge() */
			return;
		}
		if (kr != KERN_SUCCESS) {
			finish(r, kr);
			return;
		}
	}
	slot = slot_for(q, r->alone);
	if (slot < 0 || !k->ops->write(k->arg, (unsigned int)slot, &r->c)) {
		if (slot >= 0)
			driver_command_end(k->commands, (unsigned int)slot);
		if (r->lent != NULL)
			(void)driver_lent_end(the_driver, r->lent);
		finish(r, D_IO_ERROR);
		return;
	}
	r->slot = (unsigned int)slot;
	r->late_at = about_now(q)
		     + (r->c.what == DRIVER_DISK_FLUSH ? FLUSH_MS : MOVE_MS);
	__atomic_store_n(&r->state, GIVEN, __ATOMIC_RELEASE);
	/* It may be over, and the record free again, before this returns; but this
	 * thread alone fills one, and the number of one that is over names nothing. */
	r->number = driver_command_send(k->commands, (unsigned int)slot, over, r);
}

/* What `one' asks of the window, into `r', every number of it checked. */
static kern_return_t
judge(struct request *r, const struct flipc2_desc *one)
{
	struct window		*w = r->q->w;
	struct driver_disk	*k = w->disk;
	const uint64_t		block = one->param[0], bytes = one->data_length;
	uint64_t		most;

	r->lent = NULL;
	r->alone = 0;
	memset(&r->c, 0, offsetof(struct driver_disk_command, segment));
	if (one->flags != 0 ||
	    (one->opcode != BLKQ_READ && one->opcode != BLKQ_WRITE &&
	     one->opcode != BLKQ_FLUSH))
		return D_INVALID_OPERATION;
	if (grant_holds(w->grant) != KERN_SUCCESS)
		return KERN_TERMINATED;
	if (one->opcode == BLKQ_READ ? !(w->ops & CAP_OP_BLK_READ)
				     : !(w->ops & CAP_OP_BLK_WRITE))
		return one->opcode == BLKQ_READ ? KERN_NO_ACCESS : D_READ_ONLY;
	if (one->opcode == BLKQ_FLUSH) {
		r->c.what = DRIVER_DISK_FLUSH;
		r->alone = k->flush_alone;
		return KERN_SUCCESS;
	}
	r->c.what = one->opcode == BLKQ_READ ? DRIVER_DISK_READ
					     : DRIVER_DISK_WRITE;

	most = (uint64_t)k->segments * PAGE;
	if (one->data_offset % PAGE != 0)
		most -= PAGE;
	if (bytes == 0 || bytes > most || bytes % k->block_bytes != 0)
		return D_INVALID_SIZE;
	/* #711: in the order that cannot wrap, the first block and then what is left
	 * of the window after it. */
	if (block > w->blocks || bytes / k->block_bytes > w->blocks - block)
		return D_INVALID_RECNUM;
	if (one->param[1] >= BLKQ_BUFFERS || one->data_offset % BLKQ_ALIGN != 0)
		return KERN_INVALID_ARGUMENT;
	/* Held from here on: the client may take it back before the disk has it. */
	pthread_mutex_lock(&w->lock);
	r->lent = w->buffer[one->param[1]];
	if (r->lent != NULL)
		driver_lent_hold(the_driver, r->lent);
	pthread_mutex_unlock(&w->lock);
	if (r->lent == NULL)
		return KERN_INVALID_ARGUMENT;
	r->offset = one->data_offset;
	r->c.block = w->first + block;
	r->c.blocks = (uint32_t)(bytes / k->block_bytes);
	r->c.bytes = (uint32_t)bytes;
	return KERN_SUCCESS;
}

/* 0 where the client has more under way than it may. */
static int
take(struct queue *q, const struct flipc2_desc *one)
{
	struct request	*r;
	kern_return_t	kr;
	unsigned int	i;

	/* The ring of answers says how many it has taken off it. */
	if (q->taken - flipc2_seen(&q->answers->cons->head) >= q->depth)
		return 0;
	for (i = 0; i < q->depth; i++)
		if (__atomic_load_n(&q->r[i].state, __ATOMIC_ACQUIRE) == FREE)
			break;
	if (i == q->depth)
		return 0;		/* it said that it took what is not there */
	q->taken++;
	r = &q->r[i];
	r->q = q;
	r->cookie = one->cookie;
	r->opcode = one->opcode;
	enter(q);
	/* It is nobody else's until it is given, or answered. */
	__atomic_store_n(&r->state, GIVEN, __ATOMIC_RELAXED);
	r->number = 0;
	kr = judge(r, one);
	if (kr != KERN_SUCCESS ||
	    (r->c.what == DRIVER_DISK_FLUSH && !q->w->disk->keeps_writes))
		finish(r, kr);
	else
		give(r);
	return 1;
}

/* ---- a window's thread ---- */

/* Those that failed beside others, each by itself. */
static void
ask_again(struct queue *q)
{
	unsigned int	i;

	for (i = 0; i < q->depth; i++)
		if (__atomic_load_n(&q->r[i].state, __ATOMIC_ACQUIRE) == AGAIN) {
			q->r[i].alone = 1;
			give(&q->r[i]);
		}
}

/* Those whose time is up are given up on.  How long this thread may sleep. */
static uint32_t
look_at_the_clock(struct queue *q)
{
	int64_t		now, first = -1;
	unsigned int	i;

	if (__atomic_load_n(&q->in_use, __ATOMIC_SEQ_CST) == 0)
		return FLIPC2_FOREVER;
	now = about_now(q);
	for (i = 0; i < q->depth; i++) {
		struct request	*r = &q->r[i];
		uint32_t	number = r->number;

		if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) != GIVEN ||
		    number == 0)
			continue;
		if (now >= r->late_at)
			driver_command_late(q->w->disk->commands, r->slot, number);
		else if (first < 0 || r->late_at < first)
			first = r->late_at;
	}
	/* What was given up on just now is over, and the others were looked at. */
	return first < 0 ? 1000 : (uint32_t)(first - now) + 1000;
}

/*
 * What a window's thread has the control thread know: that nothing is taken from its ring any
 * more, and it is to end, or that it has ended and nothing of it is under way.  Told at the
 * port of the disk's whole, for the window's may be another's by the time that this is read,
 * and so by its number.
 */
struct told_control {
	mach_msg_header_t	head;
	unsigned int		number;
};

enum { OVER_ID = 9798, GIVEN_UP_ID };	/* of blkq.defs's hundred, none of its */

static void
tell_control(const struct window *w, int what)
{
	struct told_control	m;
	const char		*disk = called(w->disk);
	kern_return_t		kr;

	memset(&m, 0, sizeof m);
	m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.head.msgh_size = sizeof m;
	m.head.msgh_remote_port = w->disk->whole->port;
	m.head.msgh_id = what;
	m.number = w->number;
	/* `w' may be gone once it is sent. */
	kr = mach_msg(&m.head, MACH_SEND_MSG, sizeof m, 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS)
		driver_log(the_driver, "WRONG -- %s: a window that is served no more is "
			   "kept for good (0x%x)", disk, kr);
}

/*
 * The window has ended: what is under way is waited for, and what was asked and not
 * taken is answered, in case somebody waits for it.  Then the control thread is told, who
 * has kept the window until now: what was written by it could still be on its way.
 */
static void
clear_away(struct queue *q)
{
	struct window		*w = q->w;
	struct flipc2_desc	*d;
	unsigned int		i;
	uint32_t		n;

	while ((n = __atomic_load_n(&q->in_use, __ATOMIC_SEQ_CST)) != 0) {
		(void)look_at_the_clock(q);
		if (__atomic_fetch_and(&q->told, ~(uint32_t)ASK_AGAIN,
				       __ATOMIC_SEQ_CST) & ASK_AGAIN) {
			ask_again(q);
			continue;
		}
		(void)urmach_futex((unsigned int *)(uintptr_t)&q->in_use,
				   URMACH_FUTEX_WAIT | URMACH_FUTEX_PRIVATE, n, 100,
				   NULL);
	}
	for (i = 0; i < q->depth && (d = flipc2_consume_peek(q->requests)) != NULL;
	     i++) {
		uint64_t	cookie = d->cookie;
		uint32_t	opcode = d->opcode;

		flipc2_consume_release(q->requests);
		answer(q, cookie, opcode, KERN_TERMINATED, 0);
	}
	(void)flipc2_channel_destroy(q->requests);
	(void)flipc2_channel_destroy(q->answers);
	(void)pthread_mutex_destroy(&q->lock);
	free(q);
	tell_control(w, OVER_ID);
}

static void *
serve_queue(void *arg)
{
	struct queue		*q = arg;
	struct flipc2_desc	one[BLKQ_DEPTH_MAX], *d;
	flipc2_return_t		came;
	uint32_t		told, n, i;
	int			broken = 0;

	for (;;) {
		told = __atomic_fetch_and(&q->told, ~(uint32_t)ASK_AGAIN,
					  __ATOMIC_SEQ_CST);
		if (told & ASK_AGAIN)
			ask_again(q);
		if (told & STOP)
			break;
		if (broken) {
			/* Until the control thread has ended it. */
			uint32_t	ms = look_at_the_clock(q);

			(void)urmach_futex((unsigned int *)(uintptr_t)&q->told,
					   URMACH_FUTEX_WAIT | URMACH_FUTEX_PRIVATE,
					   0, ms == FLIPC2_FOREVER ? 0 : ms, NULL);
			continue;
		}
		came = flipc2_consume_wait_unless(q->requests, LOOKS,
						  look_at_the_clock(q), &q->told,
						  &d);
		if (came == FLIPC2_ERR_TIMEOUT)
			continue;
		if (came != FLIPC2_SUCCESS) {
			driver_log(the_driver, "%s: a window's ring reads as nothing "
				   "that a client writes (%d): it is served no more",
				   called(q->w->disk), came);
			broken = 1;
			tell_control(q->w, GIVEN_UP_ID);
			continue;
		}
		for (n = 0; n < q->depth &&
		     (d = flipc2_consume_peek_at(q->requests, n)) != NULL; n++)
			memcpy(&one[n], d, sizeof one[n]);
		flipc2_consume_release_n(q->requests, n);
		for (i = 0; i < n && !broken; i++)
			if (!take(q, &one[i])) {
				driver_log(the_driver, "%s: a window has more than the "
					   "%u requests at a time that it may: it is "
					   "served no more", called(q->w->disk),
					   q->depth);
				broken = 1;
				tell_control(q->w, GIVEN_UP_ID);
			}
	}
	clear_away(q);
	return NULL;
}

/* ---- windows: the control thread ---- */

static struct window *
window_of(mach_port_t port)
{
	struct window	*w;

	for (w = windows; w != NULL && w->port != port; w = w->next)
		;
	return w;
}

/* A window on `v', from the disk's block `first' on, resting on `g'.  Its port has no
 * sender yet. */
static kern_return_t
window_make(const struct volume *v, struct grant *g, uint64_t first, uint64_t blocks,
	    uint32_t ops, unsigned int maker, struct window **out)
{
	struct window	*w;
	kern_return_t	kr;

	if (n_windows >= WINDOWS_MAX)
		return KERN_RESOURCE_SHORTAGE;
	w = malloc(sizeof *w);
	if (w == NULL)
		return KERN_RESOURCE_SHORTAGE;
	memset(w, 0, sizeof *w);
	kr = driver_client_port(the_driver, &w->port);
	if (kr != KERN_SUCCESS) {
		free(w);
		return kr;
	}
	w->disk = v->disk;
	w->volume = v;
	w->first = first;
	w->blocks = blocks;
	w->ops = ops;
	w->whole = v->number == 0;
	w->number = ++last_number;
	w->maker = maker;
	w->grant = g;
	(void)pthread_mutex_init(&w->lock, NULL);
	pthread_mutex_lock(&grants_lock);
	g->windows++;
	pthread_mutex_unlock(&grants_lock);
	w->next = windows;
	windows = w;
	n_windows++;
	*out = w;
	return KERN_SUCCESS;
}

/* Nothing of it is under way, and nobody has it: all that it had goes. */
static void
window_free(struct window *w)
{
	unsigned int	i;

	for (i = 0; i < BLKQ_BUFFERS; i++)
		if (w->buffer[i] != NULL)
			driver_lent_drop(the_driver, w->buffer[i]);
	(void)pthread_mutex_destroy(&w->lock);
	grant_let_go(w->grant);
	free(w);
	n_windows--;
}

static void
take_out(struct window **list, struct window *w)
{
	while (*list != w)
		list = &(*list)->next;
	*list = w->next;
}

/* It is no more: nobody finds it or asks it anything.  Its thread, if it has one, has what
 * is under way to wait for, and says when that is over. */
static void
window_end(struct window *w)
{
	take_out(&windows, w);
	driver_client_port_end(the_driver, w->port);
	w->volume = NULL;
	if (w->queue != NULL) {
		struct queue	*q = w->queue;

		w->next = ending;
		ending = w;
		enter(q);
		tell(q, STOP);
		leave(q);
	} else
		window_free(w);
}

void
windows_end_on(const struct volume *v)
{
	struct window	*w = windows;

	while (w != NULL) {
		struct window	*next = w->next;

		if (w->volume == v)
			window_end(w);
		w = next;
	}
}

/* Whether a window of this list may write any of those blocks of `k'. */
static int
one_writes(const struct window *w, const struct driver_disk *k, uint64_t first,
	   uint64_t blocks)
{
	for (; w != NULL; w = w->next)
		if (w->disk == k && (w->ops & CAP_OP_BLK_WRITE) &&
		    w->first < first + blocks && first < w->first + w->blocks)
			return 1;
	return 0;
}

/*
 * 🔴 ONE WRITER (#967).  Two that write the same blocks each undo what the other did, and
 * neither can know.  So blocks that somebody has opened to write are opened to be written
 * by nobody else, by a partition or by the disk that it is on: D_ALREADY_OPEN.  Whoever
 * opened them may have more windows made of the one that it has, and hand them on.
 *
 * One that has ended has its writes until the last of them is over, and whoever opens the
 * blocks after it has to wait for that: MIG_NO_REPLY, and `not_yet' says for which disk.
 * That whoever had one has let go of it is known by then: the ports of this task are in one
 * set, which has one queue, and the kernel's word of it goes in there before who let go is
 * back from doing so.  One whose capability was withdrawn may be held still, for nothing.
 */
static struct driver_disk	*not_yet;

static kern_return_t
nobody_writes(const struct volume *v)
{
	struct window	*w, *next;

	for (w = windows; w != NULL; w = next) {
		next = w->next;
		if (w->disk == v->disk && grant_holds(w->grant) != KERN_SUCCESS)
			window_end(w);
	}
	if (one_writes(windows, v->disk, v->first, v->blocks))
		return D_ALREADY_OPEN;
	if (one_writes(ending, v->disk, v->first, v->blocks)) {
		not_yet = v->disk;
		return MIG_NO_REPLY;
	}
	return KERN_SUCCESS;
}

/*
 * Its thread has seen the last of what was under way.  By a window on the whole of a disk
 * its table may have been written: it is read again once there is none left (#967).  And
 * who waited to open what it wrote may have it.
 */
static void
window_over(struct window *w)
{
	struct driver_disk	*k = w->disk;
	const int		table = w->whole && (w->ops & CAP_OP_BLK_WRITE);

	take_out(&ending, w);
	window_free(w);
	if (table && !one_writes(windows, k, 0, 1) && !one_writes(ending, k, 0, 1))
		volumes_again(k);
	parked_again(k);
}

/* And what was made from it, and from that. */
static void
end_with_its_own(struct window *w)
{
	const unsigned int	number = w->number;
	struct window		*c;

	window_end(w);
	for (;;) {
		for (c = windows; c != NULL && c->maker != number; c = c->next)
			;
		if (c == NULL)
			return;
		end_with_its_own(c);
	}
}

/* ---- blkq.defs ---- */

static int
no_such_ops(uint32_t ops)
{
	return ops == 0 || (ops & ~ALL_OPS) != 0;
}

/* The capability shown is the sender's, for one of the names that the volume is found by. */
static kern_return_t
shows(struct grant *g, const struct volume *v)
{
	kern_return_t	kr = KERN_NO_ACCESS;
	int		i;

	for (i = 0; i < VOLUME_NAMES && kr != KERN_SUCCESS; i++)
		if (v->name[i].out) {
			g->id = v->name[i].id;
			kr = urmach_cap_verify(&g->cap, g->presenter, g->type, g->op,
					       g->id);
		}
	return kr;
}

kern_return_t
blkq_S_open(mach_port_t volume, unsigned int ops, blkq_cap_t cap, mach_port_t *window)
{
	const struct volume	*v = volume_of(volume);
	struct grant		*g;
	struct window		*w;
	kern_return_t		kr;

	if (v == NULL || no_such_ops(ops))
		return KERN_INVALID_ARGUMENT;
	if ((ops & CAP_OP_BLK_WRITE) && v->disk->read_only)
		return D_READ_ONLY;
	g = malloc(sizeof *g);
	if (g == NULL)
		return KERN_RESOURCE_SHORTAGE;
	memset(g, 0, sizeof *g);
	g->cap = cap;
	g->presenter = sender;
	g->type = v->number == 0 ? RESOURCE_BLK_DEVICE : RESOURCE_VOLUME;
	g->op = ops;
	/* Before it is verified: what is revoked after moves the epoch past this. */
	g->epoch = (uint32_t)urmach_cap_epoch();
	kr = shows(g, v) == KERN_SUCCESS ? KERN_SUCCESS : KERN_NO_ACCESS;
	/* 🔴 ANOTHER SYSTEM'S PARTITION IS ONLY READ (#967), but by whoever is allowed that
	 * by name: no manifest that says any volume lets one be written by mistake. */
	if (kr == KERN_SUCCESS && v->number != 0 && !v->ours && (ops & CAP_OP_BLK_WRITE)) {
		g->op = ops | (uint32_t)CAP_OP_VOLUME_OTHERS;
		if (shows(g, v) != KERN_SUCCESS)
			kr = D_READ_ONLY;
	}
	if (kr == KERN_SUCCESS && (ops & CAP_OP_BLK_WRITE))
		kr = nobody_writes(v);
	if (kr == KERN_SUCCESS)
		kr = window_make(v, g, v->first, v->blocks, ops, 0, &w);
	if (kr != KERN_SUCCESS) {
		free(g);
		return kr;
	}
	*window = w->port;
	return KERN_SUCCESS;
}

kern_return_t
blkq_S_about(mach_port_t port, blkq_about_t *what)
{
	const struct window		*w = window_of(port);
	const struct volume		*v = w != NULL ? w->volume : volume_of(port);
	const struct driver_disk	*k;

	if (v == NULL)
		return KERN_INVALID_ARGUMENT;
	k = v->disk;
	memset(what, 0, sizeof *what);
	what->blocks = w != NULL ? w->blocks : v->blocks;
	what->block_bytes = k->block_bytes;
	what->most_bytes = k->segments * PAGE;
	what->depth = k->commands->n < BLKQ_DEPTH_MAX ? k->commands->n
						      : BLKQ_DEPTH_MAX;
	what->ops = w != NULL ? w->ops : 0;
	what->keeps_writes = (uint32_t)k->keeps_writes;
	what->is = v->number == 0 ? BLKQ_A_DISK :
		   v->ours ? BLKQ_UROS_VOLUME : BLKQ_ANOTHERS_VOLUME;
	memcpy(what->serial, k->serial, sizeof what->serial);
	what->identity = v->name[v->number == 0 ? BY_SERIAL : BY_ID].id;
	what->device = the_driver->bdf;
	return KERN_SUCCESS;
}

kern_return_t
blkq_S_narrow(mach_port_t port, uint64_t first, uint64_t blocks, unsigned int ops,
	      mach_port_t *narrower, unsigned int *number)
{
	struct window	*w = window_of(port), *n;
	kern_return_t	kr;

	if (w == NULL || no_such_ops(ops) || (ops & ~w->ops) != 0 || blocks == 0 ||
	    first > w->blocks || blocks > w->blocks - first)
		return KERN_INVALID_ARGUMENT;
	kr = window_make(w->volume, w->grant, w->first + first, blocks, ops, w->number,
			 &n);
	if (kr != KERN_SUCCESS)
		return kr;
	*narrower = n->port;
	*number = n->number;
	return KERN_SUCCESS;
}

kern_return_t
blkq_S_withdraw(mach_port_t port, unsigned int number)
{
	struct window	*w = window_of(port), *n;

	if (w == NULL)
		return KERN_INVALID_ARGUMENT;
	for (n = windows; n != NULL; n = n->next)
		if (n->number == number && n->maker == w->number) {
			end_with_its_own(n);
			return KERN_SUCCESS;
		}
	return KERN_INVALID_ARGUMENT;
}

/* A ring of `entries', and a memory entry of it for a peer in `role'. */
static int
ring_make(uint32_t bytes, uint32_t entries, uint32_t role, flipc2_channel_t *ch,
	  mach_port_t *entry)
{
	if (flipc2_channel_create_ex(bytes, entries, FLIPC2_CREATE_ISOLATED, ch)
	    != FLIPC2_SUCCESS)
		return 0;
	if (flipc2_channel_make_entry(*ch, bytes, role, entry) == FLIPC2_SUCCESS)
		return 1;
	(void)flipc2_channel_destroy(*ch);
	*ch = NULL;
	return 0;
}

kern_return_t
blkq_S_queue(mach_port_t port, unsigned int depth, mach_port_t *requests,
	     mach_port_t *answers, unsigned int *bytes, unsigned int *given)
{
	struct window	*w = window_of(port);
	struct queue	*q;
	pthread_t	t;
	uint32_t	entries = FLIPC2_RING_ENTRIES_MIN, most, size;
	mach_port_t	e[2] = { MACH_PORT_NULL, MACH_PORT_NULL };

	*requests = *answers = MACH_PORT_NULL;
	if (w == NULL || depth == 0)
		return KERN_INVALID_ARGUMENT;
	if (w->queue != NULL)
		return KERN_RESOURCE_SHORTAGE;
	most = w->disk->commands->n < BLKQ_DEPTH_MAX ? w->disk->commands->n
						     : BLKQ_DEPTH_MAX;
	if (depth > most)
		depth = most;
	while (entries < depth)
		entries *= 2;
	size = (FLIPC2_ISO_RING_OFFSET + entries * FLIPC2_DESC_SIZE + PAGE - 1)
	       & ~(PAGE - 1);
	if (size < FLIPC2_CHANNEL_SIZE_MIN_ISOLATED)
		size = FLIPC2_CHANNEL_SIZE_MIN_ISOLATED;

	q = malloc(sizeof *q);
	if (q == NULL)
		return KERN_RESOURCE_SHORTAGE;
	memset(q, 0, sizeof *q);
	q->w = w;
	q->depth = depth;
	q->ms = -1;
	(void)pthread_mutex_init(&q->lock, NULL);
	if (ring_make(size, entries, FLIPC2_ROLE_PRODUCER, &q->requests, &e[0])) {
		if (ring_make(size, entries, FLIPC2_ROLE_CONSUMER, &q->answers,
			      &e[1])) {
			w->queue = q;
			if (pthread_create(&t, NULL, serve_queue, q) == 0) {
				(void)pthread_detach(t);
				*requests = e[0];
				*answers = e[1];
				*bytes = size;
				*given = depth;
				return KERN_SUCCESS;
			}
			w->queue = NULL;
			(void)flipc2_channel_destroy(q->answers);
			(void)mach_port_deallocate(mach_task_self(), e[1]);
		}
		(void)flipc2_channel_destroy(q->requests);
		(void)mach_port_deallocate(mach_task_self(), e[0]);
	}
	(void)pthread_mutex_destroy(&q->lock);
	free(q);
	return KERN_RESOURCE_SHORTAGE;
}

kern_return_t
blkq_S_lend(mach_port_t port, blkq_cap_t cap, unsigned int *buffer, uint64_t *bytes)
{
	struct window		*w = window_of(port);
	struct driver_lent	*b;
	kern_return_t		kr;
	unsigned int		i;

	if (w == NULL)
		return KERN_INVALID_ARGUMENT;
	for (i = 0; i < BLKQ_BUFFERS && w->buffer[i] != NULL; i++)
		;
	if (i == BLKQ_BUFFERS)
		return KERN_NO_SPACE;
	kr = driver_lent_take(the_driver, &cap, &b);
	if (kr != KERN_SUCCESS)
		return kr;
	pthread_mutex_lock(&w->lock);
	w->buffer[i] = b;
	pthread_mutex_unlock(&w->lock);
	*buffer = i;
	*bytes = driver_lent_bytes(b);
	return KERN_SUCCESS;
}

kern_return_t
blkq_S_take_back(mach_port_t port, unsigned int buffer)
{
	struct window		*w = window_of(port);
	struct driver_lent	*b;

	if (w == NULL || buffer >= BLKQ_BUFFERS || w->buffer[buffer] == NULL)
		return KERN_INVALID_ARGUMENT;
	pthread_mutex_lock(&w->lock);
	b = w->buffer[buffer];
	w->buffer[buffer] = NULL;
	pthread_mutex_unlock(&w->lock);
	driver_lent_drop(the_driver, b);
	return KERN_SUCCESS;
}

/* ---- what cannot be answered yet ---- */

/*
 * An opening that has to wait, as it came: it is asked again when a window of its disk is
 * over, by its message, and answered then.  Nobody sleeps for it here.
 */
struct parked {
	struct parked		*next;
	struct driver_disk	*disk;
	uint64_t		in[];		/* the message, and its trailer */
};

static struct parked	*parked;		/* the first that came is the first */
static unsigned int	n_parked;

static int
park(const mach_msg_header_t *in, struct driver_disk *k)
{
	const size_t		size = round_msg(in->msgh_size);
	const mach_msg_trailer_t *trailer = (const void *)((const char *)in + size);
	const size_t		all = size + trailer->msgh_trailer_size;
	struct parked		*p, **last;

	p = n_parked < WINDOWS_MAX ? malloc(sizeof *p + all) : NULL;
	if (p == NULL)
		return 0;
	p->next = NULL;
	p->disk = k;
	memcpy(p->in, in, all);
	for (last = &parked; *last != NULL; last = &(*last)->next)
		;
	*last = p;
	n_parked++;
	return 1;
}

/* A client's request, answered in `out'; or parked, and MIG_NO_REPLY is there. */
static boolean_t
ask(mach_msg_header_t *in, mach_msg_header_t *out)
{
	boolean_t	is_ours;

	sender = urmach_msg_sender(in);
	not_yet = NULL;
	is_ours = blkq_server(in, out);
	if (not_yet != NULL && !park(in, not_yet))
		((mig_reply_error_t *)out)->RetCode = KERN_RESOURCE_SHORTAGE;
	return is_ours;
}

static void
parked_again(struct driver_disk *k)
{
	union {
		mach_msg_header_t	head;
		mig_reply_error_t	error;
		char			room[DRIVER_DISKS_SERVE_MAX];
	}			out;
	struct parked		*p, *its = NULL, **last = &its, **at = &parked;

	/* The disk's own, taken out first: one that has to wait still is parked again. */
	while ((p = *at) != NULL)
		if (p->disk == k) {
			*at = p->next;
			p->next = NULL;
			*last = p;
			last = &p->next;
			n_parked--;
		} else
			at = &p->next;
	while ((p = its) != NULL) {
		its = p->next;
		memset(&out.error, 0, sizeof out.error);
		(void)ask((mach_msg_header_t *)p->in, &out.head);
		/* An answer with a window in it is of another shape than one without. */
		if ((out.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
		    out.error.RetCode != MIG_NO_REPLY)
			if (mach_msg(&out.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
				     out.head.msgh_size, 0, MACH_PORT_NULL, 0,
				     MACH_PORT_NULL) != MACH_MSG_SUCCESS)
				mach_msg_destroy(&out.head);	/* who asked is gone */
		free(p);
	}
}

boolean_t
driver_disks_demux(mach_msg_header_t *in, mach_msg_header_t *out)
{
	if (in->msgh_id == MACH_NOTIFY_NO_SENDERS &&
	    urmach_notification_from_kernel(in)) {
		struct window	*w = window_of(in->msgh_local_port);

		/* It alone: those made from it have holders of their own. */
		if (w != NULL)
			window_end(w);
		return TRUE;		/* and mach_msg_server() replies nothing */
	}
	/* A window's thread's word is this task's, and nobody else's. */
	if ((in->msgh_id == GIVEN_UP_ID || in->msgh_id == OVER_ID) &&
	    in->msgh_size == sizeof(struct told_control) &&
	    urmach_msg_sender(in) == cap_self()) {
		const unsigned int	number = ((struct told_control *)in)->number;
		struct window		*w = in->msgh_id == OVER_ID ? ending : windows;

		while (w != NULL && w->number != number)
			w = w->next;
		if (w != NULL && in->msgh_id == OVER_ID)
			window_over(w);
		else if (w != NULL)
			window_end(w);
		return TRUE;
	}
	return ask(in, out);
}

/* ---- the disks ---- */

void
driver_disk_serve(struct driver *d, struct driver_disk *k)
{
	the_driver = d;
	k->number = n_disks++;
	k->whole = NULL;
	k->next = disks;
	disks = k;
}

void
driver_disks_publish(struct driver *d)
{
	if (disks != NULL)
		volumes_make(d, disks);
}
