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

/*
 * libflipc2/flipc2_channel.c
 *
 * Channel setup (slow path): create, accept, destroy.
 *
 * Sharing model:
 *   - channel_create() allocates and initializes the shared region
 *   - For intra-task (threads): both producer and consumer call
 *     flipc2_channel_attach() with the same base address
 *   - For inter-task (parent/child): the child inherits the VM mapping
 *     and attaches with the inherited address
 *   - For inter-task (unrelated): the creator makes a memory entry for the
 *     peer's role, and the peer maps it (#911)
 *   - Who waits sleeps on the index that the other moves (#324): there is no
 *     port to share
 */

#include <flipc2.h>
#include <mach/mach_interface.h>
#include <mach/mach_traps.h>
#include <mach/mach_port.h>
#include <mach/mach_host.h>	/* urmach_make_memory_entry() (#911) */
#include <mach/host_info.h>
#include <mach_init.h>		/* vm_page_size (#911) */
#include <string.h>

static int
is_power_of_2(uint32_t n)
{
    return n != 0 && (n & (n - 1)) == 0;
}

/* The offset of the ring, by layout. */
static uint32_t
flipc2_ring_offset(uint32_t layout)
{
    return layout == FLIPC2_LAYOUT_ISOLATED ? FLIPC2_ISO_RING_OFFSET
                                            : FLIPC2_HEADER_SIZE;
}

/*
 * Whether a header, read into this task's own memory, says a channel that can be.
 * `mapped' is how much of it is mapped, or 0 where the caller cannot say.
 */
static flipc2_return_t
flipc2_header_check(const struct flipc2_channel_header *h, uint32_t mapped)
{
    if (h->magic != FLIPC2_MAGIC || h->version != FLIPC2_VERSION)
        return FLIPC2_ERR_NOT_CONNECTED;
    if (h->layout_flags != FLIPC2_LAYOUT_FLAT &&
        h->layout_flags != FLIPC2_LAYOUT_ISOLATED)
        return FLIPC2_ERR_INVALID_ARGUMENT;
    if (h->desc_size != FLIPC2_DESC_SIZE ||
        !is_power_of_2(h->ring_entries) ||
        h->ring_entries < FLIPC2_RING_ENTRIES_MIN ||
        h->ring_entries > FLIPC2_RING_ENTRIES_MAX ||
        h->ring_mask != h->ring_entries - 1)
        return FLIPC2_ERR_INVALID_ARGUMENT;
    if (h->channel_size < FLIPC2_CHANNEL_SIZE_MIN ||
        h->channel_size > FLIPC2_CHANNEL_SIZE_MAX ||
        (mapped != 0 && h->channel_size > mapped))
        return FLIPC2_ERR_INVALID_ARGUMENT;
    if (h->ring_offset != flipc2_ring_offset(h->layout_flags) ||
        h->data_offset != h->ring_offset + h->ring_entries * FLIPC2_DESC_SIZE ||
        h->data_offset > h->channel_size ||
        h->data_size != h->channel_size - h->data_offset ||
        (h->layout_flags == FLIPC2_LAYOUT_ISOLATED &&
         h->channel_size < FLIPC2_CHANNEL_SIZE_MIN_ISOLATED))
        return FLIPC2_ERR_INVALID_ARGUMENT;
    return FLIPC2_SUCCESS;
}

/*
 * What flipc2_looks() holds a wait to: as many looks as it is given, or none where
 * there is one processor, as libpthreads' locks do.  Asked of the kernel once; two
 * threads that ask at once hear the same.
 */
static uint32_t
flipc2_most_looks(void)
{
    static uint32_t processors;
    host_basic_info_data_t hi;
    mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
    mach_port_t host;

    if (processors == 0) {
        host = mach_host_self();
        processors = host_info(host, HOST_BASIC_INFO, (host_info_t)&hi, &count)
                     == KERN_SUCCESS && hi.avail_cpus > 1 ? 2 : 1;
        (void)mach_port_deallocate(mach_task_self(), host);
    }
    return processors > 1 ? (uint32_t)-1 : 0;
}

/*
 * A handle for the channel at `base', whose header `h' is, read and checked.  NULL
 * for no memory.
 */
static struct flipc2_channel *
flipc2_handle(uint8_t *base, const struct flipc2_channel_header *h)
{
    struct flipc2_channel *ch;

    if (vm_allocate(mach_task_self(), (vm_address_t *)&ch,
                    sizeof(struct flipc2_channel), TRUE) != KERN_SUCCESS)
        return (struct flipc2_channel *)0;

    ch->hdr  = (struct flipc2_channel_header *)base;
    ch->ring = (struct flipc2_desc *)(base + h->ring_offset);
    ch->data = base + h->data_offset;
    if (h->layout_flags == FLIPC2_LAYOUT_ISOLATED) {
        ch->prod = (struct flipc2_producer *)(base + FLIPC2_ISO_PROD_OFFSET);
        ch->cons = (struct flipc2_consumer *)(base + FLIPC2_ISO_CONS_OFFSET);
    } else {
        ch->prod = (struct flipc2_producer *)(base + FLIPC2_FLAT_PROD_OFFSET);
        ch->cons = (struct flipc2_consumer *)(base + FLIPC2_FLAT_CONS_OFFSET);
    }
    ch->channel_size = h->channel_size;
    ch->ring_entries = h->ring_entries;
    ch->ring_mask    = h->ring_mask;
    ch->data_size    = h->data_size;
    /* A full ring to the one and an empty one to the other, whatever this handle
     * is for, so that it looks before it says anything (#430).  They began at 0,
     * and where the channel's indices had just come round 2^32, or were about to,
     * there was room that was not and descriptors that nobody had written. */
    ch->cached_cons_head = ch->prod->tail - h->ring_entries;
    ch->cached_prod_tail = ch->cons->head;
    ch->spurious_wakeups = 0;
    ch->most_looks  = flipc2_most_looks();
    ch->mapped_size = 0;
    ch->conn_token  = MACH_PORT_NULL;
    ch->bufgroup    = (struct flipc2_bufgroup *)0;
    return ch;
}

/*
 * flipc2_channel_create_ex — Allocate and initialize a new channel with flags.
 *
 * When FLIPC2_CREATE_ISOLATED is set, the channel header is split across
 * page-aligned sections so that vm_protect can enforce per-role protections.
 */
flipc2_return_t
flipc2_channel_create_ex(
    uint32_t            channel_size,
    uint32_t            ring_entries,
    uint32_t            flags,
    flipc2_channel_t   *channel)
{
    struct flipc2_channel_header h;
    struct flipc2_channel *ch;
    vm_address_t        addr = 0;

    if (!channel)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    if (channel_size < FLIPC2_CHANNEL_SIZE_MIN ||
        channel_size > FLIPC2_CHANNEL_SIZE_MAX)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    if (!is_power_of_2(ring_entries) ||
        ring_entries < FLIPC2_RING_ENTRIES_MIN ||
        ring_entries > FLIPC2_RING_ENTRIES_MAX)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    memset(&h, 0, sizeof h);
    h.magic        = FLIPC2_MAGIC;
    h.version      = FLIPC2_VERSION;
    h.layout_flags = (flags & FLIPC2_CREATE_ISOLATED) ? FLIPC2_LAYOUT_ISOLATED
                                                      : FLIPC2_LAYOUT_FLAT;
    h.channel_size = channel_size;
    h.ring_offset  = flipc2_ring_offset(h.layout_flags);
    h.ring_entries = ring_entries;
    h.ring_mask    = ring_entries - 1;
    h.data_offset  = h.ring_offset + ring_entries * FLIPC2_DESC_SIZE;
    h.desc_size    = FLIPC2_DESC_SIZE;
    if (channel_size < h.data_offset ||
        (h.layout_flags == FLIPC2_LAYOUT_ISOLATED &&
         channel_size < FLIPC2_CHANNEL_SIZE_MIN_ISOLATED))
        return FLIPC2_ERR_SIZE_ALIGNMENT;
    h.data_size    = channel_size - h.data_offset;

    /* The shared region, which comes zeroed: both indices at 0, nobody asleep. */
    if (vm_allocate(mach_task_self(), &addr, channel_size, TRUE)
        != KERN_SUCCESS)
        return FLIPC2_ERR_RESOURCE_SHORTAGE;
    ch = flipc2_handle((uint8_t *)addr, &h);
    if (!ch) {
        (void)vm_deallocate(mach_task_self(), addr, channel_size);
        return FLIPC2_ERR_RESOURCE_SHORTAGE;
    }
    *ch->hdr = h;
    ch->cons->wakeup_thresh = 1;        /* #124: woken by any descriptor */

    *channel = ch;
    return FLIPC2_SUCCESS;
}

/*
 * flipc2_channel_create — Allocate and initialize a new channel.
 *
 * Default is isolated layout (page-aligned sections).
 * Use flipc2_channel_create_ex with FLIPC2_CREATE_FLAT for flat layout.
 */
flipc2_return_t
flipc2_channel_create(
    uint32_t            channel_size,
    uint32_t            ring_entries,
    flipc2_channel_t   *channel)
{
    if (channel_size < FLIPC2_CHANNEL_SIZE_MIN_ISOLATED)
        channel_size = FLIPC2_CHANNEL_SIZE_MIN_ISOLATED;
    return flipc2_channel_create_ex(channel_size, ring_entries,
                                    FLIPC2_CREATE_ISOLATED, channel);
}

/*
 * The header at `base' read once, checked as it was read, and made a handle of
 * (#928): the peer may write it all the while, and what it says after that is
 * nothing to this handle.
 */
static flipc2_return_t
flipc2_attach(
    vm_address_t        base,
    uint32_t            mapped,
    flipc2_channel_t   *channel)
{
    struct flipc2_channel_header h;
    const volatile uint32_t *from = (const volatile uint32_t *)base;
    uint32_t            words[sizeof h / sizeof(uint32_t)];
    flipc2_return_t     ret;
    unsigned int        i;

    if (!base || !channel)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    for (i = 0; i < sizeof words / sizeof words[0]; i++)
        words[i] = from[i];
    memcpy(&h, words, sizeof h);
    ret = flipc2_header_check(&h, mapped);
    if (ret != FLIPC2_SUCCESS)
        return ret;

    *channel = flipc2_handle((uint8_t *)base, &h);
    if (!*channel)
        return FLIPC2_ERR_RESOURCE_SHORTAGE;
    (*channel)->mapped_size = mapped;
    return FLIPC2_SUCCESS;
}

/*
 * flipc2_channel_attach — Attach to an existing channel via its base address.
 *
 * Used by:
 *   - Intra-task: another thread in the same task
 *   - Inter-task: child task that inherited the VM mapping
 */
flipc2_return_t
flipc2_channel_attach(
    vm_address_t        base_addr,
    flipc2_channel_t   *channel)
{
    return flipc2_attach(base_addr, 0, channel);
}

/*
 * flipc2_channel_destroy — Tear down channel and release resources.
 *
 * Only the creator should call this.  Peers should call
 * flipc2_channel_detach() instead.
 */
flipc2_return_t
flipc2_channel_destroy(
    flipc2_channel_t    channel)
{
    if (!channel || !channel->hdr)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    /* Invalidate magic so that nobody attaches to a dead channel */
    __atomic_store_n(&channel->hdr->magic, 0, __ATOMIC_RELEASE);

    /* 🔴 Unmap as much as was made, by this handle (#430).  The size was read
     * from the header, which the peer of a flat channel writes: it could have
     * this task unmap what lies past the channel. */
    vm_deallocate(mach_task_self(), (vm_address_t)channel->hdr,
                  channel->channel_size);

    /* Free the handle */
    vm_deallocate(mach_task_self(), (vm_address_t)channel,
                  sizeof(struct flipc2_channel));

    return FLIPC2_SUCCESS;
}

/*
 * flipc2_channel_detach — Detach from a channel without destroying it.
 *
 * Peers (non-creators) call this to free their local handle.
 * If the handle was created by flipc2_channel_attach_remote(), the
 * shared memory is also unmapped (mapped_size > 0).
 * For intra-task peers (mapped_size == 0), only the handle is freed.
 */
flipc2_return_t
flipc2_channel_detach(
    flipc2_channel_t    channel)
{
    if (!channel)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    /* Inter-task peer owns its mapping — unmap on detach */
    if (channel->mapped_size > 0 && channel->hdr) {
        vm_deallocate(mach_task_self(), (vm_address_t)channel->hdr,
                      channel->mapped_size);
    }

    /* Free the handle */
    vm_deallocate(mach_task_self(), (vm_address_t)channel,
                  sizeof(struct flipc2_channel));

    return FLIPC2_SUCCESS;
}

/*
 * flipc2_channel_attach_remote — Attach for inter-task peers with owned mapping.
 *
 * Like flipc2_channel_attach, for a peer that has a mapping of its own of
 * mapped_size bytes: flipc2_channel_detach() will vm_deallocate it, and a header
 * that says that the channel is larger is refused (#928).
 */
flipc2_return_t
flipc2_channel_attach_remote(
    vm_address_t        base_addr,
    uint32_t            mapped_size,
    flipc2_channel_t   *channel)
{
    if (mapped_size == 0)
        return FLIPC2_ERR_INVALID_ARGUMENT;
    return flipc2_attach(base_addr, mapped_size, channel);
}

/*
 * flipc2_channel_map_pages — Map producer pages into consumer (stub).
 *
 * TODO: implement when data plane zero-copy is needed (phase 6).
 */
flipc2_return_t
flipc2_channel_map_pages(
    flipc2_channel_t    channel,
    vm_offset_t         source_addr,
    vm_size_t           size,
    uint64_t           *region_id)
{
    (void)channel;
    (void)source_addr;
    (void)size;
    (void)region_id;
    return FLIPC2_ERR_INVALID_ARGUMENT;
}

/*
 * flipc2_channel_share — Map a channel into another task via vm_remap.
 *
 * Creates a true shared memory mapping (not COW) of the channel's
 * entire region in the target task.  After this call, both the creator
 * and the target task read/write the same physical pages.
 *
 * The target task can then call flipc2_channel_attach() with the
 * returned address to get a local handle.
 */
flipc2_return_t
flipc2_channel_share(
    flipc2_channel_t    channel,
    mach_port_t         target_task,
    vm_address_t       *out_addr)
{
    kern_return_t   kr;
    vm_address_t    target_addr;
    vm_prot_t       cur_prot, max_prot;

    if (!channel || !channel->hdr || !out_addr)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    if (target_task == MACH_PORT_NULL)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    target_addr = 0;
    kr = vm_remap(target_task,
                  &target_addr,
                  channel->channel_size,
                  0,             /* mask */
                  TRUE,          /* anywhere */
                  mach_task_self(),
                  (vm_address_t)channel->hdr,
                  FALSE,         /* copy=FALSE: true shared memory */
                  &cur_prot,
                  &max_prot,
                  VM_INHERIT_SHARE);
    if (kr != KERN_SUCCESS)
        return FLIPC2_ERR_MAP_FAILED;

    /* Verify the mapping has the protections we need */
    if (!(cur_prot & VM_PROT_READ) || !(cur_prot & VM_PROT_WRITE)) {
        vm_deallocate(target_task, target_addr, channel->channel_size);
        return FLIPC2_ERR_MAP_FAILED;
    }

    *out_addr = target_addr;
    return FLIPC2_SUCCESS;
}

/* By where this handle has the producer's part, and not by the header. */
static int
flipc2_is_isolated(const struct flipc2_channel *channel)
{
    return (uint8_t *)channel->prod ==
           (uint8_t *)channel->hdr + FLIPC2_ISO_PROD_OFFSET;
}

/*
 * What a peer in `role' may do to each section of an isolated channel: the
 * constants page is read-only for both, a producer writes its own page and
 * the ring and only reads the consumer's page, and a consumer the other way
 * round.  The one table flipc2_channel_share_isolated() and
 * flipc2_channel_make_entry() both read (#911).
 */
static void
flipc2_role_protections(
    uint32_t            role,
    vm_prot_t          *prod_prot,
    vm_prot_t          *cons_prot,
    vm_prot_t          *ring_prot)
{
    if (role == FLIPC2_ROLE_PRODUCER) {
        *prod_prot = VM_PROT_READ | VM_PROT_WRITE;
        *cons_prot = VM_PROT_READ;
        *ring_prot = VM_PROT_READ | VM_PROT_WRITE;
    } else {
        *prod_prot = VM_PROT_READ;
        *cons_prot = VM_PROT_READ | VM_PROT_WRITE;
        *ring_prot = VM_PROT_READ;
    }
}

/*
 * flipc2_channel_share_isolated — Share with per-role page protections.
 *
 * Maps the entire channel into target_task (one vm_remap for contiguous
 * mapping), then applies vm_protect per section:
 *   - Constants page (page 0): VM_PROT_READ
 *   - Producer page (page 1): RW for producer, RO for consumer
 *   - Consumer page (page 2): RO for producer, RW for consumer
 *   - Ring + data (page 3+):  RW for producer, RO for consumer
 *
 * Requires the channel was created with FLIPC2_CREATE_ISOLATED.
 */
flipc2_return_t
flipc2_channel_share_isolated(
    flipc2_channel_t    channel,
    mach_port_t         target_task,
    uint32_t            target_role,
    vm_address_t       *out_addr)
{
    flipc2_return_t ret;
    kern_return_t   kr;
    vm_address_t    base;
    uint32_t        cs;
    vm_prot_t       prod_prot, cons_prot, ring_prot;

    if (!channel || !channel->hdr || !out_addr)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    if (!flipc2_is_isolated(channel))
        return FLIPC2_ERR_INVALID_ARGUMENT;

    if (target_role != FLIPC2_ROLE_PRODUCER &&
        target_role != FLIPC2_ROLE_CONSUMER)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    /* First, map the entire channel (full RW) */
    ret = flipc2_channel_share(channel, target_task, &base);
    if (ret != FLIPC2_SUCCESS)
        return ret;

    cs = channel->channel_size;

    /* Determine protections based on role */
    flipc2_role_protections(target_role, &prod_prot, &cons_prot, &ring_prot);

    /* Constants page (page 0): read-only for both */
    kr = vm_protect(target_task,
                    base + FLIPC2_ISO_CONST_OFFSET,
                    4096, FALSE, VM_PROT_READ);
    if (kr != KERN_SUCCESS) {
        vm_deallocate(target_task, base, cs);
        return FLIPC2_ERR_MAP_FAILED;
    }

    /* Producer page (page 1) */
    kr = vm_protect(target_task,
                    base + FLIPC2_ISO_PROD_OFFSET,
                    4096, FALSE, prod_prot);
    if (kr != KERN_SUCCESS) {
        vm_deallocate(target_task, base, cs);
        return FLIPC2_ERR_MAP_FAILED;
    }

    /* Consumer page (page 2) */
    kr = vm_protect(target_task,
                    base + FLIPC2_ISO_CONS_OFFSET,
                    4096, FALSE, cons_prot);
    if (kr != KERN_SUCCESS) {
        vm_deallocate(target_task, base, cs);
        return FLIPC2_ERR_MAP_FAILED;
    }

    /* Ring + data (page 3 to end) */
    kr = vm_protect(target_task,
                    base + FLIPC2_ISO_RING_OFFSET,
                    cs - FLIPC2_ISO_RING_OFFSET,
                    FALSE, ring_prot);
    if (kr != KERN_SUCCESS) {
        vm_deallocate(target_task, base, cs);
        return FLIPC2_ERR_MAP_FAILED;
    }

    *out_addr = base;
    return FLIPC2_SUCCESS;
}

/*
 * flipc2_channel_make_entry — a memory entry for a channel this task made
 * (#911), for a peer in `role' to map into itself.
 *
 * flipc2_channel_share() maps into the peer, and takes the peer's task port
 * to do it: whoever shares holds the whole peer.  An entry goes the other
 * way.  The peer maps it with vm_map() and nobody holds anybody's task; and
 * the entry carries the most the peer may have on each section, so an
 * isolated channel's sections hold even against a peer that would vm_protect()
 * them up, which the current protections share_isolated() sets never could.
 * A flat channel is one read-write segment: both sides write its one header.
 *
 * `size' is the size the channel was made with, not the header's: the header
 * is in memory the peer will write.
 */
flipc2_return_t
flipc2_channel_make_entry(
    flipc2_channel_t    channel,
    uint32_t            size,
    uint32_t            role,
    mach_port_t        *entry)
{
    urmach_memory_entry_ends_t  ends;
    urmach_memory_entry_prots_t prots;
    vm_size_t                   span;
    natural_t                   n, i;
    vm_prot_t                   prod_prot, cons_prot, ring_prot;
    kern_return_t               kr;

    if (!channel || !channel->hdr || !entry)
        return FLIPC2_ERR_INVALID_ARGUMENT;
    if (role != FLIPC2_ROLE_PRODUCER && role != FLIPC2_ROLE_CONSUMER)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    span = ((vm_size_t)size + vm_page_size - 1) & ~(vm_page_size - 1);
    for (i = 0; i < URMACH_MEMORY_ENTRY_SEGMENTS_MAX; i++) {
        ends[i] = 0;
        prots[i] = VM_PROT_NONE;
    }
    if (flipc2_is_isolated(channel)) {
        if (span <= FLIPC2_ISO_RING_OFFSET)
            return FLIPC2_ERR_INVALID_ARGUMENT;
        flipc2_role_protections(role, &prod_prot, &cons_prot, &ring_prot);
        ends[0] = FLIPC2_ISO_PROD_OFFSET;   prots[0] = VM_PROT_READ;
        ends[1] = FLIPC2_ISO_CONS_OFFSET;   prots[1] = prod_prot;
        ends[2] = FLIPC2_ISO_RING_OFFSET;   prots[2] = cons_prot;
        ends[3] = span;                     prots[3] = ring_prot;
        n = 4;
    } else {
        ends[0] = span;
        prots[0] = VM_PROT_READ | VM_PROT_WRITE;
        n = 1;
    }

    kr = urmach_make_memory_entry(mach_task_self(),
                                  (vm_address_t)channel->hdr, span,
                                  ends, prots, n, entry);
    return (kr == KERN_SUCCESS) ? FLIPC2_SUCCESS : FLIPC2_ERR_MAP_FAILED;
}

/*
 * flipc2_channel_set_wakeup_threshold (#124) — configure how many
 * pending descriptors the producer must accumulate before signalling
 * a sleeping consumer.  Default is 1 (current behaviour, wake on
 * every commit).  Higher values trade wake latency for throughput:
 * good for bulk I/O where the producer commits in bursts.  Callers
 * that raise the threshold above 1 SHOULD pair the consumer with
 * flipc2_consume_wait_timed so the consumer eventually drains a
 * short tail-batch the threshold suppresses.
 *
 * thresh = 0 is treated as 1.  It is among what the consumer writes, and is the
 * consumer's to call: the producer of an isolated channel cannot write there.
 */
void
flipc2_channel_set_wakeup_threshold(flipc2_channel_t ch, uint32_t thresh)
{
    if (thresh == 0)
        thresh = 1;
    ch->cons->wakeup_thresh = thresh;
}

/* The consumer is counted asleep, and what it was told is as it was left there. */
static int
flipc2_to_rouse(flipc2_channel_t ch, const volatile uint32_t *word)
{
    return __atomic_load_n(word, __ATOMIC_SEQ_CST) != 0 &&
           __atomic_load_n(&ch->cons->sleepers, __ATOMIC_SEQ_CST) != 0;
}

/*
 * flipc2_rouse_consumer (#965).  The consumer says that it sleeps, then looks at the
 * word; the caller has set the word, and looks here whether it sleeps.  So it saw the
 * word, or it is counted: asleep, or on its way there, where a wake does nothing yet.
 * It is woken until it is not counted any more, and is given a moment in between, since
 * it may be waiting for this processor.
 *
 * 🔴 OR UNTIL IT HAS TAKEN THE WORD: it may have done all that it was told, and sleep
 * again for its peer, by the time that this looks.  Woken then, it would find nothing,
 * time after time, and hold its peer to account for that.
 */
void
flipc2_rouse_consumer(flipc2_channel_t ch, const volatile uint32_t *word)
{
    unsigned int nothing = 0;

    while (flipc2_to_rouse(ch, word)) {
        (void)FLIPC2_FUTEX_WAKE(&ch->prod->tail, FLIPC2_ALL);
        if (flipc2_to_rouse(ch, word))
            (void)urmach_futex(&nothing, URMACH_FUTEX_WAIT |
                               URMACH_FUTEX_PRIVATE, 0, 1, (unsigned int *)0);
    }
}
