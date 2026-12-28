/*
 * FLIPC v2 — Buffer group (shared memory pool for multi-channel data).
 *
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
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
 * libflipc2/flipc2_bufgroup.c
 *
 * Slow-path operations for buffer groups: create, destroy, attach,
 * detach, share.  The fast-path (alloc/free) is inlined in flipc2.h.
 *
 * A buffer group is a shared memory pool of fixed-size slots with a
 * lock-free LIFO free list (CAS-based, ABA-safe via tagged pointer).
 * Multiple SPSC channels can reference slots in the same pool,
 * reducing total memory usage when a server handles many clients.
 */

#include <flipc2.h>
#include <mach/mach_interface.h>
#include <mach/mach_traps.h>
#include <mach/mach_port.h>
#include <mach/mach_host.h>
#include <string.h>

/* Slots start on 8 bytes. */
static uint32_t
flipc2_bufgroup_stride(uint32_t slot_size)
{
    return (slot_size + 7) & ~7u;
}

/* And the data region after the next[] array, on 8 bytes too. */
static uint32_t
flipc2_bufgroup_data_offset(uint32_t slot_count)
{
    return (FLIPC2_BUFGROUP_HEADER_SIZE +
            slot_count * (uint32_t)sizeof(uint32_t) + 7) & ~7u;
}

/*
 * Whether a header, read into this task's own memory, says a pool that can be
 * (#430).  `mapped' is how much of it is mapped, or 0 where the caller cannot say.
 */
static flipc2_return_t
flipc2_bufgroup_check(const struct flipc2_bufgroup_header *h, uint32_t mapped)
{
    if (h->magic != FLIPC2_BUFGROUP_MAGIC ||
        h->version != FLIPC2_BUFGROUP_VERSION)
        return FLIPC2_ERR_NOT_CONNECTED;
    if (h->slot_size < FLIPC2_BUFGROUP_SLOT_SIZE_MIN ||
        h->slot_size > FLIPC2_BUFGROUP_SLOT_SIZE_MAX ||
        h->slot_stride != flipc2_bufgroup_stride(h->slot_size) ||
        h->slot_count == 0 ||
        h->slot_count > FLIPC2_BUFGROUP_POOL_SIZE_MAX / h->slot_stride)
        return FLIPC2_ERR_INVALID_ARGUMENT;
    if (h->next_offset != FLIPC2_BUFGROUP_HEADER_SIZE ||
        h->data_offset != flipc2_bufgroup_data_offset(h->slot_count) ||
        h->pool_size != h->data_offset + h->slot_count * h->slot_stride ||
        (mapped != 0 && h->pool_size > mapped))
        return FLIPC2_ERR_INVALID_ARGUMENT;
    return FLIPC2_SUCCESS;
}

/* A handle for the pool at `base', whose header `h' is, read and checked.  NULL for
 * no memory. */
static struct flipc2_bufgroup *
flipc2_bufgroup_handle(uint8_t *base, const struct flipc2_bufgroup_header *h)
{
    struct flipc2_bufgroup *bg;

    if (vm_allocate(mach_task_self(), (vm_address_t *)&bg,
                    sizeof(struct flipc2_bufgroup), TRUE) != KERN_SUCCESS)
        return (struct flipc2_bufgroup *)0;
    bg->hdr  = (struct flipc2_bufgroup_header *)base;
    bg->next = (uint32_t *)(base + h->next_offset);
    bg->data = base + h->data_offset;
    bg->pool_size   = h->pool_size;
    bg->slot_size   = h->slot_size;
    bg->slot_stride = h->slot_stride;
    bg->slot_count  = h->slot_count;
    bg->data_size   = h->slot_count * h->slot_stride;
    bg->mapped_size = 0;
    return bg;
}

/*
 * flipc2_bufgroup_create — Allocate and initialize a buffer group.
 *
 * host_priv:  a port that permits vm_wire, or MACH_PORT_NULL to leave the pool
 *             pageable on purpose.  See the contract in <flipc2.h> (#546).
 * pool_size:  requested total memory (will be rounded up as needed)
 * slot_size:  usable data bytes per slot (64..65536)
 * bg:         [out] buffer group handle
 */
flipc2_return_t
flipc2_bufgroup_create(
    mach_port_t         host_priv,
    uint32_t            pool_size,
    uint32_t            slot_size,
    flipc2_bufgroup_t  *bg_out)
{
    kern_return_t       kr;
    vm_address_t        addr;
    struct flipc2_bufgroup *bg;
    struct flipc2_bufgroup_header h;
    uint32_t            i;

    if (!bg_out)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    if (slot_size < FLIPC2_BUFGROUP_SLOT_SIZE_MIN ||
        slot_size > FLIPC2_BUFGROUP_SLOT_SIZE_MAX)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    if (pool_size < FLIPC2_BUFGROUP_POOL_SIZE_MIN ||
        pool_size > FLIPC2_BUFGROUP_POOL_SIZE_MAX)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    memset(&h, 0, sizeof h);
    h.magic       = FLIPC2_BUFGROUP_MAGIC;
    h.version     = FLIPC2_BUFGROUP_VERSION;
    h.slot_size   = slot_size;
    h.slot_stride = flipc2_bufgroup_stride(slot_size);
    h.slot_count  = pool_size / h.slot_stride;
    if (h.slot_count == 0)
        return FLIPC2_ERR_INVALID_ARGUMENT;
    h.next_offset = FLIPC2_BUFGROUP_HEADER_SIZE;
    h.data_offset = flipc2_bufgroup_data_offset(h.slot_count);
    h.pool_size   = h.data_offset + h.slot_count * h.slot_stride;
    /* Slot 0 first, version 0 */
    h.free_head   = flipc2_bufgroup_make_head(0, 0);

    /* Allocate shared memory region, which comes zeroed */
    addr = 0;
    kr = vm_allocate(mach_task_self(), &addr, h.pool_size, TRUE);
    if (kr != KERN_SUCCESS)
        return FLIPC2_ERR_RESOURCE_SHORTAGE;

    /*
     * Wire the pool if the caller supplied a port that permits it.
     *
     * ⚠️ The answer is READ.  What stood here asked with mach_host_self() --
     * the unprivileged host port, where vm_wire wants host_priv_t -- and threw
     * the refusal away behind a (void), so the pool was never once wired and
     * the comment said "best-effort" (#546).  "Best-effort" described an
     * intention; the behaviour was "never".
     */
    if (host_priv != MACH_PORT_NULL) {
        kr = vm_wire(host_priv, mach_task_self(), addr, h.pool_size,
                     VM_PROT_READ | VM_PROT_WRITE);
        if (kr != KERN_SUCCESS) {
            vm_deallocate(mach_task_self(), addr, h.pool_size);
            return FLIPC2_ERR_RESOURCE_SHORTAGE;
        }
    }

    bg = flipc2_bufgroup_handle((uint8_t *)addr, &h);
    if (!bg) {
        vm_deallocate(mach_task_self(), addr, h.pool_size);
        return FLIPC2_ERR_RESOURCE_SHORTAGE;
    }
    /* The free list: 0→1→2→...→(n-1)→NONE */
    for (i = 0; i < h.slot_count - 1; i++)
        bg->next[i] = i + 1;
    bg->next[i] = FLIPC2_BUFGROUP_SLOT_NONE;
    *bg->hdr = h;

    *bg_out = bg;
    return FLIPC2_SUCCESS;
}

/*
 * flipc2_bufgroup_destroy — Tear down and release resources.
 */
flipc2_return_t
flipc2_bufgroup_destroy(
    flipc2_bufgroup_t   bg)
{
    if (!bg || !bg->hdr)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    /* Invalidate magic so that nobody attaches to a dead pool */
    __atomic_store_n(&bg->hdr->magic, 0, __ATOMIC_RELEASE);

    /* As much as was made, by this handle and not by the header (#430) */
    vm_deallocate(mach_task_self(), (vm_address_t)bg->hdr, bg->pool_size);

    /* Free the handle */
    vm_deallocate(mach_task_self(), (vm_address_t)bg,
                  sizeof(struct flipc2_bufgroup));

    return FLIPC2_SUCCESS;
}

/* The header at `base' read once, checked as it was read, and made a handle of. */
static flipc2_return_t
flipc2_bufgroup_attach_mapped(
    vm_address_t        base,
    uint32_t            mapped,
    flipc2_bufgroup_t  *bg_out)
{
    struct flipc2_bufgroup_header h;
    const volatile uint32_t *from = (const volatile uint32_t *)base;
    uint32_t            words[sizeof h / sizeof(uint32_t)];
    flipc2_return_t     ret;
    unsigned int        i;

    if (!base || !bg_out)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    for (i = 0; i < sizeof words / sizeof words[0]; i++)
        words[i] = from[i];
    memcpy(&h, words, sizeof h);
    ret = flipc2_bufgroup_check(&h, mapped);
    if (ret != FLIPC2_SUCCESS)
        return ret;

    *bg_out = flipc2_bufgroup_handle((uint8_t *)base, &h);
    if (!*bg_out)
        return FLIPC2_ERR_RESOURCE_SHORTAGE;
    (*bg_out)->mapped_size = mapped;
    return FLIPC2_SUCCESS;
}

/*
 * flipc2_bufgroup_attach — Attach to an existing buffer group.
 */
flipc2_return_t
flipc2_bufgroup_attach(
    vm_address_t        base_addr,
    flipc2_bufgroup_t  *bg_out)
{
    return flipc2_bufgroup_attach_mapped(base_addr, 0, bg_out);
}

/*
 * flipc2_bufgroup_attach_remote — Attach with owned mapping.
 */
flipc2_return_t
flipc2_bufgroup_attach_remote(
    vm_address_t        base_addr,
    uint32_t            mapped_size,
    flipc2_bufgroup_t  *bg_out)
{
    if (mapped_size == 0)
        return FLIPC2_ERR_INVALID_ARGUMENT;
    return flipc2_bufgroup_attach_mapped(base_addr, mapped_size, bg_out);
}

/*
 * flipc2_bufgroup_detach — Detach without destroying.
 */
flipc2_return_t
flipc2_bufgroup_detach(
    flipc2_bufgroup_t   bg)
{
    if (!bg)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    /* Inter-task peer owns its mapping */
    if (bg->mapped_size > 0 && bg->hdr) {
        vm_deallocate(mach_task_self(), (vm_address_t)bg->hdr,
                      bg->mapped_size);
    }

    /* Free the handle */
    vm_deallocate(mach_task_self(), (vm_address_t)bg,
                  sizeof(struct flipc2_bufgroup));

    return FLIPC2_SUCCESS;
}

/*
 * flipc2_bufgroup_share — Map buffer group into another task.
 */
flipc2_return_t
flipc2_bufgroup_share(
    flipc2_bufgroup_t   bg,
    mach_port_t         target_task,
    vm_address_t       *out_addr)
{
    kern_return_t   kr;
    vm_address_t    target_addr;
    vm_prot_t       cur_prot, max_prot;

    if (!bg || !bg->hdr || !out_addr)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    if (target_task == MACH_PORT_NULL)
        return FLIPC2_ERR_INVALID_ARGUMENT;

    target_addr = 0;
    kr = vm_remap(target_task,
                  &target_addr,
                  bg->pool_size,
                  0,
                  TRUE,
                  mach_task_self(),
                  (vm_address_t)bg->hdr,
                  FALSE,
                  &cur_prot,
                  &max_prot,
                  VM_INHERIT_SHARE);
    if (kr != KERN_SUCCESS)
        return FLIPC2_ERR_MAP_FAILED;

    if (!(cur_prot & VM_PROT_READ) || !(cur_prot & VM_PROT_WRITE)) {
        vm_deallocate(target_task, target_addr, bg->pool_size);
        return FLIPC2_ERR_MAP_FAILED;
    }

    *out_addr = target_addr;
    return FLIPC2_SUCCESS;
}

/*
 * flipc2_channel_set_bufgroup — Associate a buffer group with a channel.
 */
void
flipc2_channel_set_bufgroup(
    flipc2_channel_t    ch,
    flipc2_bufgroup_t   bg)
{
    ch->bufgroup = bg;
}
