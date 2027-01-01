/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * A module's disks, served (#965): driver_disk.h says what a module gives, and
 * <blkq_types.h> and blkq.defs what a client is given.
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

#include "driver_disk.h"

#include <mach.h>
#include <mach/cap_name_hash.h>
#include <mach/mach_interface.h>
#include <mach/mach_traps.h>		/* urmach_cap_verify(), _epoch() */
#include <mach/notify.h>
#include <mach/thread_switch.h>
#include <mach/urmach_futex.h>
#include <mach/urmach_identity.h>	/* urmach_msg_sender() */
#include <device/device_types.h>	/* D_IO_ERROR and the others */
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <servers/netname_defs.h>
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

/* What a disk was opened with.  Every window that comes of it holds while it does. */
struct grant {
	unsigned int		windows;	/* that rest on it */
	struct uros_cap		cap;
	uint64_t		presenter;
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
	uint64_t		first, blocks;	/* of the disk's */
	uint32_t		ops;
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
static unsigned int		last_number;
static uint64_t			sender;		/* of the message served */

static volatile unsigned int	n_windows;	/* with those that are ending */
static pthread_mutex_t		grants_lock = PTHREAD_MUTEX_INITIALIZER;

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
		g->refused = urmach_cap_verify(&g->cap, g->presenter,
					       RESOURCE_BLK_DEVICE, g->op, g->id);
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
		if (kr != KERN_SUCCESS) {
			finish(r, kr == KERN_RESOURCE_SHORTAGE ? D_INVALID_SIZE
							       : kr);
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
 * The window has ended: what is under way is waited for, and what was asked and not
 * taken is answered, in case somebody waits for it.  Then all that it had goes.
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
	for (i = 0; i < BLKQ_BUFFERS; i++)
		if (w->buffer[i] != NULL)
			driver_lent_drop(the_driver, w->buffer[i]);
	(void)flipc2_channel_destroy(q->requests);
	(void)flipc2_channel_destroy(q->answers);
	(void)pthread_mutex_destroy(&q->lock);
	(void)pthread_mutex_destroy(&w->lock);
	grant_let_go(w->grant);
	free(q);
	free(w);
	(void)__atomic_sub_fetch(&n_windows, 1, __ATOMIC_SEQ_CST);
}

/*
 * Nothing is taken from this window's ring any more, and the control thread is to end the
 * window, which is on its list: told at the disk's port, for the window's may be another's
 * by the time that this is read, and so by its number.
 */
struct given_up {
	mach_msg_header_t	head;
	unsigned int		number;
};

#define GIVEN_UP_ID	9799		/* of blkq.defs's hundred, none of its */

static void
give_up(struct queue *q)
{
	struct given_up	m;
	kern_return_t	kr;

	memset(&m, 0, sizeof m);
	m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.head.msgh_size = sizeof m;
	m.head.msgh_remote_port = q->w->disk->port;
	m.head.msgh_id = GIVEN_UP_ID;
	m.number = q->w->number;
	kr = mach_msg(&m.head, MACH_SEND_MSG, sizeof m, 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS)
		driver_log(the_driver, "%s: a window that is served no more was not "
			   "ended (0x%x)", q->w->disk->name[0], kr);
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
				   q->w->disk->name[0], came);
			broken = 1;
			give_up(q);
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
					   "served no more", q->w->disk->name[0],
					   q->depth);
				broken = 1;
				give_up(q);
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

static struct driver_disk *
disk_of(mach_port_t port)
{
	struct driver_disk	*k;

	for (k = disks; k != NULL && k->port != port; k = k->next)
		;
	return k;
}

/* A window on `k', resting on `g'.  Its port has no sender yet. */
static kern_return_t
window_make(struct driver_disk *k, struct grant *g, uint64_t first, uint64_t blocks,
	    uint32_t ops, unsigned int maker, struct window **out)
{
	struct window	*w;
	kern_return_t	kr;

	if (__atomic_load_n(&n_windows, __ATOMIC_SEQ_CST) >= WINDOWS_MAX)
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
	w->disk = k;
	w->first = first;
	w->blocks = blocks;
	w->ops = ops;
	w->number = ++last_number;
	w->maker = maker;
	w->grant = g;
	(void)pthread_mutex_init(&w->lock, NULL);
	pthread_mutex_lock(&grants_lock);
	g->windows++;
	pthread_mutex_unlock(&grants_lock);
	w->next = windows;
	windows = w;
	(void)__atomic_add_fetch(&n_windows, 1, __ATOMIC_SEQ_CST);
	*out = w;
	return KERN_SUCCESS;
}

/* It is no more: nobody finds it or asks it anything.  Its thread, if it has one, clears
 * away the rest in its own time. */
static void
window_end(struct window *w)
{
	struct window	**p;
	unsigned int	i;

	for (p = &windows; *p != w; p = &(*p)->next)
		;
	*p = w->next;
	driver_client_port_end(the_driver, w->port);
	if (w->queue != NULL) {
		struct queue	*q = w->queue;

		enter(q);
		tell(q, STOP);
		leave(q);
		return;		/* the window is its thread's by now */
	}
	for (i = 0; i < BLKQ_BUFFERS; i++)
		if (w->buffer[i] != NULL)
			driver_lent_drop(the_driver, w->buffer[i]);
	(void)pthread_mutex_destroy(&w->lock);
	grant_let_go(w->grant);
	free(w);
	(void)__atomic_sub_fetch(&n_windows, 1, __ATOMIC_SEQ_CST);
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

kern_return_t
blkq_S_open(mach_port_t disk, unsigned int ops, blkq_cap_t cap, mach_port_t *window)
{
	struct driver_disk	*k = disk_of(disk);
	struct grant		*g;
	struct window		*w;
	kern_return_t		kr = KERN_NO_ACCESS;
	unsigned int		i;

	if (k == NULL || no_such_ops(ops))
		return KERN_INVALID_ARGUMENT;
	if ((ops & CAP_OP_BLK_WRITE) && k->read_only)
		return D_READ_ONLY;
	g = malloc(sizeof *g);
	if (g == NULL)
		return KERN_RESOURCE_SHORTAGE;
	memset(g, 0, sizeof *g);
	g->cap = cap;
	g->presenter = sender;
	g->op = ops;
	/* Before it is verified: what is revoked after moves the epoch past this. */
	g->epoch = (uint32_t)urmach_cap_epoch();
	for (i = 0; i < 2 && kr != KERN_SUCCESS; i++)
		if (k->name[i][0] != '\0') {
			g->id = cap_name_hash(k->name[i]);
			kr = urmach_cap_verify(&g->cap, g->presenter,
					       RESOURCE_BLK_DEVICE, g->op, g->id);
		}
	if (kr == KERN_SUCCESS)
		kr = window_make(k, g, 0, k->blocks, ops, 0, &w);
	else
		kr = KERN_NO_ACCESS;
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
	struct window		*w = window_of(port);
	struct driver_disk	*k = w != NULL ? w->disk : disk_of(port);

	if (k == NULL)
		return KERN_INVALID_ARGUMENT;
	memset(what, 0, sizeof *what);
	what->blocks = w != NULL ? w->blocks : k->blocks;
	what->block_bytes = k->block_bytes;
	what->most_bytes = k->segments * PAGE;
	what->depth = k->commands->n < BLKQ_DEPTH_MAX ? k->commands->n
						      : BLKQ_DEPTH_MAX;
	what->ops = w != NULL ? w->ops : 0;
	what->keeps_writes = (uint32_t)k->keeps_writes;
	memcpy(what->serial, k->serial, sizeof what->serial);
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
	kr = window_make(w->disk, w->grant, w->first + first, blocks, ops, w->number,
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
	sender = urmach_msg_sender(in);
	/* A window's thread's word is this task's, and nobody else's. */
	if (in->msgh_id == GIVEN_UP_ID && in->msgh_size == sizeof(struct given_up) &&
	    sender == cap_self()) {
		const unsigned int	number = ((struct given_up *)in)->number;
		struct window		*w = windows;

		while (w != NULL && w->number != number)
			w = w->next;
		if (w != NULL)
			window_end(w);
		return TRUE;
	}
	return blkq_server(in, out);
}

/* ---- the disks ---- */

void
driver_disk_serve(struct driver *d, struct driver_disk *k)
{
	the_driver = d;
	k->number = n_disks++;
	k->port = MACH_PORT_NULL;
	k->next = disks;
	disks = k;
}

void
driver_disks_publish(struct driver *d)
{
	struct driver_disk	*k;
	mach_port_t		sig = MACH_PORT_NULL;
	kern_return_t		kr;
	unsigned int		i;

	for (k = disks; k != NULL; k = k->next) {
		(void)snprintf(k->name[0], sizeof k->name[0], "%s/%u", d->name,
			       k->number);
		if (k->serial[0] != '\0')
			(void)snprintf(k->name[1], sizeof k->name[1], "serial:%s",
				       k->serial);
		kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
					&k->port);
		if (kr == KERN_SUCCESS)
			kr = mach_port_insert_right(mach_task_self(), k->port, k->port,
						    MACH_MSG_TYPE_MAKE_SEND);
		if (kr == KERN_SUCCESS)
			kr = mach_port_move_member(mach_task_self(), k->port,
						   d->serve_set);
		if (kr == KERN_SUCCESS)
			kr = urmach_netname_signature(&sig);
		for (i = 0; i < 2 && kr == KERN_SUCCESS; i++) {
			if (k->name[i][0] == '\0')
				continue;
			kr = netname_check_in(name_server_port, k->name[i], sig,
					      k->port);
			if (kr == NETNAME_SUCCESS)
				continue;
			/* Two disks may say one serial number: the first has it. */
			driver_log(d, "disk %u is not to be found as \"%s\" (0x%x)",
				   k->number, k->name[i], kr);
			k->name[i][0] = '\0';
			kr = KERN_SUCCESS;
		}
		if (kr != KERN_SUCCESS) {
			driver_log(d, "disk %u is served to nobody: no port for it "
				   "(0x%x)", k->number, kr);
			if (k->port != MACH_PORT_NULL)
				(void)mach_port_destroy(mach_task_self(), k->port);
			k->port = MACH_PORT_NULL;
		} else
			driver_log(d, "disk %u, %llu blocks of %u bytes, is served as "
				   "\"%s\"%s%s%s (#965)", k->number,
				   (unsigned long long)k->blocks, k->block_bytes,
				   k->name[0], k->name[1][0] != '\0' ? " and \"" : "",
				   k->name[1], k->name[1][0] != '\0' ? "\"" : "");
	}
}
