/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * flipc_test -- FLIPC v2's rings: the format that two programs share, what orders
 * one side for the other, and that whoever sleeps is woken (#430, #933).
 *
 *  [1] a peer that has only docs/flipc2.md's table of offsets, and not flipc2.h,
 *      writes a descriptor that the library reads and reads one that it wrote, in
 *      a flat channel and in an isolated one;
 *  [2] a header with one field that does not go with the others, or of another
 *      version of the format, is no channel to attach to;
 *  [3] a header that is changed after that changes nothing for a handle: neither
 *      what is in the data region, nor how much is unmapped at the end (#928);
 *  [4] a buffer group's offset is measured whole: one past 4 GiB is in no pool, and
 *      nor are bytes that leave their slot;
 *  [5] a side that moves its index and one that is about to sleep never miss each
 *      other, on either side of the ring.  Two processors have to be at it for
 *      that, so at one it is NOT ASKED;
 *  [6] numbered descriptors, one at a time and in batches, through a ring that is
 *      full now and empty then, with nobody spinning: every one of them, in order,
 *      and both sides had slept;
 *  [7] the same from three producers at once, and at rest nobody is said to sleep,
 *      so that a release makes no trap.  At one processor a producer that spun for
 *      its turn kept the one before it from running, a time slice a descriptor;
 *  [8] flipc2_poll() with a descriptor that comes as it goes to sleep does not
 *      sleep on it.  NOT ASKED at one processor;
 *  [9] every wait has an end: a deadline, a ring that is corrupt, a peer that only
 *      wakes;
 * [10] where there is one processor a wait that is given 4096 looks at the ring
 *      makes none: whoever is to answer waits for that processor;
 * [11] a server whose channel says that it is larger than the memory it gave is
 *      connected to by nobody, libvfs least of all, whose connect this is, and
 *      whoever tried has as much memory and as many ports as before (#928);
 * [12] and the indices come round 2^32, after some minutes of descriptors, and a
 *      handle made about then sees what is there and what fits.
 *
 * Every line ends in "-- WRONG" when the arm fails; the last line counts them.
 */

#include <mach.h>
#include <mach/host_info.h>
#include <mach/ndr.h>
#include <mach/task_info.h>
#include <mach/mach_host.h>
#include <mach/mach_interface.h>
#include <mach/mach_port.h>
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>
#include <mach_init.h>

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/timers.h>

#include <flipc2.h>

#define CHANNEL		65536u
#define RING		16u
#define STUCK_MS	10000u		/* no descriptor in this: never */

static int	asked, passed;

static void	verdict(int n, int ok, const char *fmt, ...)
			__attribute__((format(printf, 3, 4)));
static void	not_asked(int n, const char *fmt, ...)
			__attribute__((format(printf, 2, 3)));

/* One line, one write: the console is everybody's. */
static void
say(int n, const char *before, const char *after, const char *fmt, va_list ap)
{
	static char	line[512];

	(void)vsnprintf(line, sizeof line, fmt, ap);
	printf("flipc_test: [%d] %s%s%s\n", n, before, line, after);
}

static void
verdict(int n, int ok, const char *fmt, ...)
{
	va_list	ap;

	asked++;
	passed += ok != 0;
	va_start(ap, fmt);
	say(n, "", ok ? "" : " -- WRONG", fmt, ap);
	va_end(ap);
}

static void
not_asked(int n, const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	say(n, "NOT ASKED -- ", "", fmt, ap);
	va_end(ap);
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

static void
nap(unsigned int ms)
{
	(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, ms);
}

static unsigned int
processors(void)
{
	struct host_basic_info	hi;
	mach_msg_type_number_t	c = HOST_BASIC_INFO_COUNT;

	if (host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&hi, &c)
	    != KERN_SUCCESS)
		return 1;
	return hi.avail_cpus > 0 ? (unsigned int)hi.avail_cpus : 1;
}

/* A channel, and a second handle on it for the other side; 0 when there is none. */
static int
pair(uint32_t flags, flipc2_channel_t *mine, flipc2_channel_t *theirs)
{
	*mine = *theirs = NULL;
	return flipc2_channel_create_ex(CHANNEL, RING, flags, mine)
	       == FLIPC2_SUCCESS &&
	       flipc2_channel_attach((vm_address_t)(*mine)->hdr, theirs)
	       == FLIPC2_SUCCESS;
}

static void
pair_end(flipc2_channel_t mine, flipc2_channel_t theirs)
{
	if (theirs)
		(void)flipc2_channel_detach(theirs);
	if (mine)
		(void)flipc2_channel_destroy(mine);
}

/* ---- [1] ---- */

/* The table of docs/flipc2.md, "The format", written out again: the two have to
 * agree, and flipc2.h with both. */
static const struct places {
	const char	*name;
	uint32_t	flags, prod, cons, ring;
} places[] = {
	{ "flat",	FLIPC2_CREATE_FLAT,	64,	256,	384 },
	{ "isolated",	FLIPC2_CREATE_ISOLATED,	4096,	8192,	12288 },
};
#define AT32(base, at)	(*(volatile uint32_t *)((volatile uint8_t *)(base) + (at)))
#define AT64(base, at)	(*(volatile uint64_t *)((volatile uint8_t *)(base) + (at)))

static int
by_the_numbers(const struct places *p)
{
	const uint32_t		header[10] = {
		0x464C5032, 2, CHANNEL, p->ring, RING, RING - 1,
		p->ring + RING * 64, CHANNEL - p->ring - RING * 64, 64,
		p->flags == FLIPC2_CREATE_ISOLATED
	};
	flipc2_channel_t	ch = NULL;
	struct flipc2_desc	*d;
	volatile uint8_t	*b, *slot;
	unsigned int		i;
	int			ok = 1;

	if (flipc2_channel_create_ex(CHANNEL, RING, p->flags, &ch)
	    != FLIPC2_SUCCESS)
		return 0;
	b = (volatile uint8_t *)ch->hdr;
	for (i = 0; i < 10; i++)
		ok &= AT32(b, 4 * i) == header[i];
	ok &= AT32(b, p->cons + 68) == 1;	/* woken by any descriptor */

	/* Written by the numbers, read by the library. */
	slot = b + p->ring;
	AT32(slot, 0) = 0x11223344;
	AT32(slot, 4) = 0;
	AT64(slot, 8) = 0x0102030405060708ull;
	AT64(slot, 16) = 0x1111111100000001ull;
	AT64(slot, 24) = 0x2222222200000002ull;
	for (i = 0; i < 3; i++)
		AT64(slot, 32 + 8 * i) = 0x3333333300000000ull + i;
	AT32(slot, 56) = 0x55667788;
	__atomic_store_n(&AT32(b, p->prod), 1, __ATOMIC_RELEASE);
	d = flipc2_consume_peek(ch);
	ok &= d != NULL && d->opcode == 0x11223344 &&
	      d->cookie == 0x0102030405060708ull &&
	      d->data_offset == 0x1111111100000001ull &&
	      d->data_length == 0x2222222200000002ull &&
	      d->param[0] == 0x3333333300000000ull &&
	      d->param[2] == 0x3333333300000002ull && d->status == 0x55667788;
	if (d != NULL)
		flipc2_consume_release(ch);
	ok &= AT32(b, p->cons) == 1;

	/* And the other way round. */
	d = flipc2_produce_reserve(ch);
	if (d != NULL) {
		d->opcode = 0x99aabbcc;
		d->cookie = 0x8877665544332211ull;
		d->param[1] = 0x4444444400000001ull;
		d->status = 0xddeeff00;
		flipc2_produce_commit(ch);
	}
	slot += 64;
	ok &= d != NULL && AT32(b, p->prod) == 2 && AT32(slot, 0) == 0x99aabbcc &&
	      AT64(slot, 8) == 0x8877665544332211ull &&
	      AT64(slot, 40) == 0x4444444400000001ull &&
	      AT32(slot, 56) == 0xddeeff00;
	(void)flipc2_channel_destroy(ch);
	return ok;
}

static void
arm_format(void)
{
	int	flat = by_the_numbers(&places[0]);
	int	isolated = by_the_numbers(&places[1]);

	verdict(1, flat && isolated, "a peer with the table of offsets alone and the "
		"library read what the other wrote: %s in a flat channel, %s in an "
		"isolated one (#430)", flat ? "right" : "not",
		isolated ? "right" : "not");
}

/* ---- [2] ---- */

static void
arm_refused(void)
{
	/* One word of the header each, by its place in it. */
	static const struct {
		uint32_t	word, value;
	} lies[] = {
		{ 0, 0 },			/* magic */
		{ 1, 1 }, { 1, 3 },		/* version */
		{ 2, 2048 }, { 2, CHANNEL + 4096 }, { 2, 0xffffffff },
		{ 3, 256 }, { 3, 448 },		/* ring_offset */
		{ 4, 0 }, { 4, 8 }, { 4, 17 }, { 4, 32 }, { 4, 0x80000000 },
		{ 5, 14 }, { 5, 0xffffffff },	/* ring_mask */
		{ 6, 384 }, { 6, 0xffffffc0 },	/* data_offset */
		{ 7, 0 }, { 7, CHANNEL }, { 7, 0xffffffff },
		{ 8, 32 }, { 8, 128 },		/* desc_size */
		{ 9, 1 }, { 9, 2 },		/* layout_flags */
	};
	const unsigned int	n = sizeof lies / sizeof lies[0];
	flipc2_channel_t	ch, peer;
	volatile uint32_t	*w;
	uint32_t		was;
	unsigned int		i, taken = 0, first = n;
	int			good;

	if (flipc2_channel_create_ex(CHANNEL, RING, FLIPC2_CREATE_FLAT, &ch)
	    != FLIPC2_SUCCESS) {
		verdict(2, 0, "no channel to ask it of");
		return;
	}
	w = (volatile uint32_t *)ch->hdr;
	for (i = 0; i < n; i++) {
		was = w[lies[i].word];
		w[lies[i].word] = lies[i].value;
		peer = NULL;
		if (flipc2_channel_attach_remote((vm_address_t)ch->hdr, CHANNEL,
						 &peer) == FLIPC2_SUCCESS) {
			if (taken++ == 0)
				first = i;
			peer->mapped_size = 0;	/* the channel stays mapped */
			(void)flipc2_channel_detach(peer);
		}
		w[lies[i].word] = was;
	}
	peer = NULL;
	good = flipc2_channel_attach((vm_address_t)ch->hdr, &peer)
	       == FLIPC2_SUCCESS;
	if (taken == 0)
		verdict(2, good, "%u headers, each with one field that does not go "
			"with the others, attached to by nobody, and the one they "
			"were made from %s (#430, #928)", n,
			good ? "is a channel still" : "refused as well");
	else
		verdict(2, 0, "%u of %u headers that cannot be were attached to, the "
			"first with 0x%x in word %u (#430, #928)", taken, n,
			lies[first].value, lies[first].word);
	pair_end(ch, peer);
}

/* ---- [3] ---- */

static void
arm_header_changed(void)
{
	flipc2_channel_t	ch;
	vm_address_t		area = 0, next;
	vm_offset_t		copy = 0;
	mach_msg_type_number_t	got = 0;
	uint32_t		data;
	int			bound, neighbour, kept;

	/* A page with room for the channel before it, and nowhere sooner. */
	if (vm_allocate(mach_task_self(), &area, CHANNEL + 4096, TRUE)
	    == KERN_SUCCESS) {
		*(volatile uint32_t *)(area + CHANNEL) = 0x600dda7a;
		(void)vm_deallocate(mach_task_self(), area, CHANNEL);
	}
	if (flipc2_channel_create_ex(CHANNEL, RING, FLIPC2_CREATE_FLAT, &ch)
	    != FLIPC2_SUCCESS) {
		verdict(3, 0, "no channel to ask it of");
		return;
	}
	data = ch->hdr->data_size;
	next = area + CHANNEL;
	neighbour = area != 0 && next == (vm_address_t)ch->hdr + CHANNEL;

	/* What a peer can do to a flat channel's at any time. */
	ch->hdr->channel_size = CHANNEL + 4096;
	ch->hdr->data_size = 0xffffffff;

	bound = flipc2_data_ptr_safe(ch, data - 1, 1) != NULL &&
		flipc2_data_ptr_safe(ch, data, 1) == NULL &&
		flipc2_data_ptr_safe(ch, 0, (uint64_t)data + 1) == NULL;
	(void)flipc2_channel_destroy(ch);
	/* Read by the kernel, which can say that there is nothing there. */
	kept = neighbour &&
	       vm_read(mach_task_self(), next, 4096, &copy, &got) == KERN_SUCCESS &&
	       got == 4096 && *(volatile uint32_t *)copy == 0x600dda7a;
	verdict(3, bound && kept, "a header changed once the channel "
		"was made: the data region ends where it %s, and the page after the "
		"channel %s (#430, #928)", bound ? "did" : "was made to",
		!neighbour ? "could not be had, to be looked at" : kept ?
		"is there once it is destroyed" : "was unmapped with it");
	if (copy != 0)
		(void)vm_deallocate(mach_task_self(), copy, got);
	if (area != 0)
		(void)vm_deallocate(mach_task_self(), next, 4096);
}

/* ---- [4] ---- */

static void
arm_pool(void)
{
	flipc2_bufgroup_t	bg;
	uint64_t		at, got[80];
	unsigned int		n = 0, i, j, twice = 0, freed = 0;
	int			in, out, refused;

	if (flipc2_bufgroup_create(MACH_PORT_NULL, 4096, 100, &bg)
	    != FLIPC2_SUCCESS) {
		verdict(4, 0, "no pool to ask it of");
		return;
	}
	/* 39 slots of 100 bytes, one every 104. */
	in = flipc2_bufgroup_data_safe(bg, 0, 100) == bg->data &&
	     flipc2_bufgroup_data_safe(bg, 104 + 40, 60) == bg->data + 144 &&
	     flipc2_bufgroup_data_safe(bg, 38 * 104, 100) == bg->data + 38 * 104;
	out = flipc2_bufgroup_data_safe(bg, (1ull << 32) + 8, 8) != NULL;
	out += flipc2_bufgroup_data_safe(bg, 1ull << 63, 1) != NULL;
	out += flipc2_bufgroup_data_safe(bg, 39 * 104, 1) != NULL;
	out += flipc2_bufgroup_data_safe(bg, 104 + 40, 61) != NULL;
	out += flipc2_bufgroup_data_safe(bg, 102, 1) != NULL;
	out += flipc2_bufgroup_data_safe(bg, 0, 101) != NULL;
	out += flipc2_bufgroup_data_safe(bg, 8, ~0ull) != NULL;
	refused = flipc2_bufgroup_free(bg, 1ull << 32) != FLIPC2_SUCCESS &&
		  flipc2_bufgroup_free(bg, 104 + 8) != FLIPC2_SUCCESS &&
		  flipc2_bufgroup_free(bg, 39 * 104) != FLIPC2_SUCCESS;

	/* And the list is whole after those: each slot once, and none more. */
	while (n < 80 && (at = flipc2_bufgroup_alloc(bg)) != (uint64_t)-1)
		got[n++] = at;
	for (i = 0; i < n; i++)
		for (j = 0; j < i; j++)
			twice += got[i] == got[j];
	for (i = 0; i < n; i++)
		freed += flipc2_bufgroup_free(bg, got[i]) == FLIPC2_SUCCESS;
	verdict(4, in && out == 0 && refused && n == 39 && twice == 0 && freed == n,
		"a pool of 39 slots of 100 bytes: %s, %d of 7 places outside a slot "
		"taken for one, 4 GiB and 8 bytes the first, 3 that begin none %s, "
		"and %u slots given, %u of them twice (#430)",
		in ? "what is in a slot is found" : "what is in a slot is refused",
		out, refused ? "not freed" : "freed", n, twice);
	(void)flipc2_bufgroup_destroy(bg);
}

/* ---- [5] ---- */

#define LITMUS_MS	1000
#define LITMUS_LEAST	50000u		/* rounds that say something */
#define LITMUS_AHEAD	1500u		/* cycles, for the other to have heard */
#define LITMUS_SWEEP	128u		/* one side before the other, and after */

static struct {
	flipc2_channel_t	ch;
	int			commits;	/* the producer moves, or the consumer */
	const volatile uint32_t	*looked_at;	/* whether the other side sleeps */
	volatile uint64_t	at;		/* when, by the processor's counter */
	volatile uint32_t	round, done;
	volatile int		stop;
} lit;

/* Until the counter says `at', or it is no clock that the two sides share. */
static void
until(uint64_t at)
{
	uint32_t	low, high, n;

	for (n = 0; n < 10000; n++) {
		__asm__ __volatile__("rdtsc" : "=a" (low), "=d" (high));
		if (((uint64_t)high << 32 | low) >= at)
			return;
	}
}

static uint64_t
counter(void)
{
	uint32_t	low, high;

	__asm__ __volatile__("rdtsc" : "=a" (low), "=d" (high));
	return (uint64_t)high << 32 | low;
}

/* The side that moves, with the function that every program calls.  It has the
 * word that it is to look at in its cache, as one that looks at each descriptor
 * and finds nobody asleep. */
static void *
moves(void *arg)
{
	uint32_t	i;

	(void)arg;
	for (i = 1;; i++) {
		while (__atomic_load_n(&lit.round, __ATOMIC_ACQUIRE) != i)
			if (lit.stop)
				return NULL;
		(void)*lit.looked_at;
		until(lit.at);
		if (lit.commits)
			flipc2_produce_commit(lit.ch);
		else
			flipc2_consume_release(lit.ch);
		__atomic_store_n(&lit.done, i, __ATOMIC_SEQ_CST);
	}
}

/*
 * Rounds, and in *missed those where neither saw the other: the side that is about
 * to sleep found the index where it was, and nobody was woken.  A store stays out of
 * the other's sight for some tens of cycles, so the two are told a time and not only
 * that it is time: told by a word alone, the one that writes it was always first, and
 * on an i7-7700HQ none of two million rounds missed with the order taken out.
 */
static uint32_t
litmus(int commits, uint32_t *missed)
{
	flipc2_channel_t	ch;
	pthread_t		t;
	struct timespec		t0;
	volatile uint32_t	*index, *sleepers, *wakeups;
	uint32_t		i, was, woken, seen;
	uint64_t		at;

	*missed = 0;
	if (!pair(FLIPC2_CREATE_FLAT, &ch, &lit.ch))
		return 0;
	lit.commits = commits;
	lit.round = lit.done = 0;
	lit.stop = 0;
	index = commits ? &ch->prod->tail : &ch->cons->head;
	sleepers = commits ? &ch->cons->sleepers : &ch->prod->sleepers;
	wakeups = commits ? &ch->prod->wakeups : &ch->cons->wakeups;
	lit.looked_at = sleepers;
	if (pthread_create(&t, NULL, moves, NULL) != 0) {
		pair_end(ch, lit.ch);
		return 0;
	}
	(void)getclock(TIMEOFDAY, &t0);
	for (i = 1;; i++) {
		was = *index;
		woken = *wakeups;
		at = counter() + LITMUS_AHEAD;
		lit.at = at;
		__atomic_store_n(&lit.round, i, __ATOMIC_RELEASE);
		until(at - LITMUS_SWEEP / 2 + i * 7 % LITMUS_SWEEP);
		seen = flipc2_about_to_sleep(sleepers, index);
		while (__atomic_load_n(&lit.done, __ATOMIC_ACQUIRE) != i)
			;
		*missed += seen == was && *wakeups == woken;
		flipc2_awake(sleepers);
		if (i % 1024 == 0 && ms_since(&t0) >= LITMUS_MS)
			break;
	}
	lit.stop = 1;
	(void)pthread_join(t, NULL);
	pair_end(ch, lit.ch);
	return i;
}

static void
arm_handshake(unsigned int cpus)
{
	uint32_t	commit, release, m0 = 0, m1 = 0;

	if (cpus < 2) {
		not_asked(5, "one processor sees its own stores in order, and two "
			  "have to be at it (#933)");
		return;
	}
	commit = litmus(1, &m0);
	release = litmus(0, &m1);
	if (m0 == 0 && m1 == 0 &&
	    (commit < LITMUS_LEAST || release < LITMUS_LEAST)) {
		not_asked(5, "%u and %u rounds in %d ms each: the two threads were "
			  "not at it together (#933)", commit, release, LITMUS_MS);
		return;
	}
	verdict(5, m0 == 0 && m1 == 0, "a side that moves its index beside one that "
		"is about to sleep: neither saw the other in %u of %u rounds of a "
		"commit, and in %u of %u of a release (#299, #933)", m0, commit, m1,
		release);
}

/* ---- [6] ---- */

#define NUMBERED	100000u
#define REST_EVERY	2000u		/* so that the ring fills, or empties */
#define BATCH		7u		/* descriptors at a time, up to these */

static void
number(struct flipc2_desc *d, uint32_t i)
{
	d->opcode = i;
	d->cookie = ~(uint64_t)i;
	d->param[0] = (uint64_t)i << 32 | i;
	d->param[2] = i * 0x9e3779b97f4a7c15ull;
}

static int
numbered(const struct flipc2_desc *d, uint32_t i)
{
	return d->opcode == i && d->cookie == ~(uint64_t)i &&
	       d->param[0] == ((uint64_t)i << 32 | i) &&
	       d->param[2] == i * 0x9e3779b97f4a7c15ull;
}

static void *
gives(void *arg)
{
	flipc2_channel_t	ch = arg;
	struct flipc2_desc	*d;
	uint32_t		i, n;

	for (i = 0; i < NUMBERED; i += n) {
		if (i % REST_EVERY < BATCH)
			nap(1);
		d = flipc2_produce_wait(ch, 0);
		/* One, or a batch of up to BATCH, as many as there is room for. */
		for (n = 0; d != NULL && n < 1 + i % BATCH && i + n < NUMBERED;
		     d = flipc2_produce_reserve_at(ch, n))
			number(d, i + n++);
		if (n == 0)
			break;
		flipc2_produce_commit_n(ch, n);
	}
	return NULL;
}

static void
arm_numbered(void)
{
	flipc2_channel_t	ch, theirs;
	flipc2_return_t		why = FLIPC2_SUCCESS;
	struct flipc2_desc	*d;
	struct timespec		t0;
	pthread_t		t;
	uint32_t		i, k, n, amiss = 0, slept_c, slept_p;

	if (!pair(FLIPC2_CREATE_FLAT, &ch, &theirs) ||
	    pthread_create(&t, NULL, gives, theirs) != 0) {
		verdict(6, 0, "no channel and no thread to ask it with");
		return;
	}
	(void)getclock(TIMEOFDAY, &t0);
	for (i = 0; i < NUMBERED; i += n) {
		if (i % REST_EVERY >= REST_EVERY - BATCH)
			nap(1);
		while ((why = flipc2_consume_wait_timed(ch, 0, STUCK_MS, &d))
		       == FLIPC2_ERR_TIMEOUT && ms_since(&t0) < (long)STUCK_MS)
			;
		if (why != FLIPC2_SUCCESS)
			break;
		n = flipc2_available(ch);
		n = n < BATCH ? n : BATCH;
		for (k = 0; k < n; k++) {
			d = flipc2_consume_peek_at(ch, k);
			amiss += d == NULL || !numbered(d, i + k);
		}
		flipc2_consume_release_n(ch, n);
		if (i % 1024 < BATCH)
			(void)getclock(TIMEOFDAY, &t0);
	}
	slept_c = ch->prod->wakeups;
	slept_p = ch->cons->wakeups;
	verdict(6, i == NUMBERED && amiss == 0 && slept_c > 0 && slept_p > 0,
		"%u of %u descriptors through a ring of %u, one to %u at a time, with "
		"nobody spinning, %u of them not the next; the consumer was woken %u "
		"times and the producer %u (%d) (#430)", i, NUMBERED, RING, BATCH,
		amiss, slept_c, slept_p, why);
	if (i < NUMBERED)
		return;		/* the thread is stuck in it: left with it */
	(void)pthread_join(t, NULL);
	pair_end(ch, theirs);
}

/* ---- [7] ---- */

#define PRODUCERS	3u
#define EACH		20000u
#define MANY_MS		60000

struct giver {
	flipc2_channel_t	ch;
	uint32_t		me;
};

static void *
gives_beside_others(void *arg)
{
	struct giver		*g = arg;
	struct flipc2_desc	*d;
	uint32_t		i, slot;

	for (i = 0; i < EACH; i++) {
		d = flipc2_produce_wait_mpsc(g->ch, 0, &slot);
		number(d, i);
		d->status = g->me;
		flipc2_produce_commit_mpsc(g->ch, slot);
	}
	return NULL;
}

static void
arm_many(void)
{
	static struct giver	g[PRODUCERS];
	flipc2_channel_t	ch, theirs;
	flipc2_return_t		why = FLIPC2_SUCCESS;
	struct flipc2_desc	*d;
	struct timespec		t0;
	pthread_t		t[PRODUCERS];
	uint32_t		next[PRODUCERS] = { 0 }, i, k, amiss = 0, said, woken;
	long			ms = 0;

	if (!pair(FLIPC2_CREATE_FLAT | FLIPC2_CREATE_MPSC, &ch, &theirs)) {
		verdict(7, 0, "no channel to ask it of");
		return;
	}
	(void)getclock(TIMEOFDAY, &t0);
	for (k = 0; k < PRODUCERS; k++) {
		g[k].ch = theirs;
		g[k].me = k;
		if (pthread_create(&t[k], NULL, gives_beside_others, &g[k]) != 0) {
			verdict(7, 0, "no thread to ask it with");
			return;
		}
	}
	for (i = 0; i < PRODUCERS * EACH; i++) {
		/* They came one a second where a producer spun, so that each was
		 * waited for more than once, and the time looked at. */
		do
			why = flipc2_consume_wait_timed(ch, 0, 300, &d);
		while (why == FLIPC2_ERR_TIMEOUT && ms_since(&t0) < MANY_MS);
		if (why != FLIPC2_SUCCESS || (i % 256 == 0 &&
					      ms_since(&t0) >= MANY_MS))
			break;
		k = d->status;
		amiss += k >= PRODUCERS || !numbered(d, next[k]++);
		flipc2_consume_release(ch);
	}
	ms = ms_since(&t0);
	if (i < PRODUCERS * EACH) {
		verdict(7, 0, "%u of %u descriptors of %u producers at once in %ld ms "
			"(%d): the threads that give them are kept from it (#430)", i,
			PRODUCERS * EACH, PRODUCERS, ms, why);
		return;		/* left with the threads that are in it */
	}
	for (k = 0; k < PRODUCERS; k++)
		(void)pthread_join(t[k], NULL);

	/* At rest: a descriptor given and let go of wakes nobody. */
	said = ch->prod->sleepers + ch->prod->in_line + ch->cons->sleepers;
	woken = ch->cons->wakeups;
	(void)flipc2_produce_wait_mpsc(theirs, 0, &k);
	flipc2_produce_commit_mpsc(theirs, k);
	if (flipc2_consume_peek(ch) != NULL)
		flipc2_consume_release(ch);
	woken = ch->cons->wakeups - woken;
	verdict(7, amiss == 0 && said == 0 && woken == 0,
		"%u descriptors of %u producers at once in %ld ms, %u of them not "
		"their producer's next; at rest %u are said to sleep, and a release "
		"woke %s (#126, #430)", i, PRODUCERS, ms, amiss, said,
		woken ? "nobody, by a trap" : "nobody and made no trap");
	pair_end(ch, theirs);
}

/* ---- [8] ---- */

#define POLLED		8u
#define POLL_MS		500u
#define POLL_FOR_MS	2000

static struct {
	flipc2_channel_t	theirs[POLLED];
	volatile uint32_t	round;
	volatile int		stop;
} polled;

static void *
gives_to_a_poll(void *arg)
{
	uint32_t	i, n;

	(void)arg;
	for (i = 1;; i++) {
		while (__atomic_load_n(&polled.round, __ATOMIC_ACQUIRE) != i)
			if (polled.stop)
				return NULL;
		for (n = i * 37 % 1024; n > 0; n--)	/* before it sleeps, or as */
			__asm__ __volatile__("");
		(void)flipc2_produce_reserve(polled.theirs[i % POLLED]);
		flipc2_produce_commit(polled.theirs[i % POLLED]);
	}
}

static void
arm_poll(unsigned int cpus)
{
	flipc2_channel_t	ch[POLLED];
	flipc2_event_t		ev;
	flipc2_pollset_t	ps;
	struct timespec		t0, t1;
	pthread_t		t;
	uint32_t		i, k, late = 0;
	int			n = 1, ok;

	if (cpus < 2) {
		not_asked(8, "at one processor nothing comes between a look and a "
			  "sleep but by chance (#430)");
		return;
	}
	ok = flipc2_pollset_create(&ps) == FLIPC2_SUCCESS;
	for (k = 0; k < POLLED && ok; k++)
		ok = pair(FLIPC2_CREATE_FLAT, &ch[k], &polled.theirs[k]) &&
		     flipc2_pollset_add(ps, ch[k]) == FLIPC2_SUCCESS;
	if (!ok || pthread_create(&t, NULL, gives_to_a_poll, NULL) != 0) {
		verdict(8, 0, "no channels and no thread to ask it with");
		return;
	}
	(void)getclock(TIMEOFDAY, &t0);
	for (i = 1; late < 3; i++) {
		(void)getclock(TIMEOFDAY, &t1);
		__atomic_store_n(&polled.round, i, __ATOMIC_RELEASE);
		/* It may be back early with nothing, by the wake of the one before,
		 * and says so: then it is asked again. */
		do
			n = flipc2_poll(ps, &ev, 1, POLL_MS);
		while (n == 0 && ms_since(&t1) < (long)POLL_MS);
		late += ms_since(&t1) >= (long)POLL_MS - 100;
		if (n != 1)
			break;		/* not even when its time was up */
		(void)flipc2_consume_peek(ev.channel);
		flipc2_consume_release(ev.channel);
		if (i % 256 == 0 && ms_since(&t0) >= POLL_FOR_MS)
			break;
	}
	polled.stop = 1;
	(void)pthread_join(t, NULL);
	verdict(8, late == 0 && n == 1, "%u descriptors, each given to one of %u "
		"channels as they are waited for together: %u found only when the "
		"wait's %u ms were up%s (#430)", i, POLLED, late, POLL_MS,
		n == 1 ? "" : ", and the last not even then");
	flipc2_pollset_destroy(ps);
	for (k = 0; k < POLLED; k++)
		pair_end(ch[k], polled.theirs[k]);
}

/* ---- [9] ---- */

static volatile int	woken_enough;

static void *
only_wakes(void *arg)
{
	flipc2_channel_t	ch = arg;

	while (!woken_enough) {
		(void)FLIPC2_FUTEX_WAKE(&ch->prod->tail, 1);
		nap(1);
	}
	return NULL;
}

static void
arm_ends(void)
{
	flipc2_channel_t	ch, theirs;
	struct flipc2_desc	*d;
	struct timespec		t0;
	pthread_t		t;
	flipc2_return_t		at_once, later, corrupt;
	long			ms;
	int			none, full, woken;

	if (!pair(FLIPC2_CREATE_FLAT, &ch, &theirs)) {
		verdict(9, 0, "no channel to ask it of");
		return;
	}
	at_once = flipc2_consume_wait_timed(ch, 0, 0, &d);
	(void)getclock(TIMEOFDAY, &t0);
	later = flipc2_consume_wait_timed(ch, 0, 50, &d);
	ms = ms_since(&t0);

	/* A tail that the ring cannot have, for the consumer; and then a head past
	 * the tail, for the producer. */
	theirs->prod->tail = 40;
	corrupt = flipc2_consume_wait_timed(ch, 0, STUCK_MS, &d);
	none = flipc2_consume_wait(ch, 0) == NULL;
	theirs->prod->tail = 0;
	ch->cons->head = 5;
	theirs->cached_cons_head = 0u - RING;	/* so that it looks */
	full = flipc2_produce_reserve(theirs) == NULL &&
	       flipc2_produce_wait(theirs, 0) == NULL;
	ch->cons->head = 0;

	woken = pthread_create(&t, NULL, only_wakes, theirs) == 0;
	if (woken) {
		woken = flipc2_consume_wait(ch, 0) == NULL;
		woken_enough = 1;
		(void)pthread_join(t, NULL);
	}
	verdict(9, at_once == FLIPC2_ERR_TIMEOUT && later == FLIPC2_ERR_TIMEOUT &&
		ms >= 49 && corrupt == FLIPC2_ERR_RING_CORRUPT && none && full &&
		woken, "waits that end with nothing: without sleeping %d, after 50 ms "
		"%d in %ld ms, a tail past the ring %d, a head past the tail %s, and "
		"a peer that only wakes %s (#123, #430)", at_once, later, ms, corrupt,
		full ? "refused" : "taken", woken ? "given up on" : "waited for");
	pair_end(ch, theirs);
}

/* ---- [10] ---- */

#define EMPTIES		20
#define TRIPS		50
#define TRIP_ROUNDS	20

static struct {
	flipc2_channel_t	mine[2], theirs[2];	/* there and back */
} trip;

static void *
answers(void *arg)
{
	int	i;

	(void)arg;
	for (i = 0; i < TRIPS * TRIP_ROUNDS * 2; i++) {
		if (flipc2_consume_wait(trip.theirs[0], 0) == NULL)
			break;
		flipc2_consume_release(trip.theirs[0]);
		(void)flipc2_produce_reserve(trip.theirs[1]);
		flipc2_produce_commit(trip.theirs[1]);
	}
	return NULL;
}

static void
least(long *of, const struct timespec *t0, int n)
{
	struct timespec	t1;
	long		ns;

	(void)getclock(TIMEOFDAY, &t1);
	ns = ((long)(t1.tv_sec - t0->tv_sec) * 1000000000L +
	      (t1.tv_nsec - t0->tv_nsec)) / n;
	if (*of == 0 || ns < *of)
		*of = ns;
}

/*
 * With looks and without them, the shortest of the rounds, whatever else ran in the
 * others: ns for a wait that does not sleep to say that there is nothing, which is
 * the looks' own time, and ns for a round trip.  The trip judges nothing: whom a wake
 * finds above the waker runs before it has looked once.
 */
static void
arm_looks(unsigned int cpus)
{
	long			empty[2] = { 0, 0 }, trips[2] = { 0, 0 };
	struct timespec		t0;
	struct flipc2_desc	*d;
	flipc2_channel_t	ch;
	pthread_t		t;
	uint32_t		most;
	int			made, r, i, with;

	made = pair(FLIPC2_CREATE_FLAT, &trip.mine[0], &trip.theirs[0]) &&
	       pair(FLIPC2_CREATE_FLAT, &trip.theirs[1], &trip.mine[1]) &&
	       pthread_create(&t, NULL, answers, NULL) == 0;
	if (!made) {
		verdict(10, 0, "no two channels and a thread");
		return;
	}
	ch = trip.mine[1];
	most = ch->most_looks;
	for (r = 0; r < TRIP_ROUNDS * 2; r++) {
		with = r & 1;
		(void)getclock(TIMEOFDAY, &t0);
		for (i = 0; i < EMPTIES; i++)
			(void)flipc2_consume_wait_timed(ch,
				with ? FLIPC2_SPIN_DEFAULT : 0, 0, &d);
		least(&empty[with], &t0, EMPTIES);
		(void)getclock(TIMEOFDAY, &t0);
		for (i = 0; i < TRIPS; i++) {
			(void)flipc2_produce_reserve(trip.mine[0]);
			flipc2_produce_commit(trip.mine[0]);
			(void)flipc2_consume_wait(ch, with ? FLIPC2_SPIN_DEFAULT
							   : 0);
			flipc2_consume_release(ch);
		}
		least(&trips[with], &t0, TRIPS);
	}
	(void)pthread_join(t, NULL);
	pair_end(trip.mine[0], trip.theirs[0]);
	pair_end(trip.theirs[1], trip.mine[1]);
	verdict(10, cpus > 1 ? most >= FLIPC2_SPIN_DEFAULT && empty[1] > empty[0]
			     : most == 0 && empty[1] <= 5 * empty[0] + 1000,
		"at %u processor%s a wait given %u looks makes %u of them at the "
		"most: it says that nothing is there in %ld ns, and one given none "
		"in %ld; a round trip is %ld ns with it and %ld with that one "
		"(#125, #430)", cpus, cpus > 1 ? "s" : "", FLIPC2_SPIN_DEFAULT,
		most < FLIPC2_SPIN_DEFAULT ? most : FLIPC2_SPIN_DEFAULT, empty[1],
		empty[0], trips[1], trips[0]);
}

/* ---- [11] ---- */

/* A connection as flipc2_endpoint.defs has it: what is asked, and what is answered. */
struct connect_ask {
	mach_msg_header_t		head;
	mach_msg_body_t			body;
	mach_msg_port_descriptor_t	token;
	NDR_record_t			ndr;
	uint32_t			channel_size, ring_entries;
};

struct connect_answer {
	mach_msg_header_t		head;
	mach_msg_body_t			body;
	mach_msg_port_descriptor_t	fwd, rev;
	NDR_record_t			ndr;
	uint32_t			size, entries;
};

#define CONNECTS	3

static struct {
	mach_port_t	port;		/* where it is asked */
	mach_port_t	entry[2];	/* and what it answers */
	uint32_t	size;
} server;

static void *
serves(void *arg)
{
	static union {
		struct connect_ask	ask;
		struct connect_answer	answer;
		char			room[256];	/* and the trailer */
	} m;
	mach_msg_port_descriptor_t	d = {
		.disposition = MACH_MSG_TYPE_MOVE_SEND,
		.type = MACH_MSG_PORT_DESCRIPTOR
	};
	mach_port_t	to;
	int		i, id;

	(void)arg;
	for (i = 0; i < CONNECTS; i++) {
		if (mach_msg(&m.ask.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			     sizeof m, server.port, STUCK_MS, MACH_PORT_NULL)
		    != MACH_MSG_SUCCESS)
			break;
		to = m.ask.head.msgh_remote_port;
		id = m.ask.head.msgh_id;
		(void)mach_port_deallocate(mach_task_self(), m.ask.token.name);

		memset(&m, 0, sizeof m);
		m.answer.head.msgh_bits = MACH_MSGH_BITS_COMPLEX |
			MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
		m.answer.head.msgh_size = sizeof m.answer;
		m.answer.head.msgh_remote_port = to;
		m.answer.head.msgh_id = id + 100;
		m.answer.body.msgh_descriptor_count = 2;
		m.answer.fwd = m.answer.rev = d;
		m.answer.fwd.name = server.entry[0];
		m.answer.rev.name = server.entry[1];
		m.answer.ndr = NDR_record;
		m.answer.size = server.size;
		m.answer.entries = RING;
		(void)mach_msg(&m.answer.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
			       sizeof m.answer, 0, MACH_PORT_NULL, STUCK_MS,
			       MACH_PORT_NULL);
	}
	return NULL;
}

/* What this task has: bytes of address space, and names of ports. */
static void
holdings(long *bytes, long *names)
{
	task_basic_info_data_t	ti;
	mach_msg_type_number_t	n = TASK_BASIC_INFO_COUNT, nn = 0, nt = 0;
	mach_port_array_t	name = NULL;
	mach_port_type_array_t	type = NULL;

	*bytes = *names = -1;
	if (mach_port_names(mach_task_self(), &name, &nn, &type, &nt)
	    == KERN_SUCCESS) {
		*names = nn;
		(void)vm_deallocate(mach_task_self(), (vm_address_t)name,
				    nn * sizeof *name);
		(void)vm_deallocate(mach_task_self(), (vm_address_t)type,
				    nt * sizeof *type);
	}
	if (task_info(mach_task_self(), TASK_BASIC_INFO, (task_info_t)&ti, &n)
	    == KERN_SUCCESS)
		*bytes = (long)ti.virtual_size;
}

/* Two channels that say CHANNEL bytes, of which a client is given `given' and told
 * `told': what it is to connect to them, and what it kept of having tried. */
static flipc2_return_t
connected(uint32_t given, uint32_t told, long kept[2])
{
	flipc2_channel_t	ch[2] = { NULL, NULL }, fwd = NULL, rev = NULL;
	flipc2_return_t		r = FLIPC2_ERR_KERNEL;
	long			was[2], is[2];
	int			i;

	holdings(&was[0], &was[1]);
	for (i = 0; i < 2; i++)
		if (flipc2_channel_create_ex(CHANNEL, RING, FLIPC2_CREATE_FLAT,
					     &ch[i]) != FLIPC2_SUCCESS ||
		    flipc2_channel_make_entry(ch[i], given, FLIPC2_ROLE_PRODUCER,
					      &server.entry[i]) != FLIPC2_SUCCESS)
			return r;
	server.size = told;
	r = flipc2_endpoint_connect_port(server.port, 0, 0, &fwd, &rev);
	if (r == FLIPC2_SUCCESS)
		(void)flipc2_endpoint_disconnect(fwd, rev);
	for (i = 0; i < 2; i++)
		(void)flipc2_channel_destroy(ch[i]);
	holdings(&is[0], &is[1]);
	kept[0] = is[0] - was[0];
	kept[1] = is[1] - was[1];
	return r;
}

static void
arm_server(void)
{
	long		kept[CONNECTS][2] = { { 0, 0 } };
	flipc2_return_t	r[CONNECTS];
	pthread_t	t;

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &server.port) != KERN_SUCCESS ||
	    mach_port_insert_right(mach_task_self(), server.port, server.port,
				   MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS ||
	    pthread_create(&t, NULL, serves, NULL) != 0) {
		verdict(11, 0, "no port and no thread to answer on it");
		return;
	}
	/* The honest one first: it makes what this task keeps for good, the port
	 * that its answers come to. */
	r[0] = connected(CHANNEL, CHANNEL, kept[0]);
	r[1] = connected(CHANNEL / 2, CHANNEL / 2, kept[1]);
	r[2] = connected(CHANNEL / 2, CHANNEL, kept[2]);
	(void)pthread_join(t, NULL);
	(void)mach_port_deallocate(mach_task_self(), server.port);
	(void)mach_port_mod_refs(mach_task_self(), server.port,
				 MACH_PORT_RIGHT_RECEIVE, -1);
	verdict(11, r[0] == FLIPC2_SUCCESS && r[1] != FLIPC2_SUCCESS &&
		r[2] != FLIPC2_SUCCESS && !kept[1][0] && !kept[1][1] &&
		!kept[2][0] && !kept[2][1],
		"a server that gives all of its channels is connected to (%d), one "
		"that gives half is %s (%d), and one that gives half and says all "
		"is %s (%d); %ld and %ld bytes, %ld and %ld ports, are kept of the "
		"two (#928)", r[0], r[1] ? "not" : "too", r[1],
		r[2] ? "not" : "too", r[2], kept[1][0], kept[2][0], kept[1][1],
		kept[2][1]);
}

/* ---- [12] ---- */

/* On a channel with `unread' descriptors in it, the first of them `before' short of
 * 2^32, two handles made now: how many fit still, how many there are to read, and
 * those that were not the next. */
static int
come_round(uint32_t before, uint32_t unread, uint32_t *fit, uint32_t *there,
	   uint32_t *amiss)
{
	flipc2_channel_t	ch, gives, takes = NULL;
	struct flipc2_desc	*d;
	uint32_t		i;

	*fit = *there = *amiss = 0;
	if (flipc2_channel_create_ex(CHANNEL, RING, FLIPC2_CREATE_FLAT, &ch)
	    != FLIPC2_SUCCESS)
		return 0;
	ch->cons->head = 0u - before;
	ch->prod->tail = 0u - before + unread;
	for (i = 0; i < unread; i++)
		number(flipc2_slot(ch, 0u - before + i), i);
	if (flipc2_channel_attach((vm_address_t)ch->hdr, &gives)
	    != FLIPC2_SUCCESS)
		return 0;
	if (flipc2_channel_attach((vm_address_t)ch->hdr, &takes)
	    != FLIPC2_SUCCESS)
		return 0;
	/* Whoever reads looks first, before anything more is given. */
	*amiss += (flipc2_consume_peek(takes) != NULL) != (unread != 0);
	for (; *fit <= RING && (d = flipc2_produce_reserve(gives)) != NULL;
	     ++*fit) {
		number(d, unread + *fit);
		flipc2_produce_commit(gives);
	}
	for (; *there <= 2 * RING && (d = flipc2_consume_peek(takes)) != NULL;
	     ++*there) {
		*amiss += !numbered(d, *there);
		flipc2_consume_release(takes);
	}
	(void)flipc2_channel_detach(takes);
	(void)flipc2_channel_detach(gives);
	(void)flipc2_channel_destroy(ch);
	return 1;
}

static void
arm_wrap(void)
{
	uint32_t	fit[2], there[2], amiss[2];

	if (!come_round(3, 0, &fit[0], &there[0], &amiss[0]) ||
	    !come_round(5, 10, &fit[1], &there[1], &amiss[1])) {
		verdict(12, 0, "no channel to ask it of");
		return;
	}
	verdict(12, fit[0] == RING && there[0] == RING && fit[1] == RING - 10 &&
		there[1] == RING && amiss[0] == 0 && amiss[1] == 0,
		"handles made as the indices come round 2^32: in an empty ring of %u "
		"%u fit and %u are read, in one with 10 there %u fit and %u are read, "
		"and %u of all were not what was there (#430)", RING, fit[0],
		there[0], fit[1], there[1], amiss[0] + amiss[1]);
}

int
main(int argc, char **argv)
{
	unsigned int	cpus = processors();

	(void)argc;
	(void)argv;
	printf("flipc_test: started, %u processor%s\n", cpus, cpus > 1 ? "s" : "");
	arm_format();
	arm_refused();
	arm_header_changed();
	arm_pool();
	arm_handshake(cpus);
	arm_numbered();
	arm_many();
	arm_poll(cpus);
	arm_ends();
	arm_looks(cpus);
	arm_server();
	arm_wrap();
	printf("flipc_test: %d of %d arms passed%s\n", passed, asked,
	       passed == asked ? "" : " -- WRONG");
	return 0;
}
