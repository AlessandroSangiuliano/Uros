/*
 * FLIPC v2 — Fast Local IPC Channel
 *
 * Copyright (c) 2026 Alessandro Sangiuliano <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 */

#ifndef _FLIPC2_H_
#define _FLIPC2_H_

#include <mach/mach_types.h>
#include <mach/urmach_futex.h>
#include <stddef.h>
#include <stdint.h>

/*
 * FLIPC v2: point-to-point shared-memory IPC channel for trusted servers.
 *
 * Architecture:
 *   - Control plane: lock-free descriptor ring (64-byte entries)
 *   - Data plane: inline data region + page-mapped zero-copy regions
 *   - Waiting: spin-poll, then a futex on the index that the peer moves
 *   - Kernel involvement: setup, and a trap to sleep or to wake who sleeps
 *
 * The channel shared memory layout, flat:
 *
 *   +---------------------+
 *   |  Channel Header     |  384 bytes: constants, producer's, consumer's
 *   +---------------------+
 *   |  Descriptor Ring    |  ring_entries * 64 bytes
 *   +---------------------+
 *   |  Data Region        |  remainder
 *   +---------------------+
 *
 * and isolated: the same three parts of the header, each in a page of its own,
 * so that a page protection can keep a peer out of the other's.
 */

/* ------------------------------------------------------------------ */
/*  Library version                                                     */
/* ------------------------------------------------------------------ */

#define FLIPC2_LIB_VERSION_MAJOR    0
#define FLIPC2_LIB_VERSION_MINOR    2
#define FLIPC2_LIB_VERSION_PATCH    0
#define FLIPC2_LIB_VERSION_STRING   "0.2.0"

/* ------------------------------------------------------------------ */
/*  Constants                                                          */
/* ------------------------------------------------------------------ */

#define FLIPC2_MAGIC            0x464C5032      /* "FLP2" */
#define FLIPC2_VERSION          2               /* of the format, below */

#define FLIPC2_CHANNEL_SIZE_MIN     4096        /* 4 KB   */
#define FLIPC2_CHANNEL_SIZE_MAX     (16*1024*1024) /* 16 MB */
#define FLIPC2_CHANNEL_SIZE_DEFAULT (256*1024)  /* 256 KB */

#define FLIPC2_RING_ENTRIES_MIN     16
#define FLIPC2_RING_ENTRIES_MAX     16384
#define FLIPC2_RING_ENTRIES_DEFAULT 256

#define FLIPC2_SPIN_DEFAULT         4096

#define FLIPC2_FOREVER              ((uint32_t)-1)  /* a wait with no deadline */

/* Layout flags (stored in header->layout_flags, auto-detected by attach) */
#define FLIPC2_LAYOUT_FLAT          0x00000000
#define FLIPC2_LAYOUT_ISOLATED      0x00000001

/* Creation flags (passed to flipc2_channel_create_ex) */
#define FLIPC2_CREATE_ISOLATED      0x00000001
#define FLIPC2_CREATE_FLAT          0x00000002  /* force flat layout */
#define FLIPC2_CREATE_MPSC          0x00000004  /* #126 multi-producer */

/* Sharing roles (passed to flipc2_channel_share_isolated) */
#define FLIPC2_ROLE_PRODUCER        1
#define FLIPC2_ROLE_CONSUMER        2

/* Descriptor flags */
#define FLIPC2_FLAG_DATA_INLINE     0x00000000  /* data in inline region    */
#define FLIPC2_FLAG_DATA_MAPPED     0x00000001  /* data in page-mapped region */
#define FLIPC2_FLAG_BATCH           0x00000002  /* more descriptors follow  */
#define FLIPC2_FLAG_DATA_BUFGROUP   0x00000004  /* data in buffer group pool */

/* ------------------------------------------------------------------ */
/*  Return codes                                                       */
/* ------------------------------------------------------------------ */

typedef int flipc2_return_t;

#define FLIPC2_SUCCESS                   0
#define FLIPC2_ERR_INVALID_ARGUMENT     -1
#define FLIPC2_ERR_RESOURCE_SHORTAGE    -2
#define FLIPC2_ERR_CHANNEL_FULL         -3
#define FLIPC2_ERR_CHANNEL_EMPTY        -4
#define FLIPC2_ERR_NOT_CONNECTED        -5
#define FLIPC2_ERR_ALREADY_CONNECTED    -6
#define FLIPC2_ERR_KERNEL               -7
#define FLIPC2_ERR_DATA_REGION_FULL     -8
#define FLIPC2_ERR_SIZE_ALIGNMENT       -9
#define FLIPC2_ERR_MAP_FAILED           -10
#define FLIPC2_ERR_RING_CORRUPT         -11  /* tail/head inconsistent           */
#define FLIPC2_ERR_NAME_EXISTS          -12  /* endpoint name already registered */
#define FLIPC2_ERR_NAME_NOT_FOUND       -13  /* endpoint name not found          */
#define FLIPC2_ERR_MAX_CLIENTS          -14  /* endpoint client limit reached    */
#define FLIPC2_ERR_PEER_DEAD            -15  /* peer task has died               */
#define FLIPC2_ERR_POOL_EMPTY           -16  /* buffer group pool exhausted      */
#define FLIPC2_ERR_TIMEOUT              -17  /* wait deadline elapsed (#123)     */

/*
 * Maximum consecutive spurious wakeups before declaring the channel dead: a wait
 * that a wake ended with no data there, as a peer that only wakes would have it.
 */
#define FLIPC2_MAX_SPURIOUS_WAKEUPS     64

/* ------------------------------------------------------------------ */
/*  The format (#430)                                                  */
/* ------------------------------------------------------------------ */

/*
 * 🔴 WHAT FOLLOWS IS A WIRE FORMAT.  Two programs that were built apart read and
 * write it in memory that they share, and one that has a field in another place
 * does not fail: it reads the wrong one.  So every field has a width of its own,
 * and none is a type of the machine's or the kernel's; each is checked to be where
 * it is said to be, as it is compiled; and FLIPC2_VERSION goes up when one moves,
 * which flipc2_channel_attach() looks at.  docs/flipc2.md has the same table.
 *
 * 🔑 EVERY LINE HAS ONE SIDE THAT WRITES IT, and what is written with every
 * descriptor is never beside what the other side reads with every descriptor.
 * Until #430 each side read whether the other slept from the line that the other
 * was moving its index in, and in a flat channel the two counted their
 * descriptors side by side: a descriptor between two processors cost up to three
 * times as much.
 */

#define FLIPC2_LINE                 64          /* a cache line, of any x86 */

struct flipc2_desc {
    uint32_t    opcode;         /* operation type                        */
    uint32_t    flags;          /* FLIPC2_FLAG_*                         */
    uint64_t    cookie;         /* request/reply correlation ID          */
    uint64_t    data_offset;    /* offset in data/mapped region (0=none) */
    uint64_t    data_length;    /* payload length in bytes               */
    uint64_t    param[3];       /* opcode-specific parameters            */
    uint32_t    status;         /* completion status (replies)           */
    uint32_t    _reserved;      /* pad to 64 bytes                       */
};

/* The constants: written as the channel is made, and by nobody after. */
struct flipc2_channel_header {
    uint32_t    magic;              /* FLIPC2_MAGIC                      */
    uint32_t    version;            /* FLIPC2_VERSION                    */
    uint32_t    channel_size;       /* total shared memory size          */
    uint32_t    ring_offset;        /* byte offset of descriptor ring    */
    uint32_t    ring_entries;       /* number of ring slots (power of 2) */
    uint32_t    ring_mask;          /* ring_entries - 1                  */
    uint32_t    data_offset;        /* byte offset of data region        */
    uint32_t    data_size;          /* data region size in bytes         */
    uint32_t    desc_size;          /* FLIPC2_DESC_SIZE                  */
    uint32_t    layout_flags;       /* 0=flat, FLIPC2_LAYOUT_ISOLATED    */
    uint32_t    _reserved[6];
};

/* What the producer writes and the consumer reads. */
struct flipc2_producer {
    /* With every descriptor. */
    volatile uint32_t   tail;       /* next ring slot to write           */
    volatile uint32_t   wakeups;    /* wakes on the tail, a statistic    */
    uint8_t             _pad_tail[FLIPC2_LINE - 8];

    /* As it goes to sleep and wakes, and read with every descriptor that the
     * consumer lets go of: how many sleep until there is room.  A count, since
     * producers can be many (#126); a thread killed as it sleeps stays in it, and
     * costs the other side a trap for nobody at each. */
    volatile uint32_t   sleepers;
    uint8_t             _pad_sleepers[FLIPC2_LINE - 4];

    /* #126: many producers' own, and read by nobody else: the next slot to
     * take, and how many sleep until the slots before theirs are published. */
    volatile uint32_t   reserved;
    volatile uint32_t   in_line;
    uint8_t             _pad_reserved[FLIPC2_LINE - 8];
};

/* What the consumer writes and the producer reads. */
struct flipc2_consumer {
    /* With every descriptor, or every batch. */
    volatile uint32_t   head;       /* next ring slot to read            */
    volatile uint32_t   wakeups;    /* times producers were woken        */
    uint8_t             _pad_head[FLIPC2_LINE - 8];

    /* As it goes to sleep and wakes, and read with every descriptor that the
     * producer commits. */
    volatile uint32_t   sleepers;
    /* #124: how many descriptors have to wait for it before it is woken; 1 for
     * any.  The consumer's to say: it is the one who waits. */
    volatile uint32_t   wakeup_thresh;
    uint8_t             _pad_sleepers[FLIPC2_LINE - 8];
};

#define FLIPC2_DESC_SIZE            64

/* Where the parts are in a flat channel, */
#define FLIPC2_FLAT_PROD_OFFSET     64
#define FLIPC2_FLAT_CONS_OFFSET     256
#define FLIPC2_HEADER_SIZE          384         /* and then the ring */

/* and in an isolated one, whose pages are of 4096 bytes. */
#define FLIPC2_ISO_CONST_OFFSET     0
#define FLIPC2_ISO_PROD_OFFSET      4096
#define FLIPC2_ISO_CONS_OFFSET      8192
#define FLIPC2_ISO_RING_OFFSET      12288

/* Minimum channel size for isolated layout */
#define FLIPC2_CHANNEL_SIZE_MIN_ISOLATED   16384

#define FLIPC2_AT(type, field, offset)					\
    _Static_assert(offsetof(struct type, field) == (offset),		\
                   #type "." #field " is not where the format has it")
FLIPC2_AT(flipc2_desc, opcode, 0);
FLIPC2_AT(flipc2_desc, flags, 4);
FLIPC2_AT(flipc2_desc, cookie, 8);
FLIPC2_AT(flipc2_desc, data_offset, 16);
FLIPC2_AT(flipc2_desc, data_length, 24);
FLIPC2_AT(flipc2_desc, param, 32);
FLIPC2_AT(flipc2_desc, status, 56);
FLIPC2_AT(flipc2_channel_header, magic, 0);
FLIPC2_AT(flipc2_channel_header, version, 4);
FLIPC2_AT(flipc2_channel_header, channel_size, 8);
FLIPC2_AT(flipc2_channel_header, ring_offset, 12);
FLIPC2_AT(flipc2_channel_header, ring_entries, 16);
FLIPC2_AT(flipc2_channel_header, ring_mask, 20);
FLIPC2_AT(flipc2_channel_header, data_offset, 24);
FLIPC2_AT(flipc2_channel_header, data_size, 28);
FLIPC2_AT(flipc2_channel_header, desc_size, 32);
FLIPC2_AT(flipc2_channel_header, layout_flags, 36);
FLIPC2_AT(flipc2_producer, tail, 0);
FLIPC2_AT(flipc2_producer, wakeups, 4);
FLIPC2_AT(flipc2_producer, sleepers, FLIPC2_LINE);
FLIPC2_AT(flipc2_producer, reserved, 2 * FLIPC2_LINE);
FLIPC2_AT(flipc2_producer, in_line, 2 * FLIPC2_LINE + 4);
FLIPC2_AT(flipc2_consumer, head, 0);
FLIPC2_AT(flipc2_consumer, wakeups, 4);
FLIPC2_AT(flipc2_consumer, sleepers, FLIPC2_LINE);
FLIPC2_AT(flipc2_consumer, wakeup_thresh, FLIPC2_LINE + 4);
_Static_assert(sizeof(struct flipc2_desc) == FLIPC2_DESC_SIZE &&
               sizeof(struct flipc2_channel_header) == FLIPC2_LINE &&
               FLIPC2_FLAT_PROD_OFFSET ==
                   sizeof(struct flipc2_channel_header) &&
               FLIPC2_FLAT_CONS_OFFSET ==
                   FLIPC2_FLAT_PROD_OFFSET + sizeof(struct flipc2_producer) &&
               FLIPC2_HEADER_SIZE ==
                   FLIPC2_FLAT_CONS_OFFSET + sizeof(struct flipc2_consumer),
               "the parts of a flat channel's header do not follow each other");

/* ------------------------------------------------------------------ */
/*  Channel handle (userspace)                                         */
/* ------------------------------------------------------------------ */

/*
 * One side's view of a channel, in its own memory: a producer and a consumer that
 * are threads of one task have a handle each, with flipc2_channel_attach().
 */
typedef struct flipc2_channel {
    struct flipc2_channel_header *hdr;  /* where the channel is mapped   */
    struct flipc2_producer       *prod; /* its two sides', wherever the  */
    struct flipc2_consumer       *cons; /* layout has them               */
    struct flipc2_desc           *ring;
    uint8_t                      *data;

    /*
     * What the header said as this handle was made, each field read once and
     * checked.  The header is memory that the peer may write (#715, #928), so
     * nothing is measured against it again: a size to unmap, a slot, a bound.
     */
    uint32_t    channel_size;
    uint32_t    ring_entries;
    uint32_t    ring_mask;
    uint32_t    data_size;

    /* The peer's index, as this side last looked: it looks again only when
     * this one leaves it nothing to do. */
    uint32_t    cached_cons_head;   /* the producer's */
    uint32_t    cached_prod_tail;   /* the consumer's */

    /* The consumer's: waits in a row that a wake ended with nothing there. */
    uint32_t    spurious_wakeups;

    /* The most looks that a wait makes before it sleeps, however many it is
     * given: none where this task has one processor (flipc2_looks()). */
    uint32_t    most_looks;

    /*
     * mapped_size > 0: this handle owns a mapping of this size, which
     * flipc2_channel_detach() deallocates.  Set by
     * flipc2_channel_attach_remote() for inter-task peers; 0 for a peer in the
     * creator's task, which does not own the mapping.
     */
    uint32_t    mapped_size;

    /*
     * The token of the connection this handle came from (#911), on the
     * forward channel of a client's pair, MACH_PORT_NULL everywhere else.
     * The client holds its receive right and the server a send right with
     * a dead-name request on it, so destroying it is how a client
     * disconnects: flipc2_endpoint_disconnect() does.
     */
    mach_port_t conn_token;

    /*
     * Associated buffer group (or NULL).
     * When set, flipc2_resolve_data() uses the buffer group pool
     * for descriptors with FLIPC2_FLAG_DATA_BUFGROUP.
     */
    struct flipc2_bufgroup *bufgroup;
} *flipc2_channel_t;

/* ------------------------------------------------------------------ */
/*  What orders what (#430, #410)                                      */
/* ------------------------------------------------------------------ */

/*
 * The two indices are all that the sides tell each other, and each speaks of
 * memory that is not its own.  A tail says that the descriptors before it have
 * been written; a head, that those before it have been read, and may be written
 * over.  So an index is stored after what it speaks of was done, and what it
 * allows is done after it was loaded: a release, and an acquire.  x86 keeps both
 * by itself, and the compiler has to be told.
 *
 * 🔴 AND ONE ORDER x86 DOES NOT KEEP (#299, #933).  A side that has moved its
 * index looks whether the other sleeps.  A side that is about to sleep says so,
 * and looks at the index once more.  Each stores one word and loads the other's,
 * and a processor may load before its own store can be seen: when both do,
 * neither sees the other, nobody is woken, and one of them sleeps.  The futex
 * compares the index again, and that can be too early as well.  So the four
 * accesses are sequentially consistent: they have one order for everybody, and
 * whichever of the two stores comes second in it has its load after the first.
 * On x86 it makes the store an xchg.  Until #933 the consumer's side did without,
 * and on one Ryzen the two missed each other some 10,000 times in 3 million.
 * uros/tools/litmus has it proved, and that one side alone is not enough.
 */
static inline uint32_t
flipc2_seen(const volatile uint32_t *peer_index)
{
    return __atomic_load_n(peer_index, __ATOMIC_ACQUIRE);
}

/* This side's index moved to `to'; and how many of the peer's sleep. */
static inline uint32_t
flipc2_moved(volatile uint32_t *index, uint32_t to,
             const volatile uint32_t *peer_sleepers)
{
    __atomic_store_n(index, to, __ATOMIC_SEQ_CST);
    return __atomic_load_n(peer_sleepers, __ATOMIC_SEQ_CST);
}

/* This side about to sleep; and the peer's index, once more. */
static inline uint32_t
flipc2_about_to_sleep(volatile uint32_t *sleepers,
                      const volatile uint32_t *peer_index)
{
    (void)__atomic_add_fetch(sleepers, 1, __ATOMIC_SEQ_CST);
    return __atomic_load_n(peer_index, __ATOMIC_SEQ_CST);
}

/* And awake: late, it costs the peer a wake that nobody needed. */
static inline void
flipc2_awake(volatile uint32_t *sleepers)
{
    (void)__atomic_sub_fetch(sleepers, 1, __ATOMIC_RELAXED);
}

/*
 * How often a wait that was given `asked' looks at the peer's index before it says
 * that it sleeps.  Each look is a PAUSE, 15 to 50 ns by the processor, so that
 * FLIPC2_SPIN_DEFAULT's 4096 are 60 to 210 us on the metal, where to sleep and be
 * woken is 2.  They pay when the peer is running and answers in a moment; where
 * there is one processor it is not running, and they are taken out of its time
 * (#430, #125).
 */
static inline uint32_t
flipc2_looks(flipc2_channel_t ch, uint32_t asked)
{
    return asked < ch->most_looks ? asked : ch->most_looks;
}

/*
 * #324 — block/wake on the shared ring indices via the kernel futex.
 * The consumer sleeps until the tail advances; a producer (full ring) sleeps
 * until the head does.  Both live in the shared channel memory, so this is a
 * SHARED futex (no URMACH_FUTEX_PRIVATE): the kernel keys on
 * (vm_object,offset), unifying the two tasks that map the channel at different
 * virtual addresses.  FUTEX_WAIT(index, value) does not block once the index is
 * not the value any more.
 */
#define FLIPC2_FUTEX_WAIT(word, val, tmo_ms)				\
	urmach_futex((unsigned int *)(uintptr_t)(word),			\
		     URMACH_FUTEX_WAIT, (unsigned int)(val),		\
		     (unsigned int)(tmo_ms), (unsigned int *)0)
#define FLIPC2_FUTEX_WAKE(word, n)					\
	urmach_futex((unsigned int *)(uintptr_t)(word),			\
		     URMACH_FUTEX_WAKE, (unsigned int)(n), 0,		\
		     (unsigned int *)0)

#if defined(__i386__) || defined(__x86_64__)
#define FLIPC2_PAUSE()          __asm__ __volatile__("pause")
#else
#define FLIPC2_PAUSE()          ((void)0)
#endif

static inline struct flipc2_desc *
flipc2_slot(flipc2_channel_t ch, uint32_t index)
{
    return &ch->ring[index & ch->ring_mask];
}

/* ------------------------------------------------------------------ */
/*  Fast-path: produce (inline)                                        */
/* ------------------------------------------------------------------ */

/*
 * Reserve a ring slot for writing, `ahead' of the next one: 0 for that, 1 for the
 * one after it, as many as flipc2_produce_commit_n() is to commit at once.
 * Returns pointer to the descriptor, or NULL if the ring has no room for it or is
 * corrupt.
 */
static inline struct flipc2_desc *
flipc2_produce_reserve_at(flipc2_channel_t ch, uint32_t ahead)
{
    uint32_t index = ch->prod->tail + ahead;

    if (index - ch->cached_cons_head >= ch->ring_entries) {
        ch->cached_cons_head = flipc2_seen(&ch->cons->head);
        /* Full; or, past that, a head that was put beyond the tail. */
        if (index - ch->cached_cons_head >= ch->ring_entries)
            return (struct flipc2_desc *)0;
    }
    return flipc2_slot(ch, index);
}

/*
 * Reserve the next ring slot for writing.  It is the same one until it is
 * committed (#430): for a batch, flipc2_produce_reserve_at().
 */
static inline struct flipc2_desc *
flipc2_produce_reserve(flipc2_channel_t ch)
{
    return flipc2_produce_reserve_at(ch, 0);
}

/* As many descriptors as the consumer wants to be woken for (#124). */
static inline int
flipc2_enough(flipc2_channel_t ch, uint32_t tail)
{
    uint32_t thresh = ch->cons->wakeup_thresh;

    return thresh <= 1 || tail - ch->cons->head >= thresh;
}

/*
 * Whoever sleeps on the tail, woken: one, the consumer, where there is one
 * producer.  Of many, those in line sleep there as well, and which of them all a
 * wake of one picks is the kernel's to say, so it is all of them.
 */
#define FLIPC2_ALL                  0x7fffffff

static inline void
flipc2_ring(flipc2_channel_t ch, unsigned int how_many)
{
    (void)FLIPC2_FUTEX_WAKE(&ch->prod->tail, how_many);
    ch->prod->wakeups++;
}

/*
 * Commit N descriptors in batch: the tail moved past them, and the consumer woken
 * if it sleeps.
 *
 * #124: doorbell coalescing — no wake while fewer than the consumer's
 * wakeup_thresh wait for it.  Such a consumer pairs it with
 * flipc2_consume_wait_timed(), so that it does not sleep for good on a wake that
 * was held back.
 */
static inline void
flipc2_produce_commit_n(flipc2_channel_t ch, uint32_t n)
{
    uint32_t tail = ch->prod->tail + n;

    if (flipc2_moved(&ch->prod->tail, tail, &ch->cons->sleepers) &&
        flipc2_enough(ch, tail))
        flipc2_ring(ch, 1);
}

static inline void
flipc2_produce_commit(flipc2_channel_t ch)
{
    flipc2_produce_commit_n(ch, 1);
}

/*
 * The same with the wake left to the caller (#965), who owes it where this answers 1:
 * by flipc2_consume_wait_waking(), or by flipc2_produce_wake() where it has something
 * else to do than to wait.
 */
static inline int
flipc2_produce_commit_owing(flipc2_channel_t ch, uint32_t n)
{
    uint32_t tail = ch->prod->tail + n;

    if (flipc2_moved(&ch->prod->tail, tail, &ch->cons->sleepers) == 0 ||
        !flipc2_enough(ch, tail))
        return 0;
    ch->prod->wakeups++;
    return 1;
}

static inline void
flipc2_produce_wake(flipc2_channel_t ch)
{
    (void)FLIPC2_FUTEX_WAKE(&ch->prod->tail, 1);
}

/*
 * #124 — force the consumer wakeup regardless of the coalescing
 * threshold.  Use this when the producer knows it has just commit-
 * ted the last descriptor of a logical batch and wants the consumer
 * to start draining immediately (end-of-stream, flush before idle,
 * RPC reply, etc.).  No-op when the consumer is not sleeping.
 */
static inline void
flipc2_produce_flush(flipc2_channel_t ch)
{
    /* After the commit's store, in the one order that both are in. */
    if (__atomic_load_n(&ch->cons->sleepers, __ATOMIC_SEQ_CST))
        flipc2_ring(ch, FLIPC2_ALL);
}

/*
 * Reserve a ring slot, blocking if the ring is full: spin_count looks at the
 * consumer's index, and then a sleep until it moves, which
 * flipc2_consume_release() ends.  NULL if the ring is corrupt.
 */
static inline struct flipc2_desc *
flipc2_produce_wait(flipc2_channel_t ch, uint32_t spin_count)
{
    const uint32_t looks = flipc2_looks(ch, spin_count);
    struct flipc2_desc *d;
    uint32_t i, head;

    for (i = 0; (d = flipc2_produce_reserve(ch)) == 0; i++) {
        if (ch->prod->tail - ch->cached_cons_head > ch->ring_entries)
            return (struct flipc2_desc *)0;
        if (i < looks) {
            FLIPC2_PAUSE();
            continue;
        }
        head = flipc2_about_to_sleep(&ch->prod->sleepers, &ch->cons->head);
        if (head == ch->cached_cons_head)
            (void)FLIPC2_FUTEX_WAIT(&ch->cons->head, head, 0);
        flipc2_awake(&ch->prod->sleepers);
    }
    return d;
}

/* ------------------------------------------------------------------ */
/*  Fast-path: produce (MPSC, #126)                                    */
/*                                                                    */
/*  Two-counter discipline:                                            */
/*    reserved — bumped atomically per producer to claim a slot        */
/*    tail     — bumped in-order so the consumer sees a gap-free       */
/*               sequence (we wait for our predecessor to publish      */
/*               before advancing the tail to our index + 1).          */
/*  Channel must have been created with FLIPC2_CREATE_MPSC.            */
/* ------------------------------------------------------------------ */

/*
 * Reserve a slot for the calling producer.  On success *out_idx is
 * the absolute sequence number assigned to this producer and
 * *out_desc points to the matching ring entry.
 *
 * Caller writes the descriptor fields, then calls
 * flipc2_produce_commit_mpsc(ch, *out_idx).
 *
 * Blocks if the ring is full; spin_count iterations of poll happen first as in
 * flipc2_produce_wait.  The slot was claimed already, so there is no way out but
 * the slot.
 */
static inline struct flipc2_desc *
flipc2_produce_wait_mpsc(flipc2_channel_t ch, uint32_t spin_count,
                         uint32_t *out_idx)
{
    const uint32_t looks = flipc2_looks(ch, spin_count);
    const int32_t re = (int32_t)ch->ring_entries;
    uint32_t mine, head, i;

    /* A number, and nothing else is told by it. */
    mine = __atomic_fetch_add(&ch->prod->reserved, 1, __ATOMIC_RELAXED);
    *out_idx = mine;

    /* The slot is free once the consumer has let go of whoever had it one ring
     * before. */
    for (i = 0; (int32_t)(mine - flipc2_seen(&ch->cons->head)) >= re; i++) {
        if (i < looks) {
            FLIPC2_PAUSE();
            continue;
        }
        head = flipc2_about_to_sleep(&ch->prod->sleepers, &ch->cons->head);
        if ((int32_t)(mine - head) >= re)
            (void)FLIPC2_FUTEX_WAIT(&ch->cons->head, head, 0);
        flipc2_awake(&ch->prod->sleepers);
    }
    return flipc2_slot(ch, mine);
}

/*
 * Publish the slot claimed by flipc2_produce_wait_mpsc.  Waits for
 * our predecessor to publish so the tail advances in order — without
 * this, the consumer could read a slot before its descriptor was
 * written.  The tail then speaks for the predecessors' descriptors as well, which
 * were written before the value that is waited for here (flipc2_seen()).
 *
 * 🔴 IT DOES NOT SPIN FOR LONG (#430).  A predecessor that is running publishes in
 * a moment.  One that is not has to be given a processor, and at one processor
 * whoever spins for it is what keeps it from having one: each wait lasted until
 * the end of a time slice.  So after a few looks it sleeps, on the tail as the
 * consumer does, and whoever publishes wakes them all: whose turn it is they can
 * see.
 */
#define FLIPC2_LINE_SPIN            64

static inline void
flipc2_produce_commit_mpsc(flipc2_channel_t ch, uint32_t my_idx)
{
    const uint32_t looks = flipc2_looks(ch, FLIPC2_LINE_SPIN);
    uint32_t tail, i;

    for (i = 0; (tail = flipc2_seen(&ch->prod->tail)) != my_idx; i++) {
        if (i < looks) {
            FLIPC2_PAUSE();
            continue;
        }
        if (flipc2_about_to_sleep(&ch->prod->in_line, &ch->prod->tail) == tail)
            (void)FLIPC2_FUTEX_WAIT(&ch->prod->tail, tail, 0);
        flipc2_awake(&ch->prod->in_line);
    }

    if (flipc2_moved(&ch->prod->tail, my_idx + 1, &ch->prod->in_line) ||
        (__atomic_load_n(&ch->cons->sleepers, __ATOMIC_SEQ_CST) &&
         flipc2_enough(ch, my_idx + 1)))
        flipc2_ring(ch, FLIPC2_ALL);
}

/* ------------------------------------------------------------------ */
/*  Fast-path: consume (inline)                                        */
/* ------------------------------------------------------------------ */

/*
 * Peek at an available descriptor, `ahead' of the next one, of a batch that
 * flipc2_consume_release_n() is to let go of at once.
 * Returns pointer to the descriptor, or NULL if there is none so far ahead, or the
 * ring is corrupt.
 */
static inline struct flipc2_desc *
flipc2_consume_peek_at(flipc2_channel_t ch, uint32_t ahead)
{
    uint32_t head = ch->cons->head;
    uint32_t avail = ch->cached_prod_tail - head;

    if (avail <= ahead || avail > ch->ring_entries) {
        ch->cached_prod_tail = flipc2_seen(&ch->prod->tail);
        avail = ch->cached_prod_tail - head;
        /* Not there; or a tail that was put past the ring's capacity. */
        if (avail <= ahead || avail > ch->ring_entries)
            return (struct flipc2_desc *)0;
    }
    return flipc2_slot(ch, head + ahead);
}

/* The next available descriptor, or NULL if the ring is empty or corrupt. */
static inline struct flipc2_desc *
flipc2_consume_peek(flipc2_channel_t ch)
{
    return flipc2_consume_peek_at(ch, 0);
}

/*
 * Release N descriptors in batch, and wake every producer that sleeps: with many
 * (#126) the one whose slot has just become free may not be the one that a wake
 * of one would pick, so they all look again.
 */
static inline void
flipc2_consume_release_n(flipc2_channel_t ch, uint32_t n)
{
    if (flipc2_moved(&ch->cons->head, ch->cons->head + n,
                     &ch->prod->sleepers)) {
        (void)FLIPC2_FUTEX_WAKE(&ch->cons->head, FLIPC2_ALL);
        ch->cons->wakeups++;
    }
}

static inline void
flipc2_consume_release(flipc2_channel_t ch)
{
    flipc2_consume_release_n(ch, 1);
}

/* A consumer's sleep is over, `kr' its word, and there is nothing for it: why. */
static inline flipc2_return_t
flipc2_nothing_came(flipc2_channel_t ch, kern_return_t kr)
{
    if (ch->cached_prod_tail != ch->cons->head)
        return FLIPC2_ERR_RING_CORRUPT;
    if (kr == KERN_OPERATION_TIMED_OUT || kr == KERN_ABORTED)
        return FLIPC2_ERR_TIMEOUT;
    if (kr != KERN_SUCCESS && kr != KERN_NOT_WAITING)
        return FLIPC2_ERR_KERNEL;
    /* Woken, by a peer that had put nothing there. */
    return ++ch->spurious_wakeups < FLIPC2_MAX_SPURIOUS_WAKEUPS
           ? FLIPC2_ERR_TIMEOUT : FLIPC2_ERR_PEER_DEAD;
}

/*
 * flipc2_consume_wait_timed (#123): adaptive consumer wait with an
 * explicit deadline.  Distinguishes timeout from ring corruption
 * and DoS so the caller can decide which periodic maintenance to run
 * before retrying.
 *
 *   FLIPC2_SUCCESS          — *out_desc is a ready descriptor
 *   FLIPC2_ERR_TIMEOUT      — deadline elapsed, or the wait was ended by
 *                             something else than data: no data yet
 *   FLIPC2_ERR_RING_CORRUPT — the tail jumped past ring capacity
 *   FLIPC2_ERR_PEER_DEAD    — spurious-wakeup limit reached (DoS)
 *   FLIPC2_ERR_KERNEL       — the futex cannot be waited on
 *
 * It looks at the ring, and spin_count times more; then it says that it sleeps,
 * looks at the tail once more, and sleeps until that moves.  timeout_ms == 0 does
 * not sleep, and FLIPC2_FOREVER has no deadline.
 *
 * 🔑 AND NOT WHILE `*unless' IS SET (#965), a word of this task's, or NULL: a thread
 * that waits for its peer may have something else to do by then, of which its own
 * task tells it -- to stop, say.  Whoever does sets the word and calls
 * flipc2_rouse_consumer(); this looks at it once it has said that it sleeps, so
 * that one of the two sees the other, and answers FLIPC2_ERR_TIMEOUT.
 */
static inline flipc2_return_t
flipc2_consume_wait_unless(flipc2_channel_t ch, uint32_t spin_count,
                           uint32_t timeout_ms, const volatile uint32_t *unless,
                           struct flipc2_desc **out_desc)
{
    const uint32_t looks = flipc2_looks(ch, spin_count);
    const uint32_t head = ch->cons->head;
    kern_return_t kr = KERN_SUCCESS;
    uint32_t i;

    for (i = 0; (*out_desc = flipc2_consume_peek(ch)) == 0; i++) {
        if (ch->cached_prod_tail != head)
            return FLIPC2_ERR_RING_CORRUPT;
        if (i >= looks)
            break;
        FLIPC2_PAUSE();
    }
    if (*out_desc == 0) {
        if (timeout_ms == 0)
            return FLIPC2_ERR_TIMEOUT;
        if (flipc2_about_to_sleep(&ch->cons->sleepers, &ch->prod->tail) == head
            && (unless == 0 || __atomic_load_n(unless, __ATOMIC_SEQ_CST) == 0))
            kr = FLIPC2_FUTEX_WAIT(&ch->prod->tail, head,
                                   timeout_ms == FLIPC2_FOREVER ? 0
                                                                : timeout_ms);
        flipc2_awake(&ch->cons->sleepers);
        if ((*out_desc = flipc2_consume_peek(ch)) == 0) {
            /* No fault of the peer's, and not counted as one. */
            if (unless != 0 && *unless != 0)
                return FLIPC2_ERR_TIMEOUT;
            return flipc2_nothing_came(ch, kr);
        }
    }
    ch->spurious_wakeups = 0;
    return FLIPC2_SUCCESS;
}

/* The same, for whoever waits for its peer alone. */
static inline flipc2_return_t
flipc2_consume_wait_timed(flipc2_channel_t ch, uint32_t spin_count,
                          uint32_t timeout_ms,
                          struct flipc2_desc **out_desc)
{
    return flipc2_consume_wait_unless(ch, spin_count, timeout_ms, 0, out_desc);
}

/*
 * And for whoever owes the consumer of `asked' a wake (#965), which will answer on this
 * ring: that one is woken and this thread sleeps in one call, and the processor goes from
 * one to the other.  Two calls would have another processor woken for it, while this one
 * is left with nothing to do.
 */
static inline flipc2_return_t
flipc2_consume_wait_waking(flipc2_channel_t ch, uint32_t timeout_ms,
                           flipc2_channel_t asked, struct flipc2_desc **out_desc)
{
    const uint32_t head = ch->cons->head;
    kern_return_t kr = KERN_NOT_WAITING;

    if (flipc2_about_to_sleep(&ch->cons->sleepers, &ch->prod->tail) == head)
        kr = urmach_futex((unsigned int *)(uintptr_t)&ch->prod->tail,
                          URMACH_FUTEX_WAKE_WAIT, head,
                          timeout_ms == FLIPC2_FOREVER ? 0 : timeout_ms,
                          (unsigned int *)(uintptr_t)&asked->prod->tail);
    else
        flipc2_produce_wake(asked);
    flipc2_awake(&ch->cons->sleepers);
    if ((*out_desc = flipc2_consume_peek(ch)) == 0)
        return flipc2_nothing_came(ch, kr);
    ch->spurious_wakeups = 0;
    return FLIPC2_SUCCESS;
}

/*
 * Wait for a descriptor for as long as it takes, spin_count looks at the ring and
 * then asleep.  NULL if the ring is corrupt or the peer only wakes.
 */
static inline struct flipc2_desc *
flipc2_consume_wait(flipc2_channel_t ch, uint32_t spin_count)
{
    struct flipc2_desc *d;

    while (flipc2_consume_wait_timed(ch, spin_count, FLIPC2_FOREVER, &d)
           == FLIPC2_ERR_TIMEOUT)
        spin_count = 0;
    return d;
}

/*
 * How many descriptors are available for consumption?
 * Returns 0 if empty, or 0 if ring is corrupt (more than its slots).
 */
static inline uint32_t
flipc2_available(flipc2_channel_t ch)
{
    uint32_t avail;

    ch->cached_prod_tail = flipc2_seen(&ch->prod->tail);
    avail = ch->cached_prod_tail - ch->cons->head;
    return avail <= ch->ring_entries ? avail : 0;
}

/* ------------------------------------------------------------------ */
/*  Data region helpers                                                 */
/* ------------------------------------------------------------------ */

/*
 * An offset in the inline data region, unchecked: for one that this side chose, or
 * has checked.
 */
static inline void *
flipc2_data_ptr(flipc2_channel_t ch, uint64_t offset)
{
    return (void *)(ch->data + offset);
}

/*
 * Bounds-checked data pointer.
 * Returns NULL if offset + length exceeds the data region.
 * Use this for untrusted inputs; the unchecked flipc2_data_ptr()
 * is fine for hot paths with validated offsets.
 *
 * #715: measured against the handle's own copy of the region's size, never
 * against the shared header's, which the peer writes -- ext_server's FLIPC
 * write took its source from an offset and a length the client named, and a
 * check against the header would have been the client's to pass.  Compared
 * so that no sum can wrap.
 */
static inline void *
flipc2_data_ptr_safe(flipc2_channel_t ch, uint64_t offset, uint64_t length)
{
    if (offset > ch->data_size || length > ch->data_size - offset)
        return (void *)0;
    return (void *)(ch->data + offset);
}

/* ------------------------------------------------------------------ */
/*  Buffer Group (shared memory pool for multi-channel data)           */
/* ------------------------------------------------------------------ */

#define FLIPC2_BUFGROUP_MAGIC           0x46425032  /* "FBP2" */
#define FLIPC2_BUFGROUP_VERSION         1
#define FLIPC2_BUFGROUP_SLOT_NONE       0xFFFFFFFF
#define FLIPC2_BUFGROUP_HEADER_SIZE     64

#define FLIPC2_BUFGROUP_SLOT_SIZE_MIN   64
#define FLIPC2_BUFGROUP_SLOT_SIZE_MAX   65536
#define FLIPC2_BUFGROUP_POOL_SIZE_MIN   4096
#define FLIPC2_BUFGROUP_POOL_SIZE_MAX   (16*1024*1024)

/*
 * Buffer group header (64 bytes, at offset 0 of pool shared memory), of the same
 * wire format as a channel's (#430).
 *
 * Layout:
 *   [0..63]   header
 *   [64..]    next[] array (slot_count * 4 bytes)
 *   [aligned] data region (slot_count * slot_stride bytes)
 *
 * The free list is a LIFO stack using a tagged pointer to prevent
 * the ABA problem:  low 32 bits = slot index (or SLOT_NONE),
 * high 32 bits = version counter.  On i686, CAS on the 64-bit
 * free_head uses cmpxchg8b.
 */
struct flipc2_bufgroup_header {
    uint32_t    magic;              /*  0: FLIPC2_BUFGROUP_MAGIC         */
    uint32_t    version;            /*  4: FLIPC2_BUFGROUP_VERSION       */
    uint32_t    pool_size;          /*  8: total shared memory size      */
    uint32_t    slot_size;          /* 12: usable data bytes per slot    */
    uint32_t    slot_count;         /* 16: total number of slots         */
    uint32_t    next_offset;        /* 20: byte offset of next[] array   */
    uint32_t    data_offset;        /* 24: byte offset of data region    */
    uint32_t    slot_stride;        /* 28: aligned slot size (>= slot)   */

    /* 32: Free list head — tagged pointer for ABA-safe CAS             */
    /*     low 32 bits = slot index (or SLOT_NONE)                      */
    /*     high 32 bits = version counter                               */
    volatile uint64_t free_head;    /* naturally 8-byte aligned at 32    */

    /* 40: Statistics (best-effort, not synchronized)                   */
    volatile uint64_t alloc_total;
    volatile uint64_t free_total;

    /* 56: pad to 64 bytes                                              */
    uint8_t     _reserved[8];
};

FLIPC2_AT(flipc2_bufgroup_header, pool_size, 8);
FLIPC2_AT(flipc2_bufgroup_header, slot_size, 12);
FLIPC2_AT(flipc2_bufgroup_header, slot_count, 16);
FLIPC2_AT(flipc2_bufgroup_header, next_offset, 20);
FLIPC2_AT(flipc2_bufgroup_header, data_offset, 24);
FLIPC2_AT(flipc2_bufgroup_header, slot_stride, 28);
FLIPC2_AT(flipc2_bufgroup_header, free_head, 32);
_Static_assert(sizeof(struct flipc2_bufgroup_header) ==
               FLIPC2_BUFGROUP_HEADER_SIZE,
               "a buffer group's header is not of the format's size");

/*
 * Buffer group handle (userspace).  Its sizes are what the header said as the
 * handle was made, checked, and nothing is measured against the header after: it
 * is memory that every peer writes (#430, as #715 for a channel's).
 */
typedef struct flipc2_bufgroup {
    struct flipc2_bufgroup_header *hdr;   /* mapped shared memory base  */
    uint32_t                     *next;   /* &hdr + next_offset         */
    uint8_t                      *data;   /* &hdr + data_offset         */
    uint32_t                      pool_size;
    uint32_t                      slot_size;
    uint32_t                      slot_stride;
    uint32_t                      slot_count;
    uint32_t                      data_size;   /* slot_count strides    */
    uint32_t                      mapped_size; /* > 0: owns the mapping */
} *flipc2_bufgroup_t;

/* ------------------------------------------------------------------ */
/*  Buffer group: inline fast-path                                     */
/* ------------------------------------------------------------------ */

static inline uint32_t
flipc2_bufgroup_head_index(uint64_t tagged)
{
    return (uint32_t)(tagged & 0xFFFFFFFF);
}

static inline uint32_t
flipc2_bufgroup_head_version(uint64_t tagged)
{
    return (uint32_t)(tagged >> 32);
}

static inline uint64_t
flipc2_bufgroup_make_head(uint32_t index, uint32_t version)
{
    return ((uint64_t)version << 32) | (uint64_t)index;
}

/*
 * Allocate a buffer slot from the pool (CAS-based LIFO pop).
 * Returns byte offset into the data region, or (uint64_t)-1 if empty, or if the
 * list names a slot that is not there.
 */
static inline uint64_t
flipc2_bufgroup_alloc(flipc2_bufgroup_t bg)
{
    struct flipc2_bufgroup_header *hdr = bg->hdr;
    uint64_t old_tagged, new_tagged;
    uint32_t idx;

    /* Acquire, here and where the exchange fails: the slot's next[] was written
     * before the head that names the slot. */
    old_tagged = __atomic_load_n(&hdr->free_head, __ATOMIC_ACQUIRE);

    for (;;) {
        idx = flipc2_bufgroup_head_index(old_tagged);
        if (idx >= bg->slot_count)          /* SLOT_NONE among them */
            return (uint64_t)-1;
        /* Maybe taken by now: then the version has moved, and this is thrown
         * away. */
        new_tagged = flipc2_bufgroup_make_head(
            __atomic_load_n(&bg->next[idx], __ATOMIC_RELAXED),
            flipc2_bufgroup_head_version(old_tagged) + 1);
        if (__atomic_compare_exchange_n(&hdr->free_head, &old_tagged,
                                        new_tagged, 0, __ATOMIC_ACQUIRE,
                                        __ATOMIC_ACQUIRE)) {
            hdr->alloc_total++;
            return (uint64_t)idx * bg->slot_stride;
        }
        FLIPC2_PAUSE();
    }
}

/*
 * Free a buffer slot back to the pool (CAS-based LIFO push).
 *
 * #430: FLIPC2_ERR_INVALID_ARGUMENT, and nothing done, for an offset at which no
 * slot of the pool begins: a peer says it, and all 64 bits of it are looked at.
 */
static inline flipc2_return_t
flipc2_bufgroup_free(flipc2_bufgroup_t bg, uint64_t offset)
{
    struct flipc2_bufgroup_header *hdr = bg->hdr;
    uint64_t old_tagged, new_tagged;
    uint32_t slot;

    if (offset >= bg->data_size)
        return FLIPC2_ERR_INVALID_ARGUMENT;
    slot = (uint32_t)offset / bg->slot_stride;
    if (slot * bg->slot_stride != (uint32_t)offset)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    old_tagged = __atomic_load_n(&hdr->free_head, __ATOMIC_RELAXED);
    for (;;) {
        __atomic_store_n(&bg->next[slot],
                         flipc2_bufgroup_head_index(old_tagged),
                         __ATOMIC_RELAXED);
        new_tagged = flipc2_bufgroup_make_head(
            slot, flipc2_bufgroup_head_version(old_tagged) + 1);
        /* Release: next[] above, and all that was done with the slot, before
         * whoever takes it next. */
        if (__atomic_compare_exchange_n(&hdr->free_head, &old_tagged,
                                        new_tagged, 0, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {
            hdr->free_total++;
            return FLIPC2_SUCCESS;
        }
        FLIPC2_PAUSE();
    }
}

/*
 * Get data pointer for an allocated slot.
 */
static inline void *
flipc2_bufgroup_data(flipc2_bufgroup_t bg, uint64_t offset)
{
    return (void *)(bg->data + offset);
}

/*
 * Bounds-checked data pointer for buffer group: NULL unless the `length' bytes at
 * `offset' are all in one slot of the pool.
 *
 * 🔴 #430: ALL 64 BITS OF THE OFFSET.  It was cut to 32 before it was measured, so
 * on x86-64 one past 4 GiB was found to be in the pool, and the pointer was that
 * far past it.  On i386 the pointer lost the same half.
 */
static inline void *
flipc2_bufgroup_data_safe(flipc2_bufgroup_t bg, uint64_t offset, uint64_t length)
{
    if (offset >= bg->data_size || length > bg->slot_size ||
        (uint32_t)offset % bg->slot_stride > bg->slot_size - (uint32_t)length)
        return (void *)0;
    return (void *)(bg->data + offset);
}

/*
 * Resolve data pointer based on descriptor flags.
 * Dispatches to buffer group or inline data region; NULL for a buffer group's
 * where the channel has none, since the flags are the peer's.  The offset is not
 * checked: for one that the peer said, the _safe of either.
 */
static inline void *
flipc2_resolve_data(flipc2_channel_t ch, uint32_t flags, uint64_t offset)
{
    if (flags & FLIPC2_FLAG_DATA_BUFGROUP)
        return ch->bufgroup ? flipc2_bufgroup_data(ch->bufgroup, offset)
                            : (void *)0;
    return flipc2_data_ptr(ch, offset);
}

/* ------------------------------------------------------------------ */
/*  Setup API (slow path — implemented in libflipc2, uses Mach IPC)    */
/* ------------------------------------------------------------------ */

/*
 * Create a new channel.
 *
 * channel_size:  total shared memory (FLIPC2_CHANNEL_SIZE_MIN..MAX)
 * ring_entries:  descriptor ring slots (power of 2, MIN..MAX)
 * channel:       [out] channel handle
 */
flipc2_return_t
flipc2_channel_create(
    uint32_t            channel_size,
    uint32_t            ring_entries,
    flipc2_channel_t   *channel);

/*
 * Create a new channel with flags.
 *
 * channel_size:  total shared memory
 * ring_entries:  descriptor ring slots (power of 2)
 * flags:         FLIPC2_CREATE_ISOLATED or 0
 * channel:       [out] channel handle
 *
 * When FLIPC2_CREATE_ISOLATED is set, the header is split into
 * page-aligned sections for per-role protections.  Minimum size
 * is FLIPC2_CHANNEL_SIZE_MIN_ISOLATED (16 KB).
 */
flipc2_return_t
flipc2_channel_create_ex(
    uint32_t            channel_size,
    uint32_t            ring_entries,
    uint32_t            flags,
    flipc2_channel_t   *channel);

/*
 * Attach to an existing channel via its base address.
 *
 * Used by peer threads (same task), child tasks (inherited mapping),
 * or remote tasks that mapped the region via vm_remap.
 *
 * Each field of the header is read once, checked, and kept in the handle (#928).
 * FLIPC2_ERR_NOT_CONNECTED for what is no channel, or one of another version of
 * the format (#430); FLIPC2_ERR_INVALID_ARGUMENT for one whose fields do not go
 * together.
 *
 * base_addr:     address of the channel header in this task's space
 * channel:       [out] channel handle
 */
flipc2_return_t
flipc2_channel_attach(
    vm_address_t        base_addr,
    flipc2_channel_t   *channel);

/*
 * Attach to a channel mapped via vm_remap (inter-task peer).
 *
 * Like flipc2_channel_attach, but records the mapped_size so that
 * flipc2_channel_detach() will vm_deallocate the shared memory
 * region.  Use this for inter-task peers that own their mapping.
 *
 * base_addr:     address of the channel header in this task's space
 * mapped_size:   size of the vm_remap'd region: a header that says that the
 *                channel is larger is refused (#928)
 * channel:       [out] channel handle
 */
flipc2_return_t
flipc2_channel_attach_remote(
    vm_address_t        base_addr,
    uint32_t            mapped_size,
    flipc2_channel_t   *channel);

/*
 * Destroy the channel and release all resources.
 * Only the creator should call this.
 */
flipc2_return_t
flipc2_channel_destroy(
    flipc2_channel_t    channel);

/*
 * Detach from a channel without destroying it.
 * Peers (non-creators) call this.
 */
flipc2_return_t
flipc2_channel_detach(
    flipc2_channel_t    channel);

/*
 * Map pages from the producer's address space into the consumer
 * for zero-copy data plane.
 *
 * source_addr:   address in the producer's space
 * size:          mapping size (page-aligned)
 * region_id:     [out] region ID for use in descriptors
 */
flipc2_return_t
flipc2_channel_map_pages(
    flipc2_channel_t    channel,
    vm_offset_t         source_addr,
    vm_size_t           size,
    uint64_t           *region_id);

/*
 * Share a channel with another task via vm_remap (true shared memory).
 *
 * Maps the channel's shared memory region into target_task's address
 * space with VM_INHERIT_SHARE (not COW).  Both tasks read/write the
 * same physical pages.
 *
 * channel:       channel to share
 * target_task:   task to map the channel into
 * out_addr:      [out] address in target_task's space
 */
flipc2_return_t
flipc2_channel_share(
    flipc2_channel_t    channel,
    mach_port_t         target_task,
    vm_address_t       *out_addr);

/*
 * Share an isolated channel with per-role page protections.
 *
 * Maps the channel into target_task, then applies vm_protect per section:
 *   - Constants page: RO for both roles
 *   - Producer page: RW for producer, RO for consumer
 *   - Consumer page: RO for producer, RW for consumer
 *   - Ring + data: RW for producer, RO for consumer
 *
 * Requires channel created with FLIPC2_CREATE_ISOLATED.
 *
 * channel:       channel to share
 * target_task:   task to map the channel into
 * target_role:   FLIPC2_ROLE_PRODUCER or FLIPC2_ROLE_CONSUMER
 * out_addr:      [out] address in target_task's space
 */
flipc2_return_t
flipc2_channel_share_isolated(
    flipc2_channel_t    channel,
    mach_port_t         target_task,
    uint32_t            target_role,
    vm_address_t       *out_addr);

/*
 * A memory entry for a channel this task made, for a peer in `role' to map
 * into itself with vm_map() (#911): nobody holds anybody's task port, and
 * the entry carries the most the peer may have on each section.
 *
 * size:          the size the channel was made with (not the header's)
 * role:          FLIPC2_ROLE_PRODUCER or FLIPC2_ROLE_CONSUMER
 * entry:         [out] a send right to the entry
 */
flipc2_return_t
flipc2_channel_make_entry(
    flipc2_channel_t    channel,
    uint32_t            size,
    uint32_t            role,
    mach_port_t        *entry);

/* ------------------------------------------------------------------ */
/*  Pollset API — multi-channel wait (#122, #325)                      */
/* ------------------------------------------------------------------ */

typedef struct flipc2_pollset *flipc2_pollset_t;

typedef struct flipc2_event {
    flipc2_channel_t channel;
} flipc2_event_t;

/*
 * Create a new pollset.  Since #325 flipc2_poll() blocks with
 * urmach_futex_waitv on every member channel's tail, so a
 * producer's ordinary futex wake reaches it in microseconds — no
 * shared semaphore, no producer-wakeup redirection.
 */
flipc2_return_t flipc2_pollset_create(flipc2_pollset_t *out);
void            flipc2_pollset_destroy(flipc2_pollset_t ps);

flipc2_return_t flipc2_pollset_add(flipc2_pollset_t ps,
                                   flipc2_channel_t ch);
flipc2_return_t flipc2_pollset_remove(flipc2_pollset_t ps,
                                      flipc2_channel_t ch);

/*
 * Wait for descriptors on any channel in the pollset.
 *   events / max_events — caller-supplied output array
 *   timeout_ms          — 0 non-blocking, (uint32_t)-1 infinite
 * Returns the number of events filled (>= 0), or a negative
 * flipc2_return_t code on error.
 */
int flipc2_poll(flipc2_pollset_t ps,
                flipc2_event_t *events, int max_events,
                uint32_t timeout_ms);

/*
 * #124 — set the doorbell coalescing threshold for this channel.
 * Producer signals the consumer only once at least `thresh` descriptors
 * are pending in the ring (or via flipc2_produce_flush()).
 *   thresh = 0 or 1 — default behaviour (wake on every commit)
 *   thresh > 1     — bulk mode; pair with flipc2_consume_wait_timed
 *                    on the consumer side
 * The consumer's to call: it is the one that waits, and in an isolated channel
 * shared by roles nobody else can write it (#430).
 */
void
flipc2_channel_set_wakeup_threshold(flipc2_channel_t ch, uint32_t thresh);

/*
 * #965 -- the consumer of `ch', a thread of this task's, looks up from
 * flipc2_consume_wait_unless(), whose `word' the caller has set, with
 * __ATOMIC_SEQ_CST.  At once where it does not sleep, or has taken the word
 * already, which it leaves at zero; and this does not wait for the thread to have
 * done anything about it.
 */
void
flipc2_rouse_consumer(flipc2_channel_t ch, const volatile uint32_t *word);

/* ------------------------------------------------------------------ */
/*  Endpoint API (named channel discovery + connection handshake)       */
/* ------------------------------------------------------------------ */

/* Opaque endpoint handle */
typedef struct flipc2_endpoint *flipc2_endpoint_t;

/*
 * Server-side: create and register a named endpoint.
 *
 * Registers a contact port with the Mach name server under the
 * given name.  Clients connect via flipc2_endpoint_connect().
 *
 * #715: with a NULL name the endpoint is checked in nowhere, and a client
 * reaches it only through a send right to its contact port, which the server
 * hands to whom it chooses (flipc2_endpoint_port()); the client connects with
 * flipc2_endpoint_connect_port().  A named endpoint lets any task that can
 * reach the name server connect.
 *
 * name:           endpoint name (up to 128 chars), or NULL for none
 * max_clients:    maximum simultaneous connections (1..64)
 * channel_size:   default channel size for new connections
 * ring_entries:   default ring entries for new connections
 * flags:          FLIPC2_CREATE_ISOLATED or 0
 * ep:             [out] endpoint handle
 */
flipc2_return_t
flipc2_endpoint_create(
    const char         *name,
    uint32_t            max_clients,
    uint32_t            channel_size,
    uint32_t            ring_entries,
    uint32_t            flags,
    flipc2_endpoint_t  *ep);

/*
 * Server-side: wait for a client to connect.
 *
 * Blocks until a client calls flipc2_endpoint_connect().
 * Creates a dedicated SPSC channel pair (fwd: server→client,
 * rev: client→server) and returns the server-side handles.
 *
 * ep:        endpoint handle
 * fwd_ch:    [out] forward channel (server produces, client consumes)
 * rev_ch:    [out] reverse channel (client produces, server consumes)
 */
flipc2_return_t
flipc2_endpoint_accept(
    flipc2_endpoint_t   ep,
    flipc2_channel_t   *fwd_ch,
    flipc2_channel_t   *rev_ch);

/*
 * Reactor-mode event pump (single-thread server model).
 *
 * flipc2_endpoint_accept() blocks until a connect and auto-destroys a
 * client's channels on death — which races a separate per-client
 * consumer thread.  The pump lets one thread own the whole lifecycle:
 * it processes at most one control message (connect / dead-name) with a
 * bounded wait and reports it as an event, WITHOUT destroying anything.
 * The caller adds new channels to its pollset and, on FLIPC2_EP_DEAD,
 * removes them from the pollset and calls flipc2_channel_destroy itself
 * — so no channel is ever freed while another thread touches it.
 */
#define FLIPC2_EP_EVENT_NONE    0       /* timed out, nothing to do      */
#define FLIPC2_EP_EVENT_NEW     1       /* a client connected            */
#define FLIPC2_EP_EVENT_DEAD    2       /* a client died (caller frees)  */

typedef struct flipc2_ep_event {
    int                 type;           /* FLIPC2_EP_EVENT_*              */
    flipc2_channel_t    fwd_ch;         /* server→client                 */
    flipc2_channel_t    rev_ch;         /* client→server                 */
} flipc2_ep_event_t;

/*
 * Process one control message on the endpoint, waiting at most
 * timeout_ms (0 = non-blocking poll).  On return *ev describes what
 * happened.  For FLIPC2_EP_EVENT_DEAD the channels are no longer
 * registered in the endpoint but are NOT destroyed — the caller must
 * remove them from any pollset and call flipc2_channel_destroy.
 */
flipc2_return_t
flipc2_endpoint_pump(
    flipc2_endpoint_t   ep,
    uint32_t            timeout_ms,
    flipc2_ep_event_t  *ev);

/*
 * Server-side: tear down endpoint, disconnect all clients.
 *
 * Unregisters from the name server, destroys all active connections'
 * channels, and frees the endpoint handle.
 */
flipc2_return_t
flipc2_endpoint_destroy(
    flipc2_endpoint_t   ep);

/*
 * Server-side: get the endpoint's receive port.
 *
 * Useful for adding to a custom port set for multiplexed receive.  And the
 * contact port of an endpoint created without a name (#715): a server hands
 * a client a send right made from it -- in a MIG reply, as
 * MACH_MSG_TYPE_MAKE_SEND -- and only a task holding one can connect.
 */
mach_port_t
flipc2_endpoint_port(
    flipc2_endpoint_t   ep);

/*
 * Client-side: connect to a named endpoint.
 *
 * Looks up the endpoint by name via the Mach name server, then
 * executes the connection handshake.  On success, returns a
 * channel pair, each mapped by this task.
 *
 * name:           endpoint name
 * channel_size:   requested channel size (0 = use server default)
 * ring_entries:   requested ring entries (0 = use server default)
 * fwd_ch:         [out] forward channel (server→client, client consumes)
 * rev_ch:         [out] reverse channel (client→server, client produces)
 */
flipc2_return_t
flipc2_endpoint_connect(
    const char         *name,
    uint32_t            channel_size,
    uint32_t            ring_entries,
    flipc2_channel_t   *fwd_ch,
    flipc2_channel_t   *rev_ch);

/*
 * Client-side: connect to an endpoint by port (no name lookup).
 *
 * Same as flipc2_endpoint_connect but takes a send right to
 * the server's endpoint port directly.
 */
flipc2_return_t
flipc2_endpoint_connect_port(
    mach_port_t         server_port,
    uint32_t            channel_size,
    uint32_t            ring_entries,
    flipc2_channel_t   *fwd_ch,
    flipc2_channel_t   *rev_ch);

/*
 * Client-side: disconnect and detach from both channels.
 *
 * Detaches the channel pair and lets go of the connection's token.
 */
flipc2_return_t
flipc2_endpoint_disconnect(
    flipc2_channel_t    fwd_ch,
    flipc2_channel_t    rev_ch);

/* ------------------------------------------------------------------ */
/*  Buffer Group API (shared memory pool, implemented in libflipc2)    */
/* ------------------------------------------------------------------ */

/*
 * Create a buffer group with the given pool size and slot size.
 *
 * host_priv says whether the pool is to be WIRED, and it is a parameter rather
 * than something the library arranges for itself (#546).
 *
 * 🔴 It used to wire with mach_host_self() under a comment saying
 * "best-effort".  vm_wire is declared host_priv_t, mach_host_self() returns the
 * unprivileged host port, so the call was refused every single time and the
 * refusal was discarded by a (void).  FLIPC's fast-path pools have been
 * pageable for the whole life of this code and nothing said so -- a page fault
 * in the middle of a path whose entire claim is that it does not enter the
 * kernel.
 *
 * 🔑 A library cannot hold a privileged port and should not try, so the caller
 * decides and the caller is asked.  That is why this is a parameter and not a
 * flipc2_set_wiring_port() to be called first: a setter can be forgotten, and
 * a library that silently does nothing when it is forgotten is the defect this
 * replaces, not a fix for it.
 *
 *   MACH_PORT_NULL  the pool stays pageable, deliberately and on the record.
 *   a host_priv port the pool is wired, and FLIPC2_ERR_RESOURCE_SHORTAGE is
 *                   returned if it could not be -- a caller that asked for
 *                   wiring is not handed an unwired pool with a success code.
 */
flipc2_return_t
flipc2_bufgroup_create(
    mach_port_t         host_priv,
    uint32_t            pool_size,
    uint32_t            slot_size,
    flipc2_bufgroup_t  *bg);

/*
 * Destroy a buffer group and release all resources.
 */
flipc2_return_t
flipc2_bufgroup_destroy(
    flipc2_bufgroup_t   bg);

/*
 * Attach to an existing buffer group via its base address.  Its header is read
 * once and checked, as a channel's (#430).
 */
flipc2_return_t
flipc2_bufgroup_attach(
    vm_address_t        base_addr,
    flipc2_bufgroup_t  *bg);

/*
 * Attach to a buffer group mapped via vm_remap (inter-task peer), and refuse one
 * whose header says that it is larger than what was mapped.
 */
flipc2_return_t
flipc2_bufgroup_attach_remote(
    vm_address_t        base_addr,
    uint32_t            mapped_size,
    flipc2_bufgroup_t  *bg);

/*
 * Detach from a buffer group without destroying it.
 */
flipc2_return_t
flipc2_bufgroup_detach(
    flipc2_bufgroup_t   bg);

/*
 * Share a buffer group with another task via vm_remap.
 */
flipc2_return_t
flipc2_bufgroup_share(
    flipc2_bufgroup_t   bg,
    mach_port_t         target_task,
    vm_address_t       *out_addr);

/*
 * Associate a buffer group with a channel handle.
 */
void
flipc2_channel_set_bufgroup(
    flipc2_channel_t    ch,
    flipc2_bufgroup_t   bg);

#endif /* _FLIPC2_H_ */
