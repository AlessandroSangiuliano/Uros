/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/* virtio_net.c -- see virtio_net.h. */

#include "virtio_net.h"

#include <mach.h>
#include <stddef.h>
#include <string.h>

/* What the card offers and this takes (§5.1.3). */
#define F_MAC			((uint64_t)1 << 5)
#define F_STATUS		((uint64_t)1 << 16)

/* struct virtio_net_config (§5.1.4). */
#define CONFIG_MAC		0u
#define CONFIG_STATUS		6u
#define STATUS_LINK_UP		1u

enum { RECEIVEQ1 = 0, TRANSMITQ1 = 1 };

/*
 * What goes before each frame (§5.1.9), its last field there with VERSION_1 whether
 * or not buffers are put together.  All of it zero for a frame to be sent as it is
 * (§5.1.9.2.1), and none of it said anything by one that came: no offload was taken.
 */
struct header {
	uint8_t		flags;
	uint8_t		gso_type;
	uint16_t	hdr_len;
	uint16_t	gso_size;
	uint16_t	csum_start;
	uint16_t	csum_offset;
	uint16_t	num_buffers;
};
_Static_assert(sizeof(struct header) == 12, "§5.1.9's layout");

/* A header and a frame, in one buffer.  The specification asks for 1526 bytes of
 * one that is received into (§5.1.9.3.1); a tagged frame has 4 more. */
#define BUFFER			1536u
_Static_assert(BUFFER >= sizeof(struct header) + VIRTIO_NET_MOST + 4 &&
	       BUFFER % 64 == 0, "a frame fits, and shares no line with another");

static volatile uint8_t *
buffer(const struct virtio_net_way *w, unsigned int i)
{
	return (volatile uint8_t *)w->memory.va + w->buffers_at + i * BUFFER;
}

static uint64_t
buffer_at(const struct virtio_net_way *w, unsigned int i)
{
	return w->memory.device_addr + w->buffers_at + i * BUFFER;
}

/* ---- frames sent ---- */

static void
net_give(void *arg, unsigned int s)
{
	virtio_queue_give(&((struct virtio_net *)arg)->sent.q, (uint16_t)s);
}

static uint64_t
net_over(void *arg, uint64_t given, uint64_t *failed)
{
	struct virtio_net	*n = arg;
	uint64_t		over = 0;
	uint32_t		head, wrote;

	(void)failed;		/* it has no word for one that did not go */
	while (virtio_queue_done(&n->sent.q, &head, &wrote))
		if (head < DRIVER_COMMANDS_MAX && given & ((uint64_t)1 << head))
			over |= (uint64_t)1 << head;
	return over;
}

static const struct driver_commands_ops net_sends = { net_give, net_over };

kern_return_t
virtio_net_send(struct virtio_net *n, const void *frame, unsigned int bytes,
		unsigned int ms)
{
	uint8_t		*to;
	kern_return_t	kr;
	int		s;

	if (bytes < VIRTIO_NET_LEAST || bytes > VIRTIO_NET_MOST)
		return KERN_INVALID_ARGUMENT;
	s = driver_command_begin(&n->sends);
	if (s < 0)
		return KERN_RESOURCE_SHORTAGE;
	/* This thread's alone until it is given. */
	to = (uint8_t *)(uintptr_t)buffer(&n->sent, (unsigned int)s);
	memset(to, 0, sizeof(struct header));
	memcpy(to + sizeof(struct header), frame, bytes);
	n->sent.q.desc[s] = (struct virtq_desc){
		buffer_at(&n->sent, (unsigned int)s),
		(uint32_t)sizeof(struct header) + bytes, 0, 0 };

	driver_command_give(&n->sends, (unsigned int)s);
	kr = driver_command_wait(&n->sends, (unsigned int)s, ms);
	driver_command_end(&n->sends, (unsigned int)s);
	return kr;
}

/* ---- frames received ---- */

static void
lend_buffer(struct virtio_net *n, unsigned int i)
{
	n->cards[i] = 1;
	virtio_queue_put(&n->received.q, (uint16_t)i);
}

/*
 * What the card is done with, each handed over and its buffer lent again; no more
 * at a time than it has buffers, and 1 when there were as many.  The card is told of
 * them once, at the end: it looks by itself while it has any left.
 */
static int
take_received(struct virtio_net *n)
{
	const unsigned int	most = n->received.q.size;
	unsigned int		taken;
	uint32_t		i, wrote;

	for (taken = 0; taken < most &&
	     virtio_queue_done(&n->received.q, &i, &wrote); taken++) {
		if (i >= n->received.q.size || !n->cards[i]) {
			n->amiss++;	/* its word: a buffer that it has not */
			continue;
		}
		n->cards[i] = 0;
		if (wrote < sizeof(struct header) + VIRTIO_NET_LEAST ||
		    wrote > BUFFER) {
			n->amiss++;
		} else {
			n->frames++;
			n->got(n->arg, buffer(&n->received, i)
			       + sizeof(struct header),
			       wrote - (uint32_t)sizeof(struct header));
		}
		lend_buffer(n, i);
	}
	if (taken != 0)
		virtio_queue_tell(&n->received.q);
	return taken != 0 && taken == most;
}

/* Frames can come for as long as others send them: whoever sent one from here is
 * woken in between. */
static void
net_rang(void *arg)
{
	struct virtio_net	*n = arg;

	do
		driver_commands_look(&n->sends);
	while (take_received(n));
}

/* ---- the card ---- */

int
virtio_net_link(const struct virtio_net *n)
{
	/* "If the driver does not negotiate the VIRTIO_NET_F_STATUS feature, it
	 * SHOULD assume the link is active" (§5.1.4.2). */
	return !(n->v.features & F_STATUS) ||
	       (virtio_config16(&n->v, CONFIG_STATUS) & STATUS_LINK_UP);
}

/* The largest power of two that is neither past `most' nor past `cap', one itself. */
static unsigned int
entries(unsigned int most, unsigned int cap)
{
	unsigned int	size;

	for (size = 1; size * 2 <= most && size < cap; size *= 2)
		;
	return size;
}

/* Queue `index', of as many entries as it has up to `cap', and its buffers. */
static int
start(struct virtio_net *n, struct virtio_net_way *w, unsigned int index,
      unsigned int cap)
{
	struct driver	*d = n->v.d;
	unsigned int	most = virtio_queue_most(&n->v, index), size;

	size = entries(most, cap);
	if (size < 2 || size > most) {
		driver_log(d, "its queue %u has %u entries, too few", index, most);
		return 0;
	}
	w->buffers_at = ((unsigned int)virtio_queue_bytes(size) + 63u) & ~63u;
	if (driver_dma_alloc(d, w->buffers_at + size * BUFFER, &w->memory)
	    != KERN_SUCCESS) {
		driver_log(d, "no memory for the %u buffers of its queue %u", size,
			   index);
		return 0;
	}
	return virtio_queue_start(&n->v, &w->q, index, size,
				  (void *)(uintptr_t)w->memory.va,
				  w->memory.device_addr);
}

/* What virtio_net_open() does once the device is open: whatever way out it takes,
 * virtio_net_close() gives back what it had. */
static int
bring_up(struct virtio_net *n)
{
	struct driver	*d = n->v.d;
	unsigned int	i;

	if (!(n->v.features & F_MAC)) {
		driver_log(d, "it has no address of its own, and is given none: not "
			   "driven");
		return 0;
	}
	virtio_config_read(&n->v, CONFIG_MAC, n->mac, sizeof n->mac);

	if (!start(n, &n->received, RECEIVEQ1, VIRTIO_NET_BUFFERS) ||
	    !start(n, &n->sent, TRANSMITQ1, DRIVER_COMMANDS_MAX))
		return 0;
	driver_commands_depth(&n->sends, n->sent.q.size);
	/* Lent before the card is at work, and told of after (§3.1.1). */
	for (i = 0; i < n->received.q.size; i++) {
		n->received.q.desc[i] = (struct virtq_desc){
			buffer_at(&n->received, i), BUFFER, VIRTQ_DESC_F_WRITE, 0 };
		lend_buffer(n, i);
	}
	virtio_ready(&n->v);
	virtio_queue_tell(&n->received.q);

	driver_log(d, "%02x:%02x:%02x:%02x:%02x:%02x, its link %s; %u buffers for "
		   "what it receives and %u frames sent at a time, at %s addresses",
		   n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4],
		   n->mac[5], virtio_net_link(n) ? "up" : "down",
		   n->received.q.size, n->sent.q.size,
		   n->v.features & VIRTIO_F_ACCESS_PLATFORM ? "the platform's"
							    : "physical");
	return 1;
}

int
virtio_net_open(struct virtio_net *n, struct driver *d, virtio_net_got_t *got,
		void *arg)
{
	memset(n, 0, sizeof *n);
	n->got = got;
	n->arg = arg;
	/* Before the interrupt, which looks at them, and which others can ring where
	 * it is a line that the card shares. */
	if (driver_commands_init(&n->sends, d, &net_sends, n, DRIVER_COMMANDS_MAX)
	    != KERN_SUCCESS)
		return -1;
	if (virtio_open(&n->v, d, F_MAC | F_STATUS, net_rang, n) > 0 && bring_up(n))
		return 1;
	virtio_net_close(n);
	return -1;
}

/* Given back, or left to a card that would not be reset and may write there. */
static void
let_go(struct virtio_net *n, struct virtio_net_way *w, int at_rest)
{
	if (at_rest)
		driver_dma_free(n->v.d, &w->memory);
	else
		driver_dma_leave(n->v.d, &w->memory);
}

/* The reset first: the card writes in its buffers whenever a frame comes. */
void
virtio_net_close(struct virtio_net *n)
{
	int	at_rest;

	if (n->v.d == NULL)
		return;
	at_rest = virtio_reset(&n->v);
	virtio_close(&n->v);
	driver_commands_end(&n->sends);
	let_go(n, &n->received, at_rest);
	let_go(n, &n->sent, at_rest);
}
