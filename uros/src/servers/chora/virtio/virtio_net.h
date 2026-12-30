/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * virtio_net -- a virtio network card, over virtio_pci and libdriver (#978).
 *
 * What a module of chora needs of the card: opened, what its address is and whether
 * its link is up; frames sent, as many at a time as there are places, each slept for
 * until the card is done with it; and frames received, handed over as the interrupt
 * brings them.  Whom they are for is the module's: virtio_net_probe's questions, the
 * network's in #479.
 *
 * Written from VIRTIO 1.4, Committee Specification 01, §5.1.  A frame goes whole, its
 * checksums done, and comes in one buffer: no offload is taken, nor what would have
 * the card cut a frame up or put two together.
 */

#ifndef _VIRTIO_NET_H_
#define _VIRTIO_NET_H_

#include "virtio_pci.h"

#define VIRTIO_NET_LEAST	14u	/* of a frame: its Ethernet header */
#define VIRTIO_NET_MOST		1514u	/* and the longest, without its check */
#define VIRTIO_NET_BUFFERS	128u	/* for what is received, at the most */

/*
 * A frame received: `bytes' at `frame', until this returns, for they are the card's
 * again then.  On the interrupt's thread, one at a time, and from before
 * virtio_net_open() is back.  The card can write there until it is reset: what is
 * judged is to be copied first.
 *
 * ⚠️ Nothing is sent from here: virtio_net_send() sleeps until this very thread looks.
 */
typedef void	virtio_net_got_t(void *arg, const volatile uint8_t *frame,
				 unsigned int bytes);

/* One way of the two: a queue, and in the same memory a buffer for each entry. */
struct virtio_net_way {
	struct virtio_queue	q;
	struct driver_dma	memory;
	unsigned int		buffers_at;
};

struct virtio_net {
	struct virtio_pci	v;
	struct virtio_net_way	received;	/* receiveq1, and transmitq1 */
	struct virtio_net_way	sent;
	struct driver_commands	sends;
	uint8_t			cards[VIRTIO_NET_BUFFERS];	/* it has this one */
	virtio_net_got_t	*got;
	void			*arg;

	uint8_t			mac[6];
	uint32_t		frames;		/* handed over, for a test, */
	uint32_t		amiss;		/* and what no frame was in */
};

/* 1, the card at work; or -1, said, and nothing that it asked for is kept. */
int		virtio_net_open(struct virtio_net *n, struct driver *d,
				virtio_net_got_t *got, void *arg);

/* And let go of, no frame of the caller's under way: `got' is not running when this
 * returns, nor will be. */
void		virtio_net_close(struct virtio_net *n);

/* Whether its link is up at this moment. */
int		virtio_net_link(const struct virtio_net *n);

/*
 * Send the `bytes' at `frame', from its Ethernet header on and without its check.
 * They are the caller's again when this returns.  KERN_INVALID_ARGUMENT for a length
 * that no frame has; and libdriver.h says what the other answers are: a card says
 * that it is done with a frame and not whether anybody had it.
 */
kern_return_t	virtio_net_send(struct virtio_net *n, const void *frame,
				unsigned int bytes, unsigned int ms);

#endif /* _VIRTIO_NET_H_ */
