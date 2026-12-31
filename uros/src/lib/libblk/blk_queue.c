/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * The side of a disk's queue that asks (#965): blk_queue.h.
 *
 * 🔑 WHOEVER WAITS READS THE ANSWERS, for everybody.  There is no thread of the library's
 * that would do it, and be one more to wake for each: of those that wait one reads the
 * ring, marks each request that it finds answered, and sleeps on the ring when it is
 * empty; the others sleep on `heard', which moves whenever that one lets go of the ring:
 * each looks at its own request again, and one of them takes its place.
 *
 * A request is known by its place in `asked', and that is its cookie: an answer for a
 * place that is empty, or that there is not, is no answer.
 */

#include "blk_queue.h"

#include <mach/mach_port.h>
#include <mach/mach_traps.h>
#include <mach/urmach_futex.h>
#include <flipc2.h>
#include <libcap.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "blkq.h"			/* blkq.defs's client half */

#define LOOKS		64		/* at the ring before sleeping: a disk takes
					 * longer than any number of them */
#define LISTEN_MS	100		/* and then, whether the driver is there: nothing
					 * else says to who sleeps on its ring that it
					 * has died (#968) */

struct blk_queue {
	mach_port_t		window;
	struct blkq_about	about;
	unsigned int		depth;
	flipc2_channel_t	requests, answers;
	uint64_t		lent[BLKQ_BUFFERS];	/* the capability for each, or 0 */

	pthread_mutex_t		asking;		/* the ring of requests, and: */
	uint64_t		free;		/* places in `asked', a bit each */
	struct blk_request	*asked[BLKQ_DEPTH_MAX];

	pthread_mutex_t		hearing;	/* the ring of answers */
	volatile uint32_t	heard;
	volatile uint32_t	asleep;		/* on `heard' */
	volatile uint32_t	overslept;	/* past what they slept for */
	volatile uint32_t	gone;		/* the window is no more */
};

#define PLACE(i)	((uint64_t)1 << (i))

/* ---- open and closed ---- */

/* A ring that the driver made, mapped here whole. */
static flipc2_channel_t
attach(mach_port_t entry, uint32_t bytes)
{
	flipc2_channel_t	ch = NULL;
	vm_address_t		at = 0;

	/* Each of its parts for as much as the entry lets (#911). */
	if (vm_map(mach_task_self(), &at, bytes, 0, TRUE, entry, 0, FALSE,
		   VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
		   VM_INHERIT_NONE) != KERN_SUCCESS)
		return NULL;
	if (flipc2_channel_attach_remote(at, bytes, &ch) == FLIPC2_SUCCESS)
		return ch;
	(void)vm_deallocate(mach_task_self(), at, bytes);
	return NULL;
}

kern_return_t
blk_queue_open(mach_port_t window, unsigned int depth, struct blk_queue **out)
{
	struct blk_queue	*q = malloc(sizeof *q);
	mach_port_t		requests = MACH_PORT_NULL, answers = MACH_PORT_NULL;
	unsigned int		bytes = 0;
	kern_return_t		kr = KERN_RESOURCE_SHORTAGE;

	if (q != NULL) {
		memset(q, 0, sizeof *q);
		q->window = window;
		kr = blkq_about(window, &q->about);
		if (kr == KERN_SUCCESS)
			kr = blkq_queue(window, depth, &requests, &answers, &bytes,
					&q->depth);
		if (kr == KERN_SUCCESS && (q->depth == 0 ||
					   q->depth > BLKQ_DEPTH_MAX))
			kr = KERN_FAILURE;
	}
	if (kr == KERN_SUCCESS) {
		q->requests = attach(requests, bytes);
		q->answers = attach(answers, bytes);
		if (q->requests == NULL || q->answers == NULL)
			kr = KERN_RESOURCE_SHORTAGE;
	}
	if (MACH_PORT_VALID(requests))
		(void)mach_port_deallocate(mach_task_self(), requests);
	if (MACH_PORT_VALID(answers))
		(void)mach_port_deallocate(mach_task_self(), answers);
	if (kr != KERN_SUCCESS) {
		if (q != NULL && q->requests != NULL)
			(void)flipc2_channel_detach(q->requests);
		if (q != NULL && q->answers != NULL)
			(void)flipc2_channel_detach(q->answers);
		free(q);
		(void)mach_port_deallocate(mach_task_self(), window);
		return kr;
	}
	q->free = q->depth == 64 ? ~(uint64_t)0 : PLACE(q->depth) - 1;
	(void)pthread_mutex_init(&q->asking, NULL);
	(void)pthread_mutex_init(&q->hearing, NULL);
	*out = q;
	return KERN_SUCCESS;
}

/* The window ends with its last send right, which is this one; and the capabilities that
 * were asked for here are given back, which nobody else would do while this task lives. */
void
blk_queue_close(struct blk_queue *q)
{
	unsigned int	i;

	(void)mach_port_deallocate(mach_task_self(), q->window);
	for (i = 0; i < BLKQ_BUFFERS; i++)
		if (q->lent[i] != 0)
			(void)cap_revoke(q->lent[i]);
	(void)flipc2_channel_detach(q->requests);
	(void)flipc2_channel_detach(q->answers);
	(void)pthread_mutex_destroy(&q->asking);
	(void)pthread_mutex_destroy(&q->hearing);
	free(q);
}

const struct blkq_about *
blk_queue_about(const struct blk_queue *q)
{
	return &q->about;
}

unsigned int
blk_queue_depth(const struct blk_queue *q)
{
	return q->depth;
}

mach_port_t
blk_queue_window(const struct blk_queue *q)
{
	return q->window;
}

void
blk_queue_wakes(const struct blk_queue *q, uint32_t *driver, uint32_t *mine)
{
	*driver = q->requests->prod->wakeups;
	*mine = q->answers->prod->wakeups;
}

uint32_t
blk_queue_overslept(const struct blk_queue *q)
{
	return q->overslept;
}

/* ---- buffers ---- */

kern_return_t
blk_queue_lend(struct blk_queue *q, uint64_t region, uint32_t *buffer)
{
	struct uros_cap	mine, its;
	uint64_t	bytes = 0;
	unsigned int	number = 0;
	kern_return_t	kr;

	kr = cap_request(RESOURCE_DMA_BUFFER, region,
			 CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0, &mine);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = cap_derive_for(&mine, mine.allowed_ops, 0, q->window, &its);
	if (kr == KERN_SUCCESS)
		kr = blkq_lend(q->window, its, &number, &bytes);
	if (kr == KERN_SUCCESS && number >= BLKQ_BUFFERS)
		kr = KERN_FAILURE;
	/* The driver's is a child of this one, and goes with it. */
	if (kr == KERN_SUCCESS)
		q->lent[number] = mine.cap_id;
	else
		(void)cap_revoke(mine.cap_id);
	memset(&mine, 0, sizeof mine);
	memset(&its, 0, sizeof its);
	*buffer = number;
	return kr;
}

kern_return_t
blk_queue_take_back(struct blk_queue *q, uint32_t buffer)
{
	kern_return_t	kr;

	if (buffer >= BLKQ_BUFFERS || q->lent[buffer] == 0)
		return KERN_INVALID_ARGUMENT;
	kr = blkq_take_back(q->window, buffer);
	(void)cap_revoke(q->lent[buffer]);
	q->lent[buffer] = 0;
	return kr;
}

/* ---- answers ---- */

/* With `hearing' held: every answer that is there.  How many. */
static unsigned int
hear_all(struct blk_queue *q)
{
	struct flipc2_desc	*a;
	uint64_t		freed = 0;
	unsigned int		n;

	for (n = 0; n < q->depth &&
	     (a = flipc2_consume_peek_at(q->answers, n)) != NULL; n++) {
		const uint64_t		place = a->cookie;
		struct blk_request	*r;

		if (place >= q->depth ||
		    (r = __atomic_load_n(&q->asked[place], __ATOMIC_ACQUIRE))
		    == NULL)
			continue;
		q->asked[place] = NULL;
		freed |= PLACE(place);
		r->moved = (uint32_t)a->data_length;
		r->kr = (kern_return_t)a->status;
		__atomic_store_n(&r->over, 1, __ATOMIC_RELEASE);
	}
	if (n == 0)
		return 0;
	/* Off the ring before their places are anybody's: the driver counts a request
	 * for as long as its answer is there. */
	flipc2_consume_release_n(q->answers, n);
	(void)__atomic_or_fetch(&q->free, freed, __ATOMIC_SEQ_CST);
	return n;
}

/* The window is no more, and nobody will answer: what was asked is over. */
static void
nobody_there(struct blk_queue *q)
{
	unsigned int	i;

	__atomic_store_n(&q->gone, 1, __ATOMIC_SEQ_CST);
	pthread_mutex_lock(&q->asking);
	(void)hear_all(q);
	for (i = 0; i < q->depth; i++) {
		struct blk_request	*r = q->asked[i];

		if (r == NULL)
			continue;
		q->asked[i] = NULL;
		r->moved = 0;
		r->kr = KERN_TERMINATED;
		__atomic_store_n(&r->over, 1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&q->asking);
}

static int
is_there(const struct blk_queue *q)
{
	mach_port_type_t	type = 0;

	return mach_port_type(mach_task_self(), q->window, &type) == KERN_SUCCESS &&
	       (type & MACH_PORT_TYPE_SEND) != 0;
}

/* `r' is over; or any place is free, where there is no `r'. */
static int
has_come(const struct blk_queue *q, const struct blk_request *r)
{
	return r != NULL ? __atomic_load_n(&r->over, __ATOMIC_ACQUIRE) != 0
			 : __atomic_load_n(&q->free, __ATOMIC_SEQ_CST) != 0;
}

/*
 * 🔴 WHOEVER HAS HAD `hearing' SAYS SO TO THOSE THAT SLEEP, once it has let go of it, and
 * whatever it heard: they found it taken, and nobody reads the ring for them any more.
 */
static void
have_them_look(struct blk_queue *q)
{
	(void)__atomic_add_fetch(&q->heard, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&q->asleep, __ATOMIC_SEQ_CST) != 0)
		(void)urmach_futex((unsigned int *)(uintptr_t)&q->heard,
				   URMACH_FUTEX_WAKE | URMACH_FUTEX_PRIVATE,
				   INT32_MAX, 0, NULL);
}

/* The driver, asleep when this thread put requests on the ring, is woken for them. */
static void
wake_it(struct blk_queue *q, int *owed)
{
	if (*owed)
		flipc2_produce_wake(q->requests);
	*owed = 0;
}

/*
 * With `hearing' held: the ring read, and slept on where there is nothing.  Whether that
 * was for something that had come already: asked before `hearing' is let go of, since
 * nobody else can hear anything until then.
 */
static int
listen_for(struct blk_queue *q, const struct blk_request *r, int *owed)
{
	struct flipc2_desc	*a;
	flipc2_return_t		came;

	/* Whoever had `hearing' until now may have heard it. */
	if (hear_all(q) != 0 || q->gone || has_come(q, r))
		return 0;
	if (*owed)
		came = flipc2_consume_wait_waking(q->answers, LISTEN_MS, q->requests,
						  &a);
	else
		came = flipc2_consume_wait_timed(q->answers, LOOKS, LISTEN_MS, &a);
	*owed = 0;
	if (came == FLIPC2_SUCCESS)
		(void)hear_all(q);
	else if (is_there(q))
		return has_come(q, r);
	else
		nobody_there(q);
	return 0;
}

/* Until something has been heard, by this thread or by another, unless what is waited for
 * has come. */
static void
hear(struct blk_queue *q, const struct blk_request *r, int *owed)
{
	const uint32_t	before = __atomic_load_n(&q->heard, __ATOMIC_SEQ_CST);
	int		late;

	if (has_come(q, r))
		return;
	if (pthread_mutex_trylock(&q->hearing) == 0) {
		late = listen_for(q, r, owed);
		pthread_mutex_unlock(&q->hearing);
		have_them_look(q);
	} else {
		wake_it(q, owed);
		(void)__atomic_add_fetch(&q->asleep, 1, __ATOMIC_SEQ_CST);
		late = urmach_futex((unsigned int *)(uintptr_t)&q->heard,
				    URMACH_FUTEX_WAIT | URMACH_FUTEX_PRIVATE,
				    before, LISTEN_MS, NULL)
		       == KERN_OPERATION_TIMED_OUT && has_come(q, r);
		(void)__atomic_sub_fetch(&q->asleep, 1, __ATOMIC_SEQ_CST);
	}
	if (late)
		(void)__atomic_add_fetch(&q->overslept, 1, __ATOMIC_RELAXED);
}

int
blk_done(struct blk_queue *q, struct blk_request *r)
{
	if (!has_come(q, r) && pthread_mutex_trylock(&q->hearing) == 0) {
		(void)hear_all(q);
		pthread_mutex_unlock(&q->hearing);
		have_them_look(q);
	}
	return has_come(q, r);
}

kern_return_t
blk_wait(struct blk_queue *q, struct blk_request *r)
{
	int	owed = 0;

	while (!has_come(q, r))
		hear(q, r, &owed);
	return r->kr;
}

/* ---- requests ---- */

/* On the ring, all of them; and whether the driver is to be woken for the last. */
static kern_return_t
give(struct blk_queue *q, struct blk_request *const *r, unsigned int n, int *owed)
{
	unsigned int	i, done = 0, now;

	for (i = 0; i < n; i++)
		r[i]->over = 0;
	while (done < n) {
		pthread_mutex_lock(&q->asking);
		if (q->gone) {
			pthread_mutex_unlock(&q->asking);
			for (; done < n; done++) {
				r[done]->kr = KERN_TERMINATED;
				r[done]->moved = 0;
				r[done]->over = 1;
			}
			return KERN_TERMINATED;
		}
		for (now = 0; done < n; now++, done++) {
			const uint64_t		free = __atomic_load_n(&q->free,
							__ATOMIC_ACQUIRE);
			struct flipc2_desc	*d;
			unsigned int		place;

			/* The ring has as many as the queue is deep, or more, and an
			 * answer that made this place free let go of its request's
			 * descriptor long before. */
			if (free == 0 || (d = flipc2_produce_reserve_at(q->requests,
									now)) == NULL)
				break;
			place = (unsigned)__builtin_ctzll(free);
			(void)__atomic_and_fetch(&q->free, ~PLACE(place),
						 __ATOMIC_SEQ_CST);
			memset(d, 0, sizeof *d);
			d->opcode = r[done]->op;
			d->cookie = place;
			d->data_offset = r[done]->offset;
			d->data_length = r[done]->bytes;
			d->param[0] = r[done]->block;
			d->param[1] = r[done]->buffer;
			__atomic_store_n(&q->asked[place], r[done],
					 __ATOMIC_RELEASE);
		}
		if (now != 0)
			*owed |= flipc2_produce_commit_owing(q->requests, now);
		pthread_mutex_unlock(&q->asking);
		if (done < n)
			hear(q, NULL, owed);
	}
	return KERN_SUCCESS;
}

kern_return_t
blk_submit(struct blk_queue *q, struct blk_request *const *r, unsigned int n)
{
	int		owed = 0;
	kern_return_t	kr = give(q, r, n, &owed);

	wake_it(q, &owed);
	return kr;
}

/* The driver is woken by this thread's going to sleep: listen_for(). */
kern_return_t
blk_carry_out(struct blk_queue *q, struct blk_request *const *r, unsigned int n)
{
	int		owed = 0;
	unsigned int	i;
	kern_return_t	kr = give(q, r, n, &owed);

	for (i = 0; i < n; i++)
		while (!has_come(q, r[i]))
			hear(q, r[i], &owed);
	wake_it(q, &owed);
	return kr;
}
