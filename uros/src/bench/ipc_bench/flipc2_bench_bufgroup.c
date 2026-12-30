/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * MIT License — see flipc2_bench.h
 */

/*
 * flipc2_bench_bufgroup.c — Buffer group benchmarks.
 *
 * Tests:
 *   1. alloc+free microbenchmark (CAS latency)
 *   2. Intra-task RPC with bufgroup data (alloc/fill/send/echo/free/reply)
 *   3. Inter-task RPC with bufgroup data (vm_remap shared pool)
 */

#include "flipc2_bench.h"

#include <mach.h>
#include <mach/mach_port.h>
#include <mach/mach_traps.h>
#include <mach/mach_interface.h>
#include <mach/thread_switch.h>
#include <mach/machine/thread_status.h>	/* #552: this machine's, not i386's */
#include <pthread.h>
#include <stdio.h>
#include <string.h>

/* ===================================================================
 * Echo thread for bufgroup RPC.
 *
 * Same as flipc2_echo_thread but uses flipc2_resolve_data() for
 * reading and flipc2_bufgroup_free() to release the data slot.
 * The reply goes on the channel's inline data region (offset 0)
 * since we only need to echo the payload, not allocate a new slot.
 * =================================================================== */

struct flipc2_bg_echo_args {
    flipc2_channel_t    recv_ch;
    flipc2_channel_t    send_ch;
    flipc2_bufgroup_t   bg;
    volatile int        running;
    int                 data_size;
};

static void *
flipc2_bg_echo_thread(void *arg)
{
    struct flipc2_bg_echo_args *a = (struct flipc2_bg_echo_args *)arg;
    struct flipc2_desc *d;
    struct flipc2_desc *reply;

    while (a->running) {
        d = flipc2_consume_wait(a->recv_ch, FLIPC2_BENCH_SPIN);
        if (!a->running)
            break;

        reply = flipc2_produce_reserve(a->send_ch);
        reply->opcode = d->opcode + 100;
        reply->cookie = d->cookie;
        reply->flags = 0;
        reply->status = 0;
        reply->data_offset = 0;
        reply->data_length = 0;

        if (a->data_size > 0 && (d->flags & FLIPC2_FLAG_DATA_BUFGROUP)) {
            /* Free the bufgroup slot after reading */
            flipc2_bufgroup_free(a->bg, d->data_offset);
        }

        flipc2_consume_release(a->recv_ch);
        flipc2_produce_commit(a->send_ch);
    }

    return (void *)0;
}

/* ===================================================================
 * Benchmark: alloc + free microbenchmark (single-thread, CAS latency)
 * =================================================================== */

void
bench_flipc2_bufgroup_alloc_free(void)
{
    flipc2_bufgroup_t   bg;
    flipc2_return_t     ret;
    tvalspec_t          t0, t1;
    int                 iters = 500000;
    int                 i;
    uint64_t            offset;

    ret = flipc2_bufgroup_create(flipc2_host_priv_port,
                                 FLIPC2_BENCH_BG_POOL_SIZE,
                                 FLIPC2_BENCH_BG_SLOT_SIZE, &bg);
    if (ret != FLIPC2_SUCCESS) {
        printf("  bufgroup alloc+free: create failed %d\n", ret);
        return;
    }

    /* Warmup: 10 ms and more, as what ran before this slept, and a processor
     * takes some to be at its speed again (#430). */
    for (i = 0; i < iters; i++) {
        offset = flipc2_bufgroup_alloc(bg);
        if (offset == (uint64_t)-1) {
            printf("  bufgroup alloc+free: warmup alloc failed\n");
            flipc2_bufgroup_destroy(bg);
            return;
        }
        flipc2_bufgroup_free(bg, offset);
    }

    flipc2_get_time(&t0);
    for (i = 0; i < iters; i++) {
        offset = flipc2_bufgroup_alloc(bg);
        flipc2_bufgroup_free(bg, offset);
    }
    flipc2_get_time(&t1);

    flipc2_print_result("bufgroup alloc+free",
                        flipc2_elapsed_ns(&t0, &t1), iters);

    flipc2_bufgroup_destroy(bg);
}

/* ===================================================================
 * Benchmark: intra-task RPC using buffer group for data.
 *
 * Producer allocs from bufgroup, fills slot, sends descriptor
 * with FLIPC2_FLAG_DATA_BUFGROUP.  Echo thread reads data, frees
 * the slot, and replies.
 * =================================================================== */

void
bench_flipc2_bufgroup_rpc(const char *label, int data_size, int iters)
{
    struct flipc2_pair          pair;
    flipc2_bufgroup_t           bg;
    flipc2_return_t             ret;
    struct flipc2_bg_echo_args  args;
    pthread_t                   ct;
    struct flipc2_desc          *d;
    tvalspec_t                  t0, t1;
    uint64_t                    offset;
    int                         i;

    if (flipc2_pair_create(&pair, label) != 0)
        return;

    ret = flipc2_bufgroup_create(flipc2_host_priv_port,
                                 FLIPC2_BENCH_BG_POOL_SIZE,
                                 FLIPC2_BENCH_BG_SLOT_SIZE, &bg);
    if (ret != FLIPC2_SUCCESS) {
        printf("  %s: bufgroup create failed %d\n", label, ret);
        flipc2_pair_destroy(&pair);
        return;
    }

    /* Associate bufgroup with both channel handles */
    flipc2_channel_set_bufgroup(pair.fwd_ch, bg);
    flipc2_channel_set_bufgroup(pair.fwd_peer, bg);

    /* Start echo thread */
    args.recv_ch   = pair.fwd_peer;
    args.send_ch   = pair.rev_peer;
    args.bg        = bg;
    args.running   = 1;
    args.data_size = data_size;

    pthread_create(&ct, NULL, (void *(*)(void *))flipc2_bg_echo_thread, (void *)&args);
    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

    /* Warmup */
    for (i = 0; i < FLIPC2_WARMUP_ITERS; i++) {
        offset = flipc2_bufgroup_alloc(bg);

        d = flipc2_produce_reserve(pair.fwd_ch);
        d->opcode = 1;
        d->cookie = i;
        d->flags = FLIPC2_FLAG_DATA_BUFGROUP;
        d->status = 0;
        d->data_offset = offset;
        d->data_length = data_size;
        memset(flipc2_bufgroup_data(bg, offset), 0xCC, data_size);

        flipc2_produce_commit(pair.fwd_ch);
        flipc2_consume_wait(pair.rev_ch, FLIPC2_BENCH_SPIN);
        flipc2_consume_release(pair.rev_ch);
    }

    /* Timed run */
    flipc2_get_time(&t0);
    for (i = 0; i < iters; i++) {
        offset = flipc2_bufgroup_alloc(bg);

        d = flipc2_produce_reserve(pair.fwd_ch);
        d->opcode = 1;
        d->cookie = i;
        d->flags = FLIPC2_FLAG_DATA_BUFGROUP;
        d->status = 0;
        d->data_offset = offset;
        d->data_length = data_size;
        memset(flipc2_bufgroup_data(bg, offset), 0xCC, data_size);

        flipc2_produce_commit(pair.fwd_ch);
        flipc2_consume_wait(pair.rev_ch, FLIPC2_BENCH_SPIN);
        flipc2_consume_release(pair.rev_ch);
    }
    flipc2_get_time(&t1);

    flipc2_print_result(label, flipc2_elapsed_ns(&t0, &t1), iters);

    /* Stop echo thread */
    __atomic_store_n(&args.running, 0, __ATOMIC_RELEASE);
    d = flipc2_produce_reserve(pair.fwd_ch);
    if (d) {
        d->opcode = 0xFFFF;
        d->data_offset = 0;
        d->data_length = 0;
        d->flags = 0;
        d->status = 0;
        flipc2_produce_commit(pair.fwd_ch);
    }
    pthread_join(ct, NULL);

    flipc2_bufgroup_destroy(bg);
    flipc2_pair_destroy(&pair);
}

/* ===================================================================
 * Benchmark: inter-task RPC with buffer group (vm_remap shared pool).
 *
 * Parent allocs slot from bufgroup, fills data, sends descriptor
 * with FLIPC2_FLAG_DATA_BUFGROUP to child task.  Child reads data
 * from the shared pool, frees the slot (CAS), sends null reply.
 * =================================================================== */

void
bench_flipc2_bufgroup_inter_rpc(const char *label, int data_size, int iters)
{
    flipc2_channel_t    fwd_ch, rev_ch;
    flipc2_bufgroup_t   bg;
    flipc2_return_t     ret;
    mach_port_t         child_task, child_thread;
    struct flipc2_desc  *d;
    tvalspec_t          t0, t1;
    uint64_t            offset;
    int                 i;

    /* Create channels */
    ret = flipc2_channel_create(FLIPC2_BENCH_CHAN_SIZE,
                                FLIPC2_BENCH_RING_ENTRIES,
                                &fwd_ch);
    if (ret != FLIPC2_SUCCESS) {
        printf("  %s: fwd create failed %d\n", label, ret);
        return;
    }

    ret = flipc2_channel_create(FLIPC2_BENCH_CHAN_SIZE,
                                FLIPC2_BENCH_RING_ENTRIES,
                                &rev_ch);
    if (ret != FLIPC2_SUCCESS) {
        printf("  %s: rev create failed %d\n", label, ret);
        flipc2_channel_destroy(fwd_ch);
        return;
    }

    /* Create buffer group */
    ret = flipc2_bufgroup_create(flipc2_host_priv_port,
                                 FLIPC2_BENCH_BG_POOL_SIZE,
                                 FLIPC2_BENCH_BG_SLOT_SIZE, &bg);
    if (ret != FLIPC2_SUCCESS) {
        printf("  %s: bufgroup create failed %d\n", label, ret);
        flipc2_channel_destroy(rev_ch);
        flipc2_channel_destroy(fwd_ch);
        return;
    }

    /* It answers without data: what it was sent is in the pool. */
    if (flipc2_inter_setup(fwd_ch, rev_ch, bg, 0, 0, flipc2_child_bg_echo_entry,
                           label, &child_task, &child_thread) != 0) {
        flipc2_bufgroup_destroy(bg);
        flipc2_channel_destroy(rev_ch);
        flipc2_channel_destroy(fwd_ch);
        return;
    }

    /* Warmup */
    for (i = 0; i < FLIPC2_WARMUP_ITERS; i++) {
        offset = flipc2_bufgroup_alloc(bg);

        d = flipc2_produce_reserve(fwd_ch);
        d->opcode = 1;
        d->cookie = i;
        d->flags = FLIPC2_FLAG_DATA_BUFGROUP;
        d->status = 0;
        d->data_offset = offset;
        d->data_length = data_size;
        memset(flipc2_bufgroup_data(bg, offset), 0xCC, data_size);

        flipc2_produce_commit(fwd_ch);

        flipc2_consume_wait(rev_ch, FLIPC2_BENCH_SPIN);
        flipc2_consume_release(rev_ch);
    }

    /* Timed run */
    flipc2_get_time(&t0);
    for (i = 0; i < iters; i++) {
        offset = flipc2_bufgroup_alloc(bg);

        d = flipc2_produce_reserve(fwd_ch);
        d->opcode = 1;
        d->cookie = i;
        d->flags = FLIPC2_FLAG_DATA_BUFGROUP;
        d->status = 0;
        d->data_offset = offset;
        d->data_length = data_size;
        memset(flipc2_bufgroup_data(bg, offset), 0xCC, data_size);

        flipc2_produce_commit(fwd_ch);

        /* Spin-wait for child reply with yield */
        while (flipc2_consume_peek(rev_ch) == 0)
            thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
        flipc2_consume_release(rev_ch);
    }
    flipc2_get_time(&t1);

    flipc2_print_result(label, flipc2_elapsed_ns(&t0, &t1), iters);

    /* Cleanup */
    task_terminate(child_task);
    mach_port_deallocate(mach_task_self(), child_thread);
    mach_port_deallocate(mach_task_self(), child_task);
    flipc2_bufgroup_destroy(bg);
    flipc2_channel_destroy(fwd_ch);
    flipc2_channel_destroy(rev_ch);
}
