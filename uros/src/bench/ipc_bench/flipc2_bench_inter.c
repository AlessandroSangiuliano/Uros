/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * MIT License — see flipc2_bench.h
 */

/*
 * flipc2_bench_inter.c — Inter-task FLIPC v2 benchmarks.
 *
 * Two separate tasks communicating via FLIPC v2 shared memory (vm_remap),
 * like ext2_server ↔ ahci_driver in production.
 *
 * Includes:
 *   - Child echo entries (single + batch)
 *   - Setup / cleanup helpers
 *   - Inter-task RPC benchmark
 *   - Inter-task batch throughput benchmark
 */

#include "flipc2_bench.h"
#include <mach.h>
#include <mach/mach_port.h>
#include <mach/mach_traps.h>
#include <mach/mach_interface.h>
#include <mach/thread_switch.h>
#include <mach/machine/thread_status.h>	/* #552: this machine's, not i386's */
#include <mach/urmach_futex.h>		/* #324 futex inter-task variant */
#include <stdio.h>
#include <string.h>

/*
 * Every child entry below starts with mach_task_self_init().  The child runs a
 * raw thread in a task that inherited the parent's memory, libmach's state
 * included: the parent's task port name, its reply port, and the hand-over to
 * libpthreads, whose pthread_self() on the child's raw stack is garbage.
 * mach_task_self_init() gives the child the task's own state before any RPC
 * (#645); the parent used to write libpthreads' _mig_multithreaded to 0 in the
 * child with vm_write instead.
 */

/* ===================================================================
 * Shared child args (inherited via task_create + patched via vm_write)
 * =================================================================== */

volatile struct flipc2_child_args flipc2_child_args_storage;
uint32_t flipc2_child_looks = FLIPC2_BENCH_SPIN;

/* ===================================================================
 * The children: each attaches to the two channels through the library, as any
 * peer in another task does, and answers with its functions.  Until #430 they had
 * the ring's protocol written out a second time, by offsets that the parent sent.
 * No stdio and no pthreads: mach_task_self_init() is all that the library's own
 * calls need.
 * =================================================================== */

static void
flipc2_child_attach(flipc2_channel_t *fwd, flipc2_channel_t *rev)
{
    mach_task_self_init();
    if (flipc2_channel_attach(flipc2_child_args_storage.fwd_base, fwd)
        != FLIPC2_SUCCESS ||
        flipc2_channel_attach(flipc2_child_args_storage.rev_base, rev)
        != FLIPC2_SUCCESS)
        (void)task_terminate(mach_task_self());
}

/* The answer to `d' in `reply': its data copied, or none. */
static void
flipc2_child_answer(flipc2_channel_t fwd, flipc2_channel_t rev,
                    const struct flipc2_desc *d, struct flipc2_desc *reply)
{
    int with_data = flipc2_child_args_storage.data_size > 0;

    reply->opcode = d->opcode + 100;
    reply->cookie = d->cookie;
    reply->flags = 0;
    reply->status = 0;
    reply->data_offset = with_data ? d->data_offset : 0;
    reply->data_length = with_data ? d->data_length : 0;
    if (with_data && d->data_length > 0)
        memcpy(flipc2_data_ptr(rev, d->data_offset),
               flipc2_data_ptr(fwd, d->data_offset), (size_t)d->data_length);
}

void __attribute__((noreturn, used))
flipc2_child_echo_entry(void)
{
    flipc2_channel_t    fwd, rev;
    struct flipc2_desc *d;

    flipc2_child_attach(&fwd, &rev);
    for (;;) {
        d = flipc2_consume_wait(fwd, flipc2_child_args_storage.looks);
        flipc2_child_answer(fwd, rev, d, flipc2_produce_reserve(rev));
        flipc2_consume_release(fwd);
        flipc2_produce_commit(rev);
    }
}

/* ===================================================================
 * Child echo (#324 futex): the same, but the wake of the parent and the wait for
 * the next request are one trap, urmach_futex's hand-off.  SHARED keying (no
 * URMACH_FUTEX_PRIVATE): the channel is vm_remap'd, so the kernel keys on
 * (vm_object,offset) — parent and child resolve their different vaddrs to
 * the same futex.
 * =================================================================== */

void __attribute__((noreturn, used))
flipc2_child_echo_futex_entry(void)
{
    flipc2_channel_t    fwd, rev;
    struct flipc2_desc *d;
    uint32_t            head, tail;

    flipc2_child_attach(&fwd, &rev);
    /* The very first request: nobody to wake yet. */
    d = flipc2_consume_wait(fwd, FLIPC2_BENCH_SPIN);

    for (;;) {
        flipc2_child_answer(fwd, rev, d, flipc2_produce_reserve(rev));

        head = fwd->cons->head + 1;
        tail = rev->prod->tail + 1;
        __atomic_store_n(&fwd->cons->head, head, __ATOMIC_RELEASE);
        __atomic_store_n(&rev->prod->tail, tail, __ATOMIC_RELEASE);

        /* Wake the parent (parked on the reply's tail) and block until the
         * next request lands — direct hand-off. */
        while ((d = flipc2_consume_peek(fwd)) == 0)
            urmach_futex((unsigned int *)(uintptr_t)&fwd->prod->tail,
                         URMACH_FUTEX_WAKE_WAIT, head, 0,
                         (unsigned int *)(uintptr_t)&rev->prod->tail);
    }
}

/* ===================================================================
 * Child batch echo: waits for batch, processes all available,
 * replies in batch, signals once.
 * =================================================================== */

void __attribute__((noreturn, used))
flipc2_child_batch_echo_entry(void)
{
    flipc2_channel_t    fwd, rev;
    uint32_t            avail, j;

    flipc2_child_attach(&fwd, &rev);
    for (;;) {
        (void)flipc2_consume_wait(fwd, FLIPC2_BENCH_SPIN);
        avail = flipc2_available(fwd);
        for (j = 0; j < avail; j++)
            flipc2_child_answer(fwd, rev, flipc2_slot(fwd, fwd->cons->head + j),
                                flipc2_slot(rev, rev->prod->tail + j));
        flipc2_consume_release_n(fwd, avail);
        flipc2_produce_commit_n(rev, avail);
    }
}

/* ===================================================================
 * Child echo with buffer group: reads data from shared bufgroup pool,
 * frees the slot, sends null reply.
 * =================================================================== */

void __attribute__((noreturn, used))
flipc2_child_bg_echo_entry(void)
{
    flipc2_channel_t    fwd, rev;
    flipc2_bufgroup_t   bg;
    struct flipc2_desc *d;

    flipc2_child_attach(&fwd, &rev);
    if (flipc2_bufgroup_attach(flipc2_child_args_storage.bg_base, &bg)
        != FLIPC2_SUCCESS)
        (void)task_terminate(mach_task_self());

    for (;;) {
        d = flipc2_consume_wait(fwd, FLIPC2_BENCH_SPIN);
        /* Touch the memory, so that the benchmark measures a real access and
         * not only a descriptor passed on. */
        if (d->flags & FLIPC2_FLAG_DATA_BUFGROUP) {
            volatile uint8_t *data = (volatile uint8_t *)
                flipc2_bufgroup_data_safe(bg, d->data_offset, 1);

            if (data)
                (void)*data;
            (void)flipc2_bufgroup_free(bg, d->data_offset);
        }
        flipc2_child_answer(fwd, rev, d, flipc2_produce_reserve(rev));
        flipc2_consume_release(fwd);
        flipc2_produce_commit(rev);
    }
}

/* ===================================================================
 * Setup child task with vm_remap'd channels: whole, or each with what the
 * child's role allows where they are isolated.
 * Returns 0 on success and fills child_task/child_thread.
 * On failure returns -1, and the channels are the caller's still.
 * =================================================================== */

int
flipc2_inter_setup(flipc2_channel_t fwd_ch, flipc2_channel_t rev_ch,
                   flipc2_bufgroup_t bg, int by_role,
                   int data_size, void (*child_entry)(void),
                   const char *label,
                   mach_port_t *out_task, mach_port_t *out_thread)
{
    struct flipc2_child_args args;
    kern_return_t       kr;
    flipc2_return_t     ret;
    mach_port_t         child_task, child_thread;
    vm_offset_t         child_stack = 0;

    memset(&args, 0, sizeof args);
    args.data_size = data_size;
    args.looks = flipc2_child_looks;

    kr = task_create(mach_task_self(),
                     (ledger_port_array_t)0, 0,
                     TRUE, &child_task);
    if (kr) {
        printf("  %s: task_create failed %d\n", label, kr);
        return -1;
    }

    /* The child consumes the forward channel and produces the reverse one. */
    if (by_role) {
        ret = flipc2_channel_share_isolated(fwd_ch, child_task,
                                            FLIPC2_ROLE_CONSUMER,
                                            &args.fwd_base);
        if (ret == FLIPC2_SUCCESS)
            ret = flipc2_channel_share_isolated(rev_ch, child_task,
                                                FLIPC2_ROLE_PRODUCER,
                                                &args.rev_base);
    } else {
        ret = flipc2_channel_share(fwd_ch, child_task, &args.fwd_base);
        if (ret == FLIPC2_SUCCESS)
            ret = flipc2_channel_share(rev_ch, child_task, &args.rev_base);
    }
    if (ret == FLIPC2_SUCCESS && bg)
        ret = flipc2_bufgroup_share(bg, child_task, &args.bg_base);
    if (ret != FLIPC2_SUCCESS) {
        printf("  %s: sharing with the child failed %d\n", label, ret);
        task_terminate(child_task);
        return -1;
    }

    /* The child's copy of the arguments, with its own addresses. */
    kr = vm_write(child_task, (vm_address_t)&flipc2_child_args_storage,
                  (vm_address_t)&args, sizeof(args));
    if (kr == KERN_SUCCESS)
        kr = vm_allocate(child_task, &child_stack, FLIPC2_CHILD_STACK_SIZE,
                         TRUE);
    if (kr == KERN_SUCCESS)
        kr = thread_create(child_task, &child_thread);
    if (kr != KERN_SUCCESS) {
        printf("  %s: the child was not made %d\n", label, kr);
        task_terminate(child_task);
        return -1;
    }
    kr = bench_child_thread_start(child_thread, child_entry,
                                  child_stack + FLIPC2_CHILD_STACK_SIZE);
    if (kr) {
        printf("  %s: child thread start failed %d\n", label, kr);
        task_terminate(child_task);
        return -1;
    }
    thread_resume(child_thread);

    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

    *out_task   = child_task;
    *out_thread = child_thread;
    return 0;
}

void
flipc2_inter_cleanup(mach_port_t child_task, mach_port_t child_thread,
                     flipc2_channel_t fwd_ch, flipc2_channel_t rev_ch)
{
    task_terminate(child_task);
    mach_port_deallocate(mach_task_self(), child_thread);
    mach_port_deallocate(mach_task_self(), child_task);
    flipc2_channel_destroy(fwd_ch);
    flipc2_channel_destroy(rev_ch);
}

/* ===================================================================
 * Inter-task RPC benchmark (single descriptor per round-trip)
 * =================================================================== */

void
bench_flipc2_inter_rpc(const char *label, int data_size, int iters)
{
    flipc2_channel_t    fwd_ch, rev_ch;
    mach_port_t         child_task, child_thread;
    flipc2_return_t     ret;
    struct flipc2_desc  *d;
    tvalspec_t          t0, t1;
    uint64_t            data_off = 0;
    int                 i;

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

    if (flipc2_inter_setup(fwd_ch, rev_ch, (flipc2_bufgroup_t)0, 0,
                           data_size, flipc2_child_echo_entry,
                           label,
                           &child_task, &child_thread) != 0) {
        flipc2_channel_destroy(rev_ch);
        flipc2_channel_destroy(fwd_ch);
        return;
    }

    /* Warmup */
    for (i = 0; i < FLIPC2_WARMUP_ITERS; i++) {
        d = flipc2_produce_reserve(fwd_ch);
        d->opcode = 1;
        d->cookie = i;
        d->flags = 0;
        d->status = 0;
        if (data_size > 0) {
            d->data_offset = data_off;
            d->data_length = data_size;
            memset(flipc2_data_ptr(fwd_ch, data_off), 0xCC, data_size);
        } else {
            d->data_offset = 0;
            d->data_length = 0;
        }
        flipc2_produce_commit(fwd_ch);
        flipc2_consume_wait(rev_ch, FLIPC2_BENCH_SPIN);
        flipc2_consume_release(rev_ch);
    }

    /* Timed run */
    flipc2_get_time(&t0);
    for (i = 0; i < iters; i++) {
        d = flipc2_produce_reserve(fwd_ch);
        d->opcode = 1;
        d->cookie = i;
        d->flags = 0;
        d->status = 0;
        if (data_size > 0) {
            d->data_offset = data_off;
            d->data_length = data_size;
            memset(flipc2_data_ptr(fwd_ch, data_off), 0xCC, data_size);
        } else {
            d->data_offset = 0;
            d->data_length = 0;
        }
        flipc2_produce_commit(fwd_ch);
        flipc2_consume_wait(rev_ch, FLIPC2_BENCH_SPIN);
        flipc2_consume_release(rev_ch);
    }
    flipc2_get_time(&t1);

    flipc2_print_result(label, flipc2_elapsed_ns(&t0, &t1), iters);

    flipc2_inter_cleanup(child_task, child_thread, fwd_ch, rev_ch);
}

/* ===================================================================
 * Inter-task RPC (#324 futex): same round-trip as bench_flipc2_inter_rpc
 * but the block/wake is urmach_futex (SHARED keying) instead of the Mach
 * semaphore — exercising the cross-task futex hand-off (driver<->server).
 * =================================================================== */

void
bench_flipc2_inter_rpc_futex(const char *label, int data_size, int iters)
{
    flipc2_channel_t    fwd_ch, rev_ch;
    mach_port_t         child_task, child_thread;
    flipc2_return_t     ret;
    tvalspec_t          t0, t1;
    int                 i;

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

    if (flipc2_inter_setup(fwd_ch, rev_ch, (flipc2_bufgroup_t)0, 0,
                           data_size, flipc2_child_echo_futex_entry,
                           label, &child_task, &child_thread) != 0) {
        flipc2_channel_destroy(rev_ch);
        flipc2_channel_destroy(fwd_ch);
        return;
    }

    /* Warmup + timed share one body via a count that switches the clock. */
    for (i = 0; i < FLIPC2_WARMUP_ITERS + iters; i++) {
        struct flipc2_desc *d;

        if (i == FLIPC2_WARMUP_ITERS)
            flipc2_get_time(&t0);

        d = flipc2_produce_reserve(fwd_ch);
        d->opcode = 1;
        d->cookie = i;
        d->flags = 0;
        d->status = 0;
        if (data_size > 0) {
            d->data_offset = 0;
            d->data_length = data_size;
            memset(flipc2_data_ptr(fwd_ch, 0), 0xCC, data_size);
        } else {
            d->data_offset = 0;
            d->data_length = 0;
        }

        __atomic_store_n(&fwd_ch->prod->tail, fwd_ch->prod->tail + 1,
                         __ATOMIC_RELEASE);     /* publish request */

        /* Wake the child (parked on the request's tail) and block until the
         * reply lands — hand-off. */
        while (flipc2_consume_peek(rev_ch) == 0)
            urmach_futex((unsigned int *)(uintptr_t)&rev_ch->prod->tail,
                         URMACH_FUTEX_WAKE_WAIT, rev_ch->cons->head, 0,
                         (unsigned int *)(uintptr_t)&fwd_ch->prod->tail);

        __atomic_store_n(&rev_ch->cons->head, rev_ch->cons->head + 1,
                         __ATOMIC_RELEASE);     /* reply consumed */
    }
    flipc2_get_time(&t1);

    flipc2_print_result(label, flipc2_elapsed_ns(&t0, &t1), iters);

    flipc2_inter_cleanup(child_task, child_thread, fwd_ch, rev_ch);
}

/* ===================================================================
 * Inter-task BATCH throughput (vm_remap shared memory)
 *
 * Parent produces N descriptors, signals ONCE, child consumes all N
 * and replies with N, signals ONCE.  Amortized cost drops with N.
 * =================================================================== */

void
bench_flipc2_inter_batch(const char *label, int batch_size, int iters)
{
    flipc2_channel_t    fwd_ch, rev_ch;
    mach_port_t         child_task, child_thread;
    flipc2_return_t     ret;
    struct flipc2_desc  *d;
    tvalspec_t          t0, t1;
    int                 i, j;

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

    if (flipc2_inter_setup(fwd_ch, rev_ch, (flipc2_bufgroup_t)0, 0,
                           0, flipc2_child_batch_echo_entry,
                           label,
                           &child_task, &child_thread) != 0) {
        flipc2_channel_destroy(rev_ch);
        flipc2_channel_destroy(fwd_ch);
        return;
    }

    /* Warmup */
    for (i = 0; i < FLIPC2_WARMUP_ITERS; i++) {
        for (j = 0; j < batch_size; j++) {
            d = flipc2_produce_reserve_at(fwd_ch, j);
            d->opcode = 1;
            d->cookie = j;
            d->data_offset = 0;
            d->data_length = 0;
            d->flags = 0;
            d->status = 0;
        }
        flipc2_produce_commit_n(fwd_ch, batch_size);
        /* Wait for child to process all and reply */
        for (j = 0; j < batch_size; j++) {
            flipc2_consume_wait(rev_ch, FLIPC2_BENCH_SPIN);
            flipc2_consume_release(rev_ch);
        }
    }

    /* Timed run */
    flipc2_get_time(&t0);
    for (i = 0; i < iters; i++) {
        for (j = 0; j < batch_size; j++) {
            d = flipc2_produce_reserve_at(fwd_ch, j);
            d->opcode = 1;
            d->cookie = j;
            d->data_offset = 0;
            d->data_length = 0;
            d->flags = 0;
            d->status = 0;
        }
        flipc2_produce_commit_n(fwd_ch, batch_size);

        for (j = 0; j < batch_size; j++) {
            flipc2_consume_wait(rev_ch, FLIPC2_BENCH_SPIN);
            flipc2_consume_release(rev_ch);
        }
    }
    flipc2_get_time(&t1);

    flipc2_print_result(label, flipc2_elapsed_ns(&t0, &t1),
                        iters * batch_size);

    flipc2_inter_cleanup(child_task, child_thread, fwd_ch, rev_ch);
}

/* ===================================================================
 * Isolated channel inter-task RPC benchmark.
 *
 * Same as bench_flipc2_inter_rpc but creates channels with
 * FLIPC2_CREATE_ISOLATED and shares them with per-role protections
 * via flipc2_channel_share_isolated.
 *
 * Parent: producer on fwd, consumer on rev.
 * Child:  consumer on fwd, producer on rev.
 * =================================================================== */

void
bench_flipc2_isolated_inter_rpc(const char *label, int data_size, int iters)
{
    flipc2_channel_t    fwd_ch, rev_ch;
    mach_port_t         child_task, child_thread;
    flipc2_return_t     ret;
    struct flipc2_desc  *d;
    tvalspec_t          t0, t1;
    uint64_t            data_off = 0;
    int                 i;
    uint32_t            chan_size;

    /* Isolated layout needs at least 16KB */
    chan_size = FLIPC2_BENCH_CHAN_SIZE;
    if (chan_size < FLIPC2_CHANNEL_SIZE_MIN_ISOLATED)
        chan_size = FLIPC2_CHANNEL_SIZE_MIN_ISOLATED;

    ret = flipc2_channel_create_ex(chan_size, FLIPC2_BENCH_RING_ENTRIES,
                                   FLIPC2_CREATE_ISOLATED, &fwd_ch);
    if (ret != FLIPC2_SUCCESS) {
        printf("  %s: fwd create failed %d\n", label, ret);
        return;
    }

    ret = flipc2_channel_create_ex(chan_size, FLIPC2_BENCH_RING_ENTRIES,
                                   FLIPC2_CREATE_ISOLATED, &rev_ch);
    if (ret != FLIPC2_SUCCESS) {
        printf("  %s: rev create failed %d\n", label, ret);
        flipc2_channel_destroy(fwd_ch);
        return;
    }

    /* With per-role page protections. */
    if (flipc2_inter_setup(fwd_ch, rev_ch, (flipc2_bufgroup_t)0, 1,
                           data_size, flipc2_child_echo_entry,
                           label, &child_task, &child_thread) != 0) {
        flipc2_channel_destroy(rev_ch);
        flipc2_channel_destroy(fwd_ch);
        return;
    }

    /* Warmup */
    for (i = 0; i < FLIPC2_WARMUP_ITERS; i++) {
        d = flipc2_produce_reserve(fwd_ch);
        d->opcode = 1;
        d->cookie = i;
        d->flags = 0;
        d->status = 0;
        if (data_size > 0) {
            d->data_offset = data_off;
            d->data_length = data_size;
            memset(flipc2_data_ptr(fwd_ch, data_off), 0xCC, data_size);
        } else {
            d->data_offset = 0;
            d->data_length = 0;
        }
        flipc2_produce_commit(fwd_ch);
        flipc2_consume_wait(rev_ch, FLIPC2_BENCH_SPIN);
        flipc2_consume_release(rev_ch);
    }

    /* Timed run */
    flipc2_get_time(&t0);
    for (i = 0; i < iters; i++) {
        d = flipc2_produce_reserve(fwd_ch);
        d->opcode = 1;
        d->cookie = i;
        d->flags = 0;
        d->status = 0;
        if (data_size > 0) {
            d->data_offset = data_off;
            d->data_length = data_size;
            memset(flipc2_data_ptr(fwd_ch, data_off), 0xCC, data_size);
        } else {
            d->data_offset = 0;
            d->data_length = 0;
        }
        flipc2_produce_commit(fwd_ch);
        flipc2_consume_wait(rev_ch, FLIPC2_BENCH_SPIN);
        flipc2_consume_release(rev_ch);
    }
    flipc2_get_time(&t1);

    flipc2_print_result(label, flipc2_elapsed_ns(&t0, &t1), iters);

    flipc2_inter_cleanup(child_task, child_thread, fwd_ch, rev_ch);
}

/* ===================================================================
 * A client that asks again as soon as it is answered, and a server that does
 * nothing but answer, each given so many looks at its ring before it sleeps for
 * the other: what a round trip is, and how many ended in a wake.  With none,
 * whether the server gets to sleep between two requests is a matter of a hundred
 * nanoseconds, and so is the figure (#125, #430).
 * =================================================================== */

void
bench_flipc2_looks(int iters)
{
    static const uint32_t looks[] = { 0, 16, 64, 256, 1024, FLIPC2_SPIN_DEFAULT };
    flipc2_channel_t    fwd_ch, rev_ch;
    mach_port_t         child_task, child_thread;
    struct flipc2_desc  *d;
    tvalspec_t          t0, t1;
    uint32_t            to, back;
    char                label[40];
    unsigned int        k;
    int                 i;

    for (k = 0; k < sizeof looks / sizeof looks[0]; k++) {
        (void)snprintf(label, sizeof label, "null RPC, %u looks at most", looks[k]);
        if (flipc2_channel_create(FLIPC2_BENCH_CHAN_SIZE,
                                  FLIPC2_BENCH_RING_ENTRIES, &fwd_ch)
            != FLIPC2_SUCCESS)
            return;
        if (flipc2_channel_create(FLIPC2_BENCH_CHAN_SIZE,
                                  FLIPC2_BENCH_RING_ENTRIES, &rev_ch)
            != FLIPC2_SUCCESS) {
            flipc2_channel_destroy(fwd_ch);
            return;
        }
        flipc2_child_looks = looks[k];
        i = flipc2_inter_setup(fwd_ch, rev_ch, (flipc2_bufgroup_t)0, 0, 0,
                               flipc2_child_echo_entry, label, &child_task,
                               &child_thread);
        flipc2_child_looks = FLIPC2_BENCH_SPIN;
        if (i != 0) {
            flipc2_channel_destroy(fwd_ch);
            flipc2_channel_destroy(rev_ch);
            return;
        }
        to = back = 0;
        for (i = -FLIPC2_WARMUP_ITERS; i < iters; i++) {
            if (i == 0) {
                to = fwd_ch->prod->wakeups;
                back = rev_ch->prod->wakeups;
                flipc2_get_time(&t0);
            }
            d = flipc2_produce_reserve(fwd_ch);
            d->opcode = 1;
            d->cookie = (uint64_t)i;
            d->flags = 0;
            d->status = 0;
            d->data_offset = 0;
            d->data_length = 0;
            flipc2_produce_commit(fwd_ch);
            (void)flipc2_consume_wait(rev_ch, looks[k]);
            flipc2_consume_release(rev_ch);
        }
        flipc2_get_time(&t1);
        flipc2_print_result(label, flipc2_elapsed_ns(&t0, &t1), iters);
        printf("  %-36s the server was woken %u times and the client %u\n", "",
               fwd_ch->prod->wakeups - to, rev_ch->prod->wakeups - back);
        flipc2_inter_cleanup(child_task, child_thread, fwd_ch, rev_ch);
    }
}
