/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * MIT License — see flipc2_bench.h
 */

/*
 * flipc2_bench_throughput.c — Throughput tests, with no kernel involvement.
 *
 * Produce + consume in the same thread measures pure ring buffer + memory
 * bandwidth.  Between two processors (#430) it measures what a descriptor costs
 * in cache lines that go from one to the other, which no benchmark did.
 */

#include "flipc2_bench.h"
#include <stdio.h>
#include <string.h>

void
bench_flipc2_throughput(const char *label, int batch_size, int iters)
{
    flipc2_channel_t    ch;
    flipc2_channel_t    consumer;
    flipc2_return_t     ret;
    struct flipc2_desc  *d;
    tvalspec_t          t0, t1;
    int                 i, j;

    ret = flipc2_channel_create(FLIPC2_BENCH_CHAN_SIZE,
                                FLIPC2_BENCH_RING_ENTRIES,
                                &ch);
    if (ret != FLIPC2_SUCCESS) {
        printf("  %s: create failed %d\n", label, ret);
        return;
    }

    ret = flipc2_channel_attach((vm_address_t)ch->hdr, &consumer);
    if (ret != FLIPC2_SUCCESS) {
        flipc2_channel_destroy(ch);
        return;
    }

    /* Warmup */
    for (i = 0; i < FLIPC2_WARMUP_ITERS; i++) {
        d = flipc2_produce_reserve(ch);
        d->opcode = 0;
        d->cookie = 0;
        d->data_offset = 0;
        d->data_length = 0;
        d->flags = 0;
        d->status = 0;
        flipc2_produce_commit(ch);
        flipc2_consume_peek(consumer);
        flipc2_consume_release(consumer);
    }

    /* Timed run */
    flipc2_get_time(&t0);
    for (i = 0; i < iters; i++) {
        for (j = 0; j < batch_size; j++) {
            d = flipc2_produce_reserve_at(ch, j);
            d->opcode = 0;
            d->cookie = j;
            d->data_offset = 0;
            d->data_length = 0;
            d->flags = 0;
            d->status = 0;
        }
        flipc2_produce_commit_n(ch, batch_size);

        for (j = 0; j < batch_size; j++)
            flipc2_consume_peek_at(consumer, j);
        flipc2_consume_release_n(consumer, batch_size);
    }
    flipc2_get_time(&t1);

    flipc2_print_result(label, flipc2_elapsed_ns(&t0, &t1),
                        iters * batch_size);

    flipc2_channel_detach(consumer);
    flipc2_channel_destroy(ch);
}

void
bench_flipc2_data_throughput(const char *label, int data_size, int iters)
{
    flipc2_channel_t    ch;
    flipc2_channel_t    consumer;
    flipc2_return_t     ret;
    struct flipc2_desc  *d;
    tvalspec_t          t0, t1;
    int                 i;
    uint64_t            data_off = 0;

    ret = flipc2_channel_create(FLIPC2_BENCH_CHAN_SIZE,
                                FLIPC2_BENCH_RING_ENTRIES,
                                &ch);
    if (ret != FLIPC2_SUCCESS) {
        printf("  %s: create failed %d\n", label, ret);
        return;
    }

    ret = flipc2_channel_attach((vm_address_t)ch->hdr, &consumer);
    if (ret != FLIPC2_SUCCESS) {
        flipc2_channel_destroy(ch);
        return;
    }

    /* Warmup */
    for (i = 0; i < FLIPC2_WARMUP_ITERS; i++) {
        d = flipc2_produce_reserve(ch);
        d->opcode = 1;
        d->flags = FLIPC2_FLAG_DATA_INLINE;
        d->data_offset = data_off;
        d->data_length = data_size;
        d->status = 0;
        memset(flipc2_data_ptr(ch, data_off), 0xAA, data_size);
        flipc2_produce_commit(ch);
        flipc2_consume_peek(consumer);
        flipc2_consume_release(consumer);
    }

    flipc2_get_time(&t0);
    for (i = 0; i < iters; i++) {
        d = flipc2_produce_reserve(ch);
        d->opcode = 1;
        d->flags = FLIPC2_FLAG_DATA_INLINE;
        d->data_offset = data_off;
        d->data_length = data_size;
        d->status = 0;
        memset(flipc2_data_ptr(ch, data_off), 0xAA, data_size);
        flipc2_produce_commit(ch);
        flipc2_consume_peek(consumer);
        flipc2_consume_release(consumer);
    }
    flipc2_get_time(&t1);

    flipc2_print_result(label, flipc2_elapsed_ns(&t0, &t1), iters);

    flipc2_channel_detach(consumer);
    flipc2_channel_destroy(ch);
}

/* ===================================================================
 * Between two processors (#430): one thread gives and another takes, both at
 * it all the while and neither asleep, one descriptor at a time.  The spin is
 * past any wait here: a side that slept would be the scheduler's time.
 * =================================================================== */

#define FLIPC2_STREAM_SPIN  0x3fffffffu
#define FLIPC2_STREAM_RUNS  5

struct flipc2_stream_args {
    flipc2_channel_t    ch;
    int                 iters;
};

static void *
flipc2_stream_taker(void *arg)
{
    struct flipc2_stream_args *a = (struct flipc2_stream_args *)arg;
    unsigned long amiss = 0;
    int i;

    for (i = 0; i < a->iters; i++) {
        struct flipc2_desc *d = flipc2_consume_wait(a->ch, FLIPC2_STREAM_SPIN);

        amiss += d == 0 || d->cookie != (uint64_t)i;
        flipc2_consume_release(a->ch);
    }
    return (void *)amiss;
}

/* The best of the runs is printed, and the worst beside it: which two processors
 * the threads are on is the scheduler's, and may change from one to the next. */
void
bench_flipc2_stream(const char *label, uint32_t flags, int iters)
{
    struct flipc2_stream_args a;
    flipc2_channel_t    ch;
    unsigned long long  ns, best = ~0ULL, worst = 0;
    tvalspec_t          t0, t1;
    pthread_t           t;
    void               *amiss;
    int                 run, i;

    a.iters = iters;
    for (run = 0; run < FLIPC2_STREAM_RUNS; run++) {
        if (flipc2_channel_create_ex(FLIPC2_BENCH_CHAN_SIZE,
                                     FLIPC2_BENCH_RING_ENTRIES, flags, &ch)
            != FLIPC2_SUCCESS ||
            flipc2_channel_attach((vm_address_t)ch->hdr, &a.ch)
            != FLIPC2_SUCCESS ||
            pthread_create(&t, NULL, flipc2_stream_taker, &a) != 0) {
            printf("  %s: no channel and no thread\n", label);
            return;
        }
        flipc2_get_time(&t0);
        for (i = 0; i < iters; i++) {
            struct flipc2_desc *d = flipc2_produce_wait(ch, FLIPC2_STREAM_SPIN);

            d->opcode = 1;
            d->cookie = (uint64_t)i;
            d->flags = 0;
            d->data_offset = 0;
            d->data_length = 0;
            flipc2_produce_commit(ch);
        }
        pthread_join(t, &amiss);
        flipc2_get_time(&t1);
        if (amiss)
            printf("  %s: %lu descriptors out of order -- WRONG\n", label,
                   (unsigned long)amiss);
        ns = flipc2_elapsed_ns(&t0, &t1);
        best = ns < best ? ns : best;
        worst = ns > worst ? ns : worst;
        flipc2_channel_detach(a.ch);
        flipc2_channel_destroy(ch);
    }
    flipc2_print_result(label, best, iters);
    printf("  %-36s %5llu    ns/op, the worst of %d runs\n", "",
           worst / (unsigned long)iters, FLIPC2_STREAM_RUNS);
}
