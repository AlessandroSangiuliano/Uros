/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/* virtio_pci.c -- see virtio_pci.h. */

#include "virtio_pci.h"

#include <mach.h>
#include <mach/thread_switch.h>
#include <device/pci.h>
#include <stddef.h>
#include <string.h>
#include <sys/timers.h>			/* getclock() */

#define RESET_MS		1000	/* chosen: the specification bounds it not */

/* struct virtio_pci_cap (§4.1.4), read a dword at a time. */
#define CAP_VENDOR		0x09	/* PCI's, for what is a vendor's own */
#define CAP_TYPE(dw0)		((dw0) >> 24)
#define CAP_LEN(dw0)		(((dw0) >> 16) & 0xFFu)
#define CAP_NEXT(dw0)		(((dw0) >> 8) & 0xFCu)
#define CAP_BAR(dw1)		((dw1) & 0xFFu)
#define CAP_OFFSET		8u
#define CAP_LENGTH		12u
#define CAP_MULTIPLIER		16u	/* the notifications' alone */
enum { CAP_COMMON = 1, CAP_NOTIFY = 2, CAP_ISR = 3, CAP_DEVICE = 4 };

/* struct virtio_pci_common_cfg (§4.1.4.3), as far as it is used. */
struct common {
	uint32_t	device_feature_select;
	uint32_t	device_feature;
	uint32_t	driver_feature_select;
	uint32_t	driver_feature;
	uint16_t	config_msix_vector;
	uint16_t	num_queues;
	uint8_t		device_status;
	uint8_t		config_generation;
	uint16_t	queue_select;
	uint16_t	queue_size;
	uint16_t	queue_msix_vector;
	uint16_t	queue_enable;
	uint16_t	queue_notify_off;
	uint32_t	queue_desc[2];
	uint32_t	queue_driver[2];
	uint32_t	queue_device[2];
};
_Static_assert(offsetof(struct common, device_status) == 0x14 &&
	       offsetof(struct common, queue_desc) == 0x20 &&
	       sizeof(struct common) == 0x38, "§4.1.4.3's layout");

/* The device status (§2.1). */
#define STATUS_ACKNOWLEDGE	1u
#define STATUS_DRIVER		2u
#define STATUS_DRIVER_OK	4u
#define STATUS_FEATURES_OK	8u
#define STATUS_FAILED		128u

#define NO_VECTOR		0xFFFFu

static volatile struct common *
common(const struct virtio_pci *v)
{
	return (volatile struct common *)v->common;
}

int
virtio_reset(struct virtio_pci *v)
{
	struct timespec	t0, t;
	int		clocked = getclock(TIMEOFDAY, &t0) == 0;

	if (v->common == NULL)
		return 1;		/* never told of any memory */
	common(v)->device_status = 0;
	/* "The driver MUST wait for a read of device_status to return 0"
	 * (§4.1.4.3.2). */
	while (common(v)->device_status != 0) {
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
		if (!clocked || getclock(TIMEOFDAY, &t) != 0 ||
		    (int64_t)(t.tv_sec - t0.tv_sec) * 1000
		    + (t.tv_nsec - t0.tv_nsec) / 1000000 >= RESET_MS)
			return common(v)->device_status == 0;
	}
	return 1;
}

/*
 * The interrupt, a message or a line.  On a line the read of the ISR status is
 * what quiets the device (§4.1.4.5); with MSI-X it says nothing and is not read.
 */
static void
virtio_rang(struct driver *d, void *arg)
{
	struct virtio_pci	*v = arg;

	if (!d->irq_message)
		(void)*v->isr;
	v->rang(v->arg);
}

/* One structure of the device's: its BAR mapped, once, and it whole within it. */
static volatile uint8_t *
structure(struct virtio_pci *v, unsigned int at, unsigned int least,
	  uint32_t *bytes)
{
	uint32_t	dw1 = 0, offset = 0, length = 0;
	unsigned int	bar;

	if (driver_config_read(v->d, at + 4, &dw1) != KERN_SUCCESS ||
	    driver_config_read(v->d, at + CAP_OFFSET, &offset) != KERN_SUCCESS ||
	    driver_config_read(v->d, at + CAP_LENGTH, &length) != KERN_SUCCESS)
		return NULL;
	bar = CAP_BAR(dw1);
	if (bar > 5 || length < least)
		return NULL;
	if (v->bar[bar].va == NULL) {
		volatile void	*va = NULL;
		kern_return_t	kr = driver_map_bar(v->d, bar, &va,
						    &v->bar[bar].size);

		if (kr != KERN_SUCCESS) {
			driver_log(v->d, "BAR %u, where a structure of its is, was "
				   "not mapped: 0x%x", bar, kr);
			return NULL;
		}
		v->bar[bar].va = va;
	}
	if (offset > v->bar[bar].size || length > v->bar[bar].size - offset)
		return NULL;
	*bytes = length;
	return v->bar[bar].va + offset;
}

/*
 * Where the structures are: the first capability of each kind that can be used,
 * the device having put the one it prefers first (§4.1.4.1).
 */
static int
find_structures(struct virtio_pci *v)
{
	uint32_t	dw0 = 0, bytes = 0, isr_bytes = 0;
	unsigned int	at, seen;

	if (driver_config_read(v->d, 0x34, &dw0) != KERN_SUCCESS)
		return 0;
	at = dw0 & 0xFCu;
	/* No list is longer than the 48 capabilities that would fit. */
	for (seen = 0; at >= 0x40 && seen < 48; seen++, at = CAP_NEXT(dw0)) {
		if (driver_config_read(v->d, at, &dw0) != KERN_SUCCESS)
			return 0;
		if ((dw0 & 0xFFu) != CAP_VENDOR || CAP_LEN(dw0) < 16)
			continue;
		switch (CAP_TYPE(dw0)) {
		case CAP_COMMON:
			if (v->common == NULL)
				v->common = structure(v, at, sizeof(struct common),
						      &bytes);
			break;
		case CAP_NOTIFY:
			if (v->notify == NULL &&
			    driver_config_read(v->d, at + CAP_MULTIPLIER,
					       &v->notify_multiplier)
			    == KERN_SUCCESS)
				v->notify = structure(v, at, 2, &v->notify_bytes);
			break;
		case CAP_ISR:
			if (v->isr == NULL)
				v->isr = structure(v, at, 1, &isr_bytes);
			break;
		case CAP_DEVICE:
			if (v->config == NULL)
				v->config = structure(v, at, 4, &v->config_bytes);
			break;
		}
	}
	return v->common != NULL && v->notify != NULL && v->isr != NULL;
}

/* Steps 1 to 6 of §3.1.1: the reset, and the features that both have. */
static int
agree(struct virtio_pci *v, uint64_t wanted)
{
	volatile struct common	*c = common(v);
	uint64_t		offered;

	if (!virtio_reset(v)) {
		driver_log(v->d, "it did not come out of its reset in %u ms",
			   RESET_MS);
		return 0;
	}
	c->device_status = STATUS_ACKNOWLEDGE;
	c->device_status = STATUS_ACKNOWLEDGE | STATUS_DRIVER;
	c->device_feature_select = 0;
	offered = c->device_feature;
	c->device_feature_select = 1;
	offered |= (uint64_t)c->device_feature << 32;
	if (!(offered & VIRTIO_F_VERSION_1)) {
		driver_log(v->d, "it offers 0x%llx, and not VERSION_1: a legacy "
			   "device, not driven", (unsigned long long)offered);
		c->device_status |= STATUS_FAILED;
		return 0;
	}
	v->features = offered & (wanted | VIRTIO_F_VERSION_1
				 | VIRTIO_F_ACCESS_PLATFORM);
	c->driver_feature_select = 0;
	c->driver_feature = (uint32_t)v->features;
	c->driver_feature_select = 1;
	c->driver_feature = (uint32_t)(v->features >> 32);
	c->device_status |= STATUS_FEATURES_OK;
	if (!(c->device_status & STATUS_FEATURES_OK)) {
		driver_log(v->d, "it offers 0x%llx and would not have 0x%llx of "
			   "them", (unsigned long long)offered,
			   (unsigned long long)v->features);
		c->device_status |= STATUS_FAILED;
		return 0;
	}
	return 1;
}

/* virtio_open() but for what a refusal owes, which virtio_close() gives back from
 * wherever this had got to. */
static int
bring_up(struct virtio_pci *v, uint64_t wanted)
{
	struct driver	*d = v->d;
	kern_return_t	kr;

	v->commanded = driver_config_read(d, PCI_COMMAND, &v->command)
		       == KERN_SUCCESS &&
		       driver_bus_master(d, 0) == KERN_SUCCESS;
	if (!v->commanded)
		return 0;
	if (!find_structures(v)) {
		driver_log(d, "no virtio structures to be found: a legacy device, or "
			   "one whose registers were not mapped");
		return 0;
	}
	if (!agree(v, wanted))
		return 0;
	/* Reset, so that it has nobody's addresses any more. */
	if (driver_bus_master(d, 1) != KERN_SUCCESS)
		return 0;
	/* "If VIRTIO_F_ACCESS_PLATFORM is not offered, then a driver MUST pass only
	 * physical addresses to the device" (§6.1). */
	if (!(v->features & VIRTIO_F_ACCESS_PLATFORM) &&
	    driver_dma_physical(d) != KERN_SUCCESS)
		return 0;
	kr = driver_interrupt(d, virtio_rang, v);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "no interrupt to take, and no queue is polled: 0x%x",
			   kr);
		return 0;
	}
	/* What the device is may change under us, and nobody asks. */
	if (d->irq_message)
		common(v)->config_msix_vector = NO_VECTOR;
	return 1;
}

int
virtio_open(struct virtio_pci *v, struct driver *d, uint64_t wanted,
	    void (*rang)(void *arg), void *arg)
{
	memset(v, 0, sizeof *v);
	v->d = d;
	v->rang = rang;
	v->arg = arg;
	if (bring_up(v, wanted))
		return 1;
	virtio_close(v);
	return -1;
}

void
virtio_ready(struct virtio_pci *v)
{
	common(v)->device_status |= STATUS_DRIVER_OK;
}

/* Whoever gave the device memory has reset it already; it does no harm twice. */
void
virtio_close(struct virtio_pci *v)
{
	unsigned int	i;

	(void)virtio_reset(v);
	driver_interrupt_end(v->d);
	if (v->commanded)
		(void)driver_config_write(v->d, PCI_COMMAND, v->command & 0xFFFFu);
	v->commanded = 0;
	for (i = 0; i < 6; i++)
		if (v->bar[i].va != NULL) {
			(void)driver_unmap_region(v->d, v->bar[i].va,
						  v->bar[i].size);
			v->bar[i].va = NULL;
		}
	v->common = v->notify = v->isr = v->config = NULL;
}

uint16_t
virtio_config16(const struct virtio_pci *v, unsigned int at)
{
	if (v->config == NULL || at + 2 > v->config_bytes)
		return 0;
	return *(volatile uint16_t *)(v->config + at);
}

uint32_t
virtio_config32(const struct virtio_pci *v, unsigned int at)
{
	if (v->config == NULL || at + 4 > v->config_bytes)
		return 0;
	return *(volatile uint32_t *)(v->config + at);
}

/* Two halves, read again while the device changes them in between (§2.5.1). */
uint64_t
virtio_config64(const struct virtio_pci *v, unsigned int at)
{
	uint8_t		before;
	uint64_t	value;

	do {
		before = common(v)->config_generation;
		value = virtio_config32(v, at)
			| (uint64_t)virtio_config32(v, at + 4) << 32;
	} while (common(v)->config_generation != before);
	return value;
}

void
virtio_config_read(const struct virtio_pci *v, unsigned int at, uint8_t *to,
		   unsigned int bytes)
{
	uint8_t		before;
	unsigned int	i;

	do {
		before = common(v)->config_generation;
		for (i = 0; i < bytes; i++)
			to[i] = v->config != NULL && at + i < v->config_bytes
				? v->config[at + i] : 0;
	} while (common(v)->config_generation != before);
}

/* ---- queues ---- */

/* The descriptors, on 16 bytes; the driver's ring, on 2; the device's, on 4; each
 * with the two bytes at its end that go unused without EVENT_IDX (§2.7). */
#define DESC_BYTES(n)	((n) * sizeof(struct virtq_desc))
#define AVAIL_BYTES(n)	(4u + 2u * (n) + 2u)
#define USED_AT(n)	((DESC_BYTES(n) + AVAIL_BYTES(n) + 3u) & ~3ul)
#define USED_BYTES(n)	(4u + 8u * (n) + 2u)

vm_size_t
virtio_queue_bytes(unsigned int size)
{
	return (USED_AT(size) + USED_BYTES(size) + 15u) & ~15ul;
}

unsigned int
virtio_queue_most(struct virtio_pci *v, unsigned int index)
{
	volatile struct common	*c = common(v);

	if (index >= c->num_queues)
		return 0;
	c->queue_select = (uint16_t)index;
	return c->queue_size;
}

int
virtio_queue_start(struct virtio_pci *v, struct virtio_queue *q,
		   unsigned int index, unsigned int size, void *va, uint64_t at)
{
	volatile struct common	*c = common(v);
	uint64_t		avail = at + DESC_BYTES(size);
	uint64_t		used = at + USED_AT(size);
	uint64_t		bell;

	memset(q, 0, sizeof *q);
	q->index = index;
	q->size = size;
	q->desc = va;
	q->avail = (volatile struct virtq_avail *)((uint8_t *)va
						   + DESC_BYTES(size));
	q->used = (volatile struct virtq_used *)((uint8_t *)va + USED_AT(size));

	c->queue_select = (uint16_t)index;
	bell = (uint64_t)c->queue_notify_off * v->notify_multiplier;
	if (bell + 2 > v->notify_bytes) {
		driver_log(v->d, "queue %u would be told of at byte %llu of the %u "
			   "that it has for it", index, (unsigned long long)bell,
			   (unsigned)v->notify_bytes);
		return 0;
	}
	q->bell = (volatile uint16_t *)(v->notify + bell);
	c->queue_size = (uint16_t)size;
	c->queue_desc[0] = (uint32_t)at;
	c->queue_desc[1] = (uint32_t)(at >> 32);
	c->queue_driver[0] = (uint32_t)avail;
	c->queue_driver[1] = (uint32_t)(avail >> 32);
	c->queue_device[0] = (uint32_t)used;
	c->queue_device[1] = (uint32_t)(used >> 32);
	/* Its interrupt is entry 0, the one that libdriver took; "the driver MUST
	 * verify success by reading the Vector field" (§4.1.5.1.2.2). */
	if (v->d->irq_message) {
		c->queue_msix_vector = 0;
		if (c->queue_msix_vector != 0) {
			driver_log(v->d, "queue %u was refused an interrupt", index);
			return 0;
		}
	}
	c->queue_enable = 1;		/* after all of the others (§4.1.4.3.2) */
	if (c->queue_size != size || c->queue_enable != 1) {
		driver_log(v->d, "queue %u was given %u entries and enabled, and "
			   "says %u and %u", index, size, (unsigned)c->queue_size,
			   (unsigned)c->queue_enable);
		return 0;
	}
	return 1;
}

void
virtio_queue_put(struct virtio_queue *q, uint16_t head)
{
	q->avail->ring[q->given & (q->size - 1)] = head;
	/* The chain and its place before the index (§2.7.13). */
	__atomic_thread_fence(__ATOMIC_RELEASE);
	q->avail->idx = ++q->given;
}

/* The index before what says whether the device wants to be told. */
void
virtio_queue_tell(struct virtio_queue *q)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!(q->used->flags & VIRTQ_USED_F_NO_NOTIFY))
		*q->bell = (uint16_t)q->index;
}

void
virtio_queue_give(struct virtio_queue *q, uint16_t head)
{
	virtio_queue_put(q, head);
	virtio_queue_tell(q);
}

int
virtio_queue_done(struct virtio_queue *q, uint32_t *head, uint32_t *bytes)
{
	unsigned int	at = q->seen & (q->size - 1);

	if (q->used == NULL || q->seen == q->used->idx)
		return 0;
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	*head = q->used->ring[at].id;
	*bytes = q->used->ring[at].len;
	q->seen++;
	return 1;
}

void
virtio_queue_hold(struct virtio_queue *q, int held)
{
	q->avail->flags = held ? VIRTQ_AVAIL_F_NO_INTERRUPT : 0;
}
