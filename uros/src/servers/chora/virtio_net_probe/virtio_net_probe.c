/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * virtio_net_probe -- a test module of chora, for a virtio network card (#978): the
 * questions asked of virtio_net, which the module that serves the network will be
 * made of too (#479).  It asks who has an address, by ARP, and hears the answer by the
 * card's interrupt and in no other way.
 *
 * 🔴 IT SPEAKS ON A NETWORK, SO IT KNOWS ITS CARDS BY THEIR ADDRESSES.  Those are the
 * harness's to give (run-x86_64.sh --probe-net), each on a network of its own where
 * QEMU answers for 10.0.2.2.  Nothing is sent by any other card.
 *
 * Of the two, one has the legacy interface beside the modern one and goes by physical
 * addresses, whatever IOMMU there is; the other has the modern one alone, and goes by
 * the addresses that the platform gives it.
 *
 * ⚠️ A test module: what it was asked to see and did not is a WRONG.  Its count of
 * the questions is the last thing that it says of its card.
 */

#include "virtio_net.h"
#include "chora_module.h"
#include "gives_back.h"

#include <mach.h>
#include <mach/urmach_futex.h>
#include <pthread.h>
#include <string.h>
#include <sys/timers.h>

#define F_MAC			((uint64_t)1 << 5)
#define F_STATUS		((uint64_t)1 << 16)

static const struct probed_card {
	uint8_t		mac[6];
	int		platform;	/* it goes by the platform's addresses */
} cards[] = {
	{ { 0x52, 0x54, 0x00, 0x55, 0x4e, 0x01 }, 0 },
	{ { 0x52, 0x54, 0x00, 0x55, 0x4e, 0x02 }, 1 },
};

#define SEND_MS			10000	/* chosen, and so is the next */
#define ANSWER_MS		10000
#define SILENCE_MS		300
#define THREADS			8
#define ROUNDS			64	/* questions each: the rings go round */

/* An ARP packet for IPv4 behind its Ethernet header (RFC 826), and what a frame is
 * at the least: 60 bytes without its check. */
enum {
	TO = 0, BY = 6, TYPE = 12, HTYPE = 14, PTYPE = 16, HLEN = 18, PLEN = 19,
	OPER = 20, SHA = 22, SPA = 28, THA = 32, TPA = 38, ARP_END = 42,
	FRAME = 60
};
#define TYPE_ARP		0x0806u
#define TYPE_IPV4		0x0800u
#define OPER_REQUEST		1u
#define OPER_REPLY		2u

#define GATEWAY			0x0A000202u	/* 10.0.2.2, QEMU's */
#define NOBODY			0x0A00024Du	/* 10.0.2.77, nobody's */

/*
 * A question, known by the address that it is asked from: an answer goes back to that
 * one, and an ARP packet has nothing else to be known by.
 */
#define FROM			0x0A400000u	/* 10.64.0.0, and the number */
#define QUESTIONS		(2 + THREADS * ROUNDS)

static struct question {
	uint32_t	of;		/* who has this one */
	unsigned int	heard;		/* and then 1; slept on */
	uint8_t		mac[6];		/* that one, by the answer */
} questions[QUESTIONS];

static struct virtio_net	net;

static void
put16(uint8_t *at, uint32_t v)
{
	at[0] = (uint8_t)(v >> 8);
	at[1] = (uint8_t)v;
}

static void
put32(uint8_t *at, uint32_t v)
{
	put16(at, v >> 16);
	put16(at + 2, v);
}

static uint32_t
get16(const uint8_t *at)
{
	return (uint32_t)at[0] << 8 | at[1];
}

static uint32_t
get32(const uint8_t *at)
{
	return get16(at) << 16 | get16(at + 2);
}

/* From the interrupt: an answer to one of the questions, and nothing else. */
static void
heard(void *arg, const volatile uint8_t *frame, unsigned int bytes)
{
	uint8_t		f[ARP_END];
	struct question	*q;
	uint32_t	number;
	unsigned int	i;

	(void)arg;
	if (bytes < ARP_END)
		return;
	for (i = 0; i < ARP_END; i++)
		f[i] = frame[i];
	number = get32(f + TPA) - FROM;
	if (get16(f + TYPE) != TYPE_ARP || get16(f + OPER) != OPER_REPLY ||
	    number >= QUESTIONS)
		return;
	q = &questions[number];
	if (get32(f + SPA) != q->of || memcmp(f + TO, net.mac, 6) != 0 ||
	    memcmp(f + THA, net.mac, 6) != 0)
		return;
	memcpy(q->mac, f + SHA, 6);
	__atomic_store_n(&q->heard, 1, __ATOMIC_RELEASE);
	(void)urmach_futex(&q->heard, URMACH_FUTEX_WAKE | URMACH_FUTEX_PRIVATE, 1, 0,
			   NULL);
}

static long
ms_since(const struct timespec *t0)
{
	struct timespec	t;

	if (getclock(TIMEOFDAY, &t) != 0)
		return -1;
	return (long)(t.tv_sec - t0->tv_sec) * 1000
	       + (t.tv_nsec - t0->tv_nsec) / 1000000;
}

/* Question `number', who has `of', sent.  The answer may be there before this is
 * back. */
static kern_return_t
ask(unsigned int number, uint32_t of)
{
	uint8_t	f[FRAME];

	memset(f, 0, sizeof f);
	memset(f + TO, 0xFF, 6);
	memcpy(f + BY, net.mac, 6);
	put16(f + TYPE, TYPE_ARP);
	put16(f + HTYPE, 1);
	put16(f + PTYPE, TYPE_IPV4);
	f[HLEN] = 6;
	f[PLEN] = 4;
	put16(f + OPER, OPER_REQUEST);
	memcpy(f + SHA, net.mac, 6);
	put32(f + SPA, FROM + number);
	put32(f + TPA, of);
	questions[number].of = of;
	questions[number].heard = 0;
	return virtio_net_send(&net, f, sizeof f, SEND_MS);
}

/* Slept for, `ms' at the most: whether it was answered. */
static int
answered(unsigned int number, unsigned int ms)
{
	struct question	*q = &questions[number];
	struct timespec	t0;
	long		gone = 0;

	(void)getclock(TIMEOFDAY, &t0);
	while (!__atomic_load_n(&q->heard, __ATOMIC_ACQUIRE)) {
		if (gone < 0 || gone >= (long)ms ||
		    urmach_futex(&q->heard, URMACH_FUTEX_WAIT
				 | URMACH_FUTEX_PRIVATE, 0,
				 ms - (unsigned int)gone, NULL)
		    == KERN_OPERATION_TIMED_OUT)
			break;
		gone = ms_since(&t0);
	}
	return (int)__atomic_load_n(&q->heard, __ATOMIC_ACQUIRE);
}

/* ---- the questions, each 1 where it went as it should and 0, WRONG, with a line ---- */

static int
agreed(struct driver *d, const struct probed_card *card)
{
	const uint64_t	all = VIRTIO_F_VERSION_1 | F_MAC | F_STATUS;
	uint64_t	got = net.v.features;
	int		platform = (got & VIRTIO_F_ACCESS_PLATFORM) != 0;
	int		up = virtio_net_link(&net);
	int		ok = (got & all) == all && platform == card->platform && up
			     && d->irq_message;

	/* The sizes, the interrupts and that they are enabled were read back as they
	 * were written, or it would not have opened. */
	driver_log(d, "%sagreed on 0x%llx, its address and its link's state among "
		   "them, and to go by %s addresses; its link is %s, and queues of %u "
		   "and %u entries ring by %s (#978)", ok ? "" : "WRONG -- ",
		   (unsigned long long)got, platform ? "the platform's" : "physical",
		   up ? "up" : "down", net.received.q.size, net.sent.q.size,
		   d->irq_message ? "a message" : "its line");
	return ok;
}

static int
gateway(struct driver *d)
{
	struct timespec	t0;
	const uint8_t	*m = questions[0].mac;
	kern_return_t	kr;
	int		ok;

	(void)getclock(TIMEOFDAY, &t0);
	kr = ask(0, GATEWAY);
	ok = kr == KERN_SUCCESS && answered(0, ANSWER_MS);
	driver_log(d, "%sasked who has 10.0.2.2 (0x%x): %02x:%02x:%02x:%02x:%02x:"
		   "%02x, heard by its interrupt after %ld ms (#978)",
		   ok ? "" : "WRONG -- nobody answered, ", kr, m[0], m[1], m[2],
		   m[3], m[4], m[5], ms_since(&t0));
	return ok;
}

/* And that an answer is one to the question: here there is none to be had. */
static int
nobody(struct driver *d)
{
	kern_return_t	kr = ask(1, NOBODY);
	int		was = answered(1, SILENCE_MS);
	int		ok = kr == KERN_SUCCESS && !was;

	driver_log(d, "%sasked who has 10.0.2.77, whom nobody is (0x%x): %s for %u ms "
		   "(#978)", ok ? "" : "WRONG -- ", kr, was ? "an answer"
		   : "silence", SILENCE_MS);
	return ok;
}

struct asker {
	unsigned int	me;
	unsigned int	answered;
	kern_return_t	kr;		/* the first that was not sent */
};

static void *
asks(void *arg)
{
	struct asker	*a = arg;
	unsigned int	first = 2 + a->me * ROUNDS, i;
	struct timespec	t0;
	kern_return_t	kr;
	long		gone;

	for (i = 0; i < ROUNDS; i++) {
		kr = ask(first + i, GATEWAY);
		if (kr != KERN_SUCCESS && a->kr == KERN_SUCCESS)
			a->kr = kr;
	}
	/* One time for them all, or a card that lost many would be waited for for
	 * minutes. */
	(void)getclock(TIMEOFDAY, &t0);
	for (i = 0; i < ROUNDS; i++) {
		gone = ms_since(&t0);
		a->answered += answered(first + i, gone < 0 || gone > ANSWER_MS ? 0
					: ANSWER_MS - (unsigned int)gone);
	}
	return NULL;
}

static int
many(struct driver *d)
{
	struct asker	a[THREADS];
	pthread_t	t[THREADS];
	struct timespec	t0;
	unsigned int	i, n, heard_of = 0;
	kern_return_t	kr = KERN_SUCCESS;
	long		ms;
	int		ok;

	memset(a, 0, sizeof a);
	(void)getclock(TIMEOFDAY, &t0);
	for (n = 0; n < THREADS; n++) {
		a[n].me = n;
		if (pthread_create(&t[n], NULL, asks, &a[n]) != 0)
			break;
	}
	for (i = 0; i < n; i++) {
		(void)pthread_join(t[i], NULL);
		heard_of += a[i].answered;
		if (kr == KERN_SUCCESS)
			kr = a[i].kr;
	}
	ms = ms_since(&t0);
	ok = n == THREADS && kr == KERN_SUCCESS && heard_of == THREADS * ROUNDS
	     && net.amiss == 0 && net.sends.count.at_deadline == 0;
	driver_log(d, "%s%u threads asked %u times, by %u places for what is sent and "
		   "%u for what is received: 0x%x, and %u answers in %ld ms; %u "
		   "frames came, %u of them amiss, and %u sends waited out their "
		   "time (#978)", ok ? "" : "WRONG -- ", n, THREADS * ROUNDS,
		   net.sent.q.size, net.received.q.size, kr, heard_of, ms, net.frames,
		   net.amiss, net.sends.count.at_deadline);
	return ok;
}

/* What the kernel refused of its DMA since `before'. */
static int
kept_to(struct driver *d, const struct driver_dma_faults *before)
{
	static const char *const	said[] = {
		[DRIVER_DMA_NOT_CONFINED] = "nothing confines it, to refuse any",
		[DRIVER_DMA_NOT_REFUSED] = "the kernel refused none of it",
		[DRIVER_DMA_REFUSED] = "the kernel refused some of it",
		[DRIVER_DMA_UNKNOWN] = "the kernel lost count of what it refused",
	};
	struct driver_dma_faults	after;
	enum driver_dma_verdict		was;
	int				ok;

	if (driver_dma_faults(d, &after) != KERN_SUCCESS)
		return 0;
	was = driver_dma_verdict(before, &after);
	ok = was == DRIVER_DMA_NOT_CONFINED || was == DRIVER_DMA_NOT_REFUSED;
	driver_log(d, "%sits DMA, buffers at 0x%llx and on: %s (#978)",
		   ok ? "" : "WRONG -- ",
		   (unsigned long long)net.received.memory.device_addr,
		   said[was]);
	return ok;
}

/* ---- the module ---- */

static int
open_net(void *what)
{
	return virtio_net_open(&net, what, heard, NULL);
}

static void
close_net(void *what)
{
	(void)what;
	virtio_net_close(&net);
}

static int
virtio_net_probe_attach(struct driver *d)
{
	const struct probed_opening	opening = { d, d, open_net, close_net };
	const struct probed_card	*card = NULL;
	struct driver_dma_faults	before;
	unsigned int			i;
	int				right, answers, of = 6;

	if (open_net(d) < 0) {
		driver_log(d, "WRONG -- the card was not opened (#978)");
		return -1;
	}
	for (i = 0; i < sizeof cards / sizeof cards[0]; i++)
		if (memcmp(net.mac, cards[i].mac, 6) == 0)
			card = &cards[i];
	if (card == NULL) {
		/* Held, idle, rather than refused: the HAL would start this module
		 * on it again and again. */
		driver_log(d, "a card that is none of the probe's: nothing is sent "
			   "by it");
		return 0;
	}
	virtio_net_close(&net);
	right = probe_gives_back(&opening);
	if (driver_dma_faults(d, &before) != KERN_SUCCESS || open_net(d) < 0) {
		driver_log(d, "WRONG -- the card was not opened again (#978)");
		return -1;
	}
	right += agreed(d, card);
	answers = gateway(d);
	right += answers + nobody(d);
	if (answers)
		right += many(d);
	else
		driver_log(d, "WRONG -- %u questions more were not asked, since nobody "
			   "answers one (#978)", THREADS * ROUNDS);
	right += kept_to(d, &before);

	virtio_net_close(&net);
	if (probe_holds(d) != 0) {
		driver_log(d, "WRONG -- closed, and %u things of its are kept "
			   "(#914)", probe_holds(d));
		right = 0;
	}
	/* And the module stays: refused, the HAL would start it again. */
	driver_log(d, "%d of %d questions of the card passed%s", right, of,
		   right == of ? "" : " -- WRONG");
	return 0;
}

/* A virtio network card: 1040h and what it is, 1, by the modern interface alone, or
 * 1000h, with the legacy one beside it (§4.1.2.1). */
CHORA_DRIVES(CHORA_DRIVES_PCI_ID(0x1af4, 0x1041),
	     CHORA_DRIVES_PCI_ID(0x1af4, 0x1000));

const struct chora_module_ops virtio_net_probe_chora_ops = {
	.name	= "virtio_net_probe",
	.attach	= virtio_net_probe_attach,
};
