/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * blk_cap.c -- a device opened with a capability, and memory lent to it (blk.h), by either
 * of the protocols that libblk speaks (blk_private.h).
 *
 * In a file of its own, for what it needs that the rest does not: libcap, and where there
 * is a chora the queue, which its table brings in (blk_by_queue.c).
 */

#include <mach.h>
#include <mach/mach_port.h>
#include <mach/cap_name_hash.h>
#include <mach/cap_types.h>
#include <device/device.h>
#include <device/device_types.h>
#include <libcap.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blk_private.h"
#include "blk_by_queue.h"

/* ahci_batch.defs's, of a program that links its stubs, as blk.c has the others. */
extern kern_return_t device_register_dma(mach_port_t device, char *token,
		mach_msg_type_number_t token_count) __attribute__((weak));

static void
give_back(uint64_t cap_id)
{
	(void)cap_revoke(cap_id);
}

/* It was asked for here, and is given back as `dev' is closed: cap_server would keep it
 * for as long as this task lives. */
static void
until_closed(struct blk_dev *dev, uint64_t cap_id)
{
	dev->bd_give_back = give_back;
	dev->bd_cap[dev->bd_n_cap++] = cap_id;
}

/*
 * block_device_server's: the partition's port is known by its name and takes no request.
 * The one that does is this client's own, answered to the capability (#181).
 */
static struct blk_dev *
open_by_messages(const char *name, mach_port_t port, const struct uros_cap *cap)
{
	const security_token_t	none = { { 0, 0 } };
	mach_port_t		handle = MACH_PORT_NULL;
	unsigned int		rec_size, capacity;
	struct blk_dev		*dev;
	kern_return_t		kr;

	blk_ask_size(port, &rec_size, &capacity);
	kr = device_open_cap(port, MACH_PORT_NULL, D_READ | D_WRITE, none,
			     (char *)name, (char *)cap, sizeof *cap, &handle);
	if (kr != KERN_SUCCESS) {
		printf("blk: '%s' was not opened with a capability for it (kr=%d)\n",
		       name, kr);
		return NULL;
	}
	dev = blk_dev_make(name, handle, rec_size, capacity);
	if (dev == NULL)
		(void)mach_port_deallocate(mach_task_self(), handle);
	return dev;
}

/* What is at `port', which has that name. */
static struct blk_dev *
open_at(mach_port_t port, const char *name, mach_port_t device_port)
{
	uint32_t	type = RESOURCE_BLK_DEVICE;
	uint64_t	ops = CAP_OP_BLK_READ | CAP_OP_BLK_WRITE;
	struct blk_dev	*dev;
	struct uros_cap	cap;
	kern_return_t	kr;
	int		queued;

	queued = blk_is_queued(port, &type, &ops);
	kr = cap_request(type, cap_name_hash(name), ops, 0 /* no expiry */, &cap);
	/* Another system's partition, which this task's manifest does not say that it may
	 * write (#967): it is read. */
	if (kr != KERN_SUCCESS && type == RESOURCE_VOLUME && (ops & CAP_OP_VOLUME_OTHERS))
		kr = cap_request(type, cap_name_hash(name), CAP_OP_VOLUME_READ, 0, &cap);
	if (kr != KERN_SUCCESS) {
		printf("blk: no capability for '%s' (kr=%d)\n", name, kr);
		return NULL;
	}
	if (queued)
		dev = blk_open_queued(name, port, &cap, device_port);
	else
		dev = open_by_messages(name, port, &cap);
	if (dev != NULL) {
		until_closed(dev, cap.cap_id);
		printf("blk: '%s' is open by capability %llu, %u blocks of %u bytes, %s%s\n",
		       name, (unsigned long long)cap.cap_id, dev->bd_capacity,
		       dev->bd_rec_size, dev->bd_way != NULL ? "by its queue (#965)"
		       : "by messages", dev->bd_read_only ? ", to be read alone: it is "
		       "another system's (#967)" : "");
	} else
		give_back(cap.cap_id);
	memset(&cap, 0, sizeof cap);
	return dev;
}

struct blk_dev *
blk_open_cap(mach_port_t name_server_port, mach_port_t device_port, const char *name,
	     int wait)
{
	for (;;) {
		mach_port_t		port = blk_find(name_server_port, name, wait);
		mach_port_type_t	is = 0;
		struct blk_dev		*dev;

		if (!MACH_PORT_VALID(port))
			return NULL;
		dev = open_at(port, name, device_port);
		(void)mach_port_type(mach_task_self(), port, &is);
		(void)mach_port_deallocate(mach_task_self(), port);
		if (dev != NULL || !wait || !(is & MACH_PORT_TYPE_DEAD_NAME))
			return dev;
		/* The one who waits for a driver to come waits for the next (#968). */
		printf("blk: the driver of '%s' ended as it was asked for it, and another "
		       "is waited for (#968)\n", name);
	}
}

/*
 * #747: the capability is this task's, and what the server has is a child of it, derived
 * for the task that serves the device: it is the one that shows it to the kernel, and this
 * one's revocation takes it along.
 */
static kern_return_t
lend_by_messages(struct blk_dev *dev, uint64_t region)
{
	struct uros_cap	mine, its;
	kern_return_t	kr;

	if (device_register_dma == NULL)
		return KERN_NOT_SUPPORTED;
	kr = cap_request(RESOURCE_DMA_BUFFER, region,
			 CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0, &mine);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = cap_derive_for(&mine, mine.allowed_ops, 0, dev->bd_port, &its);
	if (kr == KERN_SUCCESS)
		kr = device_register_dma(dev->bd_port, (char *)&its, sizeof its);
	if (kr == KERN_SUCCESS)
		until_closed(dev, mine.cap_id);
	else
		give_back(mine.cap_id);
	memset(&mine, 0, sizeof mine);
	memset(&its, 0, sizeof its);
	return kr;
}

kern_return_t
blk_lend(struct blk_dev *dev, vm_address_t va, vm_size_t bytes, uint64_t region,
	 const vm_address_t *pages)
{
	struct blk_lent	*l = &dev->bd_lent[dev->bd_n_lent];
	const vm_size_t	n = bytes / 4096;
	kern_return_t	kr;

	if (dev->bd_n_lent == BLK_LENT_MAX || n == 0 || bytes % 4096 != 0)
		return KERN_INVALID_ARGUMENT;
	memset(l, 0, sizeof *l);
	l->region = region;
	if (dev->bd_way == NULL) {
		l->pages = malloc(n * sizeof *l->pages);
		if (l->pages == NULL)
			return KERN_RESOURCE_SHORTAGE;
		memcpy(l->pages, pages, n * sizeof *l->pages);
		kr = lend_by_messages(dev, region);
	} else
		kr = dev->bd_way->lend(dev, region, &l->number);
	if (kr != KERN_SUCCESS) {
		free(l->pages);
		l->pages = NULL;
		return kr;
	}
	l->va = va;
	l->bytes = bytes;
	dev->bd_n_lent++;
	return KERN_SUCCESS;
}
