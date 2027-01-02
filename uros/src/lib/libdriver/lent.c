/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * The buffers that a driver's clients lend the device (#965): libdriver.h says what a
 * loan is and what is counted.  Here, when one goes.
 *
 * A loan ends twice over: its owner frees the memory, or dies, and the kernel asks this
 * task about it by the buffer's name; and the client that lent it takes it back, or
 * goes.  In either order, and in the middle of a transfer or not.  The first is answered,
 * and the second frees what is kept here, when nothing is under way in it and no request
 * is on its way there.
 *
 * One buffer may be lent more than once, by one capability after another or to two
 * windows of a disk: each has a record, and the kernel is answered when none of them has
 * anything under way.
 */

#include "libdriver.h"

#include <mach.h>
#include <mach/mach_traps.h>		/* urmach_cap_epoch() */
#include <device/device_types.h>	/* DEVICE_DMA_LENT_MSGH_ID */
#include <libcap.h>
#include <stdlib.h>
#include <string.h>

#include "device_master.h"

#define PAGE		((uint64_t)4096)

struct driver_lent {
	struct driver_lent	*next;
	struct uros_cap		cap;
	uint32_t		epoch;		/* the revocations', when it last held */
	uint64_t		ops;		/* what the device may do to it */
	uint64_t		bytes;
	int			isolated;	/* `base' and on; or each page's own */
	uint64_t		base;
	vm_address_t		*pages;		/* the kernel's list, this task's */
	mach_msg_type_number_t	n;

	unsigned int		holders;	/* driver_lent_drop()s to come */
	unsigned int		under_way;	/* transfers */
	int			going;		/* the kernel has asked about it */
};

/* The kernel is to ask at a port of chora's control thread, from the first loan on. */
static kern_return_t
ask_me(struct driver *d)
{
	mach_port_t	p = MACH_PORT_NULL;
	kern_return_t	kr;

	if (d->lent_port != MACH_PORT_NULL)
		return KERN_SUCCESS;
	if (!MACH_PORT_VALID(d->serve_set))
		return KERN_FAILURE;
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = mach_port_move_member(mach_task_self(), p, d->serve_set);
	if (kr == KERN_SUCCESS)
		kr = device_dma_lent_notify(d->master_device, d->bdf, p,
					    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		(void)mach_port_mod_refs(mach_task_self(), p,
					 MACH_PORT_RIGHT_RECEIVE, -1);
		return kr;
	}
	d->lent_port = p;
	return KERN_SUCCESS;
}

static void
forget(struct driver_lent *b)
{
	if (b->pages != NULL)
		(void)vm_deallocate(mach_task_self(), (vm_address_t)b->pages,
				    b->n * sizeof(vm_address_t));
	free(b);
}

kern_return_t
driver_lent_take(struct driver *d, const struct uros_cap *cap,
		 struct driver_lent **out)
{
	struct driver_lent	*b;
	natural_t		isolated = 0, identity = 0, ops = 0;
	vm_address_t		base = 0;
	kern_return_t		kr = ask_me(d);

	if (kr != KERN_SUCCESS)
		return kr;
	b = malloc(sizeof *b);
	if (b == NULL)
		return KERN_RESOURCE_SHORTAGE;
	memset(b, 0, sizeof *b);
	b->cap = *cap;
	/* Before the kernel is asked: a withdrawal after it moves the epoch past this. */
	b->epoch = (uint32_t)urmach_cap_epoch();
	kr = device_dma_map_foreign_region(d->master_device, d->bdf,
					   (char *)&b->cap, sizeof b->cap,
					   &isolated, &identity, &base, &ops,
					   &b->pages, &b->n);
	if (kr == KERN_SUCCESS && b->n == 0)
		kr = KERN_INVALID_ADDRESS;
	if (kr != KERN_SUCCESS) {
		forget(b);
		return kr;
	}
	b->holders = 1;
	b->isolated = isolated != 0;
	b->base = base;
	b->ops = ops;
	b->bytes = b->n * PAGE;

	pthread_mutex_lock(&d->lent_lock);
	b->next = d->lent;
	d->lent = b;
	pthread_mutex_unlock(&d->lent_lock);
	*out = b;
	return KERN_SUCCESS;
}

uint64_t
driver_lent_bytes(const struct driver_lent *b)
{
	return b->bytes;
}

void
driver_lent_hold(struct driver *d, struct driver_lent *b)
{
	pthread_mutex_lock(&d->lent_lock);
	b->holders++;
	pthread_mutex_unlock(&d->lent_lock);
}

/* With the lock held: whether the capability holds, asked again when any has gone. */
static kern_return_t
holds(struct driver_lent *b)
{
	uint32_t	now = (uint32_t)urmach_cap_epoch();
	kern_return_t	kr;

	if (now == b->epoch)
		return KERN_SUCCESS;
	kr = urmach_cap_verify(&b->cap, cap_self(), RESOURCE_DMA_BUFFER, 0,
			       b->cap.resource_id);
	if (kr == KERN_SUCCESS)
		b->epoch = now;
	return kr;
}

/* Where `bytes' from `offset' on are, in as few parts as they make. */
static kern_return_t
parts(const struct driver *d, const struct driver_lent *b, uint64_t offset,
      uint32_t bytes, struct driver_segment *seg, unsigned int *segments)
{
	const unsigned int	most = *segments;
	unsigned int		n = 0;

	if (b->isolated) {
		if (most == 0)
			return KERN_RESOURCE_SHORTAGE;
		seg[0] = (struct driver_segment){ b->base + offset, bytes, 0 };
		*segments = 1;
		return KERN_SUCCESS;
	}
	while (bytes != 0) {
		uint64_t	in = offset % PAGE;
		uint64_t	at = b->pages[offset / PAGE] + in;
		uint32_t	here = bytes < PAGE - in ? bytes
							 : (uint32_t)(PAGE - in);

		if (at + here - 1 > d->dma_reach)
			return KERN_RESOURCE_SHORTAGE;
		if (n != 0 && seg[n - 1].at + seg[n - 1].bytes == at)
			seg[n - 1].bytes += here;
		else if (n == most)
			return KERN_RESOURCE_SHORTAGE;
		else
			seg[n++] = (struct driver_segment){ at, here, 0 };
		offset += here;
		bytes -= here;
	}
	*segments = n;
	return KERN_SUCCESS;
}

kern_return_t
driver_lent_begin(struct driver *d, struct driver_lent *b, uint64_t op,
		  uint64_t offset, uint32_t bytes, struct driver_segment *seg,
		  unsigned int *segments)
{
	kern_return_t	kr;

	/* In the order that cannot wrap. */
	if (bytes == 0 || offset > b->bytes || bytes > b->bytes - offset)
		return KERN_INVALID_ARGUMENT;
	if ((b->ops & op) == 0)
		return KERN_PROTECTION_FAILURE;

	pthread_mutex_lock(&d->lent_lock);
	if (b->going)
		kr = KERN_INVALID_ADDRESS;
	else
		kr = holds(b);
	if (kr == KERN_SUCCESS)
		kr = parts(d, b, offset, bytes, seg, segments);
	if (kr == KERN_SUCCESS)
		b->under_way++;
	pthread_mutex_unlock(&d->lent_lock);
	return kr;
}

kern_return_t
driver_lent_carry(struct driver *d, struct driver_lent *b, int into,
		  uint64_t offset, uint32_t bytes, vm_address_t at)
{
	const uint64_t	op = into ? CAP_OP_DMA_DEVICE_WRITE : CAP_OP_DMA_DEVICE_READ;
	kern_return_t	kr = KERN_SUCCESS;

	/* In the order that cannot wrap. */
	if (bytes == 0 || offset > b->bytes || bytes > b->bytes - offset)
		return KERN_INVALID_ARGUMENT;
	while (kr == KERN_SUCCESS && bytes != 0) {
		const uint32_t	in = (uint32_t)(offset % PAGE);
		const uint32_t	here = bytes < PAGE - in ? bytes : (uint32_t)PAGE - in;

		kr = device_dma_copy_lent(d->master_device, d->bdf,
					  b->pages[offset / PAGE] + in, (natural_t)op,
					  (char *)&b->cap, sizeof b->cap, at, here);
		offset += here;
		at += here;
		bytes -= here;
	}
	return kr;
}

/*
 * With the lock held: whether the buffer of the name `region' is one that the kernel
 * waits for, and the device has nothing of any loan of it in its hands.
 */
static int
done_with(const struct driver *d, uint64_t region)
{
	const struct driver_lent	*b;
	int				going = 0;

	for (b = d->lent; b != NULL; b = b->next)
		if (b->cap.resource_id == region) {
			if (b->under_way != 0)
				return 0;
			going |= b->going;
		}
	return going;
}

/* With the lock held: out of the list, if nobody wants it any more. */
static struct driver_lent *
taken_out(struct driver *d, struct driver_lent *b)
{
	struct driver_lent	**p;

	if (b->holders != 0 || b->under_way != 0)
		return NULL;
	for (p = &d->lent; *p != b; p = &(*p)->next)
		;
	*p = b->next;
	return b;
}

kern_return_t
driver_lent_end(struct driver *d, struct driver_lent *b)
{
	const uint64_t		region = b->cap.resource_id;
	struct driver_lent	*gone;
	kern_return_t		kr;
	int			answer;

	pthread_mutex_lock(&d->lent_lock);
	kr = holds(b);
	b->under_way--;
	answer = done_with(d, region);
	gone = taken_out(d, b);
	pthread_mutex_unlock(&d->lent_lock);
	if (answer)
		(void)device_dma_lent_done(d->master_device, d->bdf, region);
	if (gone != NULL)
		forget(gone);
	return kr;
}

void
driver_lent_drop(struct driver *d, struct driver_lent *b)
{
	struct driver_lent	*gone;

	pthread_mutex_lock(&d->lent_lock);
	b->holders--;
	gone = taken_out(d, b);
	pthread_mutex_unlock(&d->lent_lock);
	if (gone != NULL)
		forget(gone);
}

/*
 * One message may stand for several buffers.  Of one that no loan is left of, the
 * device has nothing: a loan stays in the list for as long as anything is under way.
 */
int
driver_lent_rang(struct driver *d, const mach_msg_header_t *in)
{
	struct driver_lent	*b;
	cap_u64_t		region = 0;

	if (d->lent_port == MACH_PORT_NULL || in->msgh_local_port != d->lent_port ||
	    in->msgh_id != DEVICE_DMA_LENT_MSGH_ID)
		return 0;
	while (device_dma_lent_going(d->master_device, d->bdf, region, &region)
	       == KERN_SUCCESS && region != 0) {
		int	busy = 0;

		pthread_mutex_lock(&d->lent_lock);
		for (b = d->lent; b != NULL; b = b->next)
			if (b->cap.resource_id == region) {
				b->going = 1;
				busy |= b->under_way != 0;
			}
		pthread_mutex_unlock(&d->lent_lock);
		if (!busy)
			(void)device_dma_lent_done(d->master_device, d->bdf,
						   region);
	}
	return 1;
}
