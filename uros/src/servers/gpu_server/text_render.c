/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * gpu_server/text_render.c — Text rendering pipeline (#196).
 *
 * Pulls bytes off a bounded queue and feeds them to the active
 * back-end module's text_puts hook.  Exists to enforce the two
 * rules from docs/gpu_server_design.md §11.3:
 *
 *   rule 2: gpu_text_puts is a MIG simpleroutine — producer never
 *           blocks on VGA paint.  This file's queue absorbs the
 *           latency: enqueue costs ~one mutex+memcpy (≪ µs), the
 *           paint happens later on the worker thread.
 *
 *   rule 4: Single rendering thread + bounded queue.  Concurrent
 *           producers (gpu_text_puts handler today; panic path /
 *           log_forwarder later) serialise naturally on the queue;
 *           the cursor lives inside the vga module and is touched
 *           by exactly one thread, so no race.
 *
 * The queue is implemented as a fixed array of fixed-size chunks.
 * Static allocation keeps it out of the malloc fast-path (which
 * doesn't really exist in libsa_mach yet) and bounds the worst-case
 * drop budget at compile time.  At gpu_text_render_drops() the
 * caller can read how many chunks were lost since boot.
 */

#include <mach.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>

#include <mach/gpu_server_types.h>		/* GPU_BUF_MAX */
#include "gpu_server.h"

/* ============================================================
 * Queue layout
 *
 * Depth picked to absorb a typical kernel boot dump (~5 KB ≈ two
 * chunks at GPU_BUF_MAX) plus headroom for verbose runtime logging.
 * Bumping this trades worst-case drop tolerance for static memory:
 * 16 × 4 KB = 64 KB BSS, acceptable for 0.1.0.
 * ============================================================ */

#define TEXT_QUEUE_DEPTH	16u

struct text_chunk {
	uint32_t surface;		/* target virtual surface (#204/#364) */
	size_t	len;
	char	data[GPU_BUF_MAX];
};

static struct text_chunk text_queue[TEXT_QUEUE_DEPTH];
static unsigned int	q_head;	/* producer cursor (writes) */
static unsigned int	q_tail;	/* consumer cursor (reads)  */
static unsigned int	q_drops;	/* total chunks lost since boot */
static uint64_t		q_taken;	/* total chunks the worker took */
static uint64_t		q_drawn;	/* and those it has drawn (#1125) */
static pthread_mutex_t	q_mutex;
static pthread_cond_t	q_not_empty;
static int		q_initialised;

/*
 * #499: the surface switch and the scroll, waiting for the worker.  They ran
 * on the MIG dispatch thread and called the module there, with no lock, while
 * the worker drew on the same state -- the active surface, the scrollback's
 * offset, the screen itself.  Now the worker alone touches the module: these
 * are its work too, kept apart from the chunks so that a full queue, which
 * evicts the oldest chunk, never loses one.
 *
 * #1099: and made in the order they were asked, among themselves and with
 * the text.  Each waits in q_ops with the count of chunks queued before it,
 * `after', and the worker makes it once those are drawn, so that a scroll
 * lands on the surface the switches asked before it made active.  A switch
 * left pending used to be made before a scroll asked earlier, and scrolls
 * added up across surfaces: Shift+PgUp on VT 1 and then Ctrl+Alt+F3, both
 * landing while the worker drew a chunk, scrolled VT 2 and left VT 1 live.
 * Two of a kind in a row, with no chunk between them, are one: a switch
 * replaces the switch before it, scrolls add up.  A full q_ops makes the
 * asker wait for room, so that none is lost.  Under q_mutex.
 */
#define OPS_DEPTH		32u

enum text_op_kind { OP_SWITCH, OP_SCROLL };

struct text_op {
	enum text_op_kind	kind;
	int			value;	/* the surface, or the rows */
	unsigned int		after;	/* q_head when it was asked */
};

static struct text_op	q_ops[OPS_DEPTH];
static unsigned int	q_ops_head;	/* asked */
static unsigned int	q_ops_tail;	/* made */
static pthread_cond_t	q_ops_room;
static int		q_pending_refresh;	/* #970: a driver died */

/*
 * #970: the worker drawing what it took, and the word that it has nothing
 * left -- for gpu_text_render_sync(), which answers text_sync().  Under
 * q_mutex.
 */
static int		q_drawing;
static pthread_cond_t	q_idle;

/* ============================================================
 * Worker thread
 *
 * Detached pthread; the loop is intentionally trivial — every
 * smarter thing (priority, batching, vsync alignment) belongs to a
 * later milestone where the data actually justifies the complexity.
 * ============================================================ */

static void *
text_render_worker(void *arg)
{
	(void)arg;

	for (;;) {
		struct text_chunk local;
		struct text_op op;
		int refresh, text = 0, made = 0;

		pthread_mutex_lock(&q_mutex);
		while (q_head == q_tail && q_ops_head == q_ops_tail &&
		       !q_pending_refresh)
			pthread_cond_wait(&q_not_empty, &q_mutex);

		refresh = q_pending_refresh;
		q_pending_refresh = 0;
		/*
		 * #1099: the oldest switch or scroll once the chunks asked
		 * before it are drawn; else the next chunk.  A chunk evicted
		 * from a full queue counts as drawn.
		 */
		if (q_ops_head != q_ops_tail &&
		    (int)(q_tail - q_ops[q_ops_tail % OPS_DEPTH].after) >= 0) {
			op = q_ops[q_ops_tail % OPS_DEPTH];
			q_ops_tail++;
			pthread_cond_signal(&q_ops_room);
			made = 1;
		} else if (q_head != q_tail) {
			local = text_queue[q_tail % TEXT_QUEUE_DEPTH];
			q_tail++;
			q_taken++;
			text = 1;
		}
		q_drawing = 1;
		pthread_mutex_unlock(&q_mutex);

		/*
		 * Off the lock for the actual paint — VGA writes are
		 * 80 ns/byte on KVM (~325 µs for a full 80×25 redraw)
		 * and 150 ns/byte on real hardware.  Holding the queue
		 * mutex across those would needlessly serialise
		 * enqueue with VRAM I/O.  #499: the switches and the scrolls
		 * on this thread, one a turn in the order asked (#1099) --
		 * and before them, #970, a display whose driver died made the
		 * module's again.
		 */
		if (refresh)
			gpu_core_text_refresh();
		if (made && op.kind == OP_SWITCH)
			(void)gpu_core_text_set_active((uint32_t)op.value);
		if (made && op.kind == OP_SCROLL)
			(void)gpu_core_text_scroll(op.value);
		if (text)
			gpu_core_text_puts(local.surface, local.data, local.len);

		/*
		 * #970: drawn; and nothing left, said to whoever waits.  A
		 * chunk is counted as drawn here and not where it is taken
		 * (#1125): who reads the count after text_sync asks whether the
		 * chunk is on the screen.
		 */
		pthread_mutex_lock(&q_mutex);
		q_drawing = 0;
		if (text)
			q_drawn++;
		if (q_head == q_tail && q_ops_head == q_ops_tail &&
		    !q_pending_refresh)
			pthread_cond_broadcast(&q_idle);
		pthread_mutex_unlock(&q_mutex);
	}

	/* unreachable */
	return NULL;
}

/* ============================================================
 * Public API
 * ============================================================ */

int
gpu_text_render_init(void)
{
	pthread_t	tid;
	pthread_attr_t	attr;
	int		rc;

	if (q_initialised)
		return 0;

	rc = pthread_mutex_init(&q_mutex, NULL);
	if (rc != 0) {
		printf("text_render: mutex_init failed (rc=%d)\n", rc);
		return -1;
	}
	rc = pthread_cond_init(&q_not_empty, NULL);
	if (rc != 0) {
		printf("text_render: cond_init failed (rc=%d)\n", rc);
		return -1;
	}
	rc = pthread_cond_init(&q_idle, NULL);
	if (rc != 0) {
		printf("text_render: cond_init failed (rc=%d)\n", rc);
		return -1;
	}
	rc = pthread_cond_init(&q_ops_room, NULL);
	if (rc != 0) {
		printf("text_render: cond_init failed (rc=%d)\n", rc);
		return -1;
	}

	q_head = 0;
	q_tail = 0;
	q_drops = 0;
	q_taken = 0;
	q_drawn = 0;
	q_initialised = 1;

	rc = pthread_attr_init(&attr);
	if (rc == 0) {
		(void)pthread_attr_setdetachstate(&attr,
				PTHREAD_CREATE_DETACHED);
	}

	rc = pthread_create(&tid, (rc == 0) ? &attr : NULL,
			    text_render_worker, NULL);
	(void)pthread_attr_destroy(&attr);

	if (rc != 0) {
		printf("text_render: pthread_create failed (rc=%d)\n", rc);
		q_initialised = 0;
		return -1;
	}

	printf("text_render: worker thread started "
	       "(queue depth=%u, chunk=%u bytes)\n",
	       TEXT_QUEUE_DEPTH, (unsigned)GPU_BUF_MAX);
	return 0;
}

void
gpu_text_render_enqueue(const char *buf, size_t len)
{
	gpu_text_render_enqueue_surface(0u, buf, len);
}

void
gpu_text_render_enqueue_surface(uint32_t surface, const char *buf, size_t len)
{
	struct text_chunk *slot;
	size_t copy;

	if (buf == NULL || len == 0)
		return;

	if (!q_initialised) {
		/* Render thread not up yet — fall through to direct
		 * paint so early-boot output (gpu_server's own
		 * startup printf) still reaches the screen.  This path
		 * runs single-threaded (we are pre-init), no race. */
		gpu_core_text_puts(surface, buf, len);
		return;
	}

	copy = (len > GPU_BUF_MAX) ? GPU_BUF_MAX : len;

	pthread_mutex_lock(&q_mutex);
	if (q_head - q_tail >= TEXT_QUEUE_DEPTH) {
		/* Full.  This is a cosmetic log mirror that follows the
		 * tail of output, so evict the OLDEST queued chunk rather
		 * than dropping the new one (#268).
		 *
		 * The previous policy dropped the newest chunk: under a
		 * sustained burst — e.g. the --bench disk run flooding the
		 * queue faster than the single render thread can paint
		 * (~320 us/scroll on KVM, more with a real GTK window doing
		 * host re-render) — the final lines ("=== Benchmark
		 * complete ===") were permanently dropped while the 16
		 * oldest chunks sat painted on screen.  The VGA window
		 * appeared frozen mid-run even though the guest ran to
		 * completion (COM1 proved it).  Keep-newest guarantees the
		 * screen converges to the most recent output once the burst
		 * subsides. */
		q_tail++;
		q_drops++;
	}

	slot = &text_queue[q_head % TEXT_QUEUE_DEPTH];
	slot->surface = surface;
	slot->len = copy;
	memcpy(slot->data, buf, copy);
	q_head++;

	pthread_cond_signal(&q_not_empty);
	pthread_mutex_unlock(&q_mutex);
}

unsigned int
gpu_text_render_drops(void)
{
	unsigned int v;

	if (!q_initialised)
		return 0;

	pthread_mutex_lock(&q_mutex);
	v = q_drops;
	pthread_mutex_unlock(&q_mutex);
	return v;
}

void
gpu_text_render_chunks(uint64_t *taken, uint64_t *drawn)
{
	*taken = 0;
	*drawn = 0;
	if (!q_initialised)
		return;

	/* In one hold: apart, the two would say of a chunk what never was. */
	pthread_mutex_lock(&q_mutex);
	*taken = q_taken;
	*drawn = q_drawn;
	pthread_mutex_unlock(&q_mutex);
}

/*
 * #1099: a switch or a scroll into q_ops, behind the chunks already queued --
 * one with the one before it when that is of its kind and no chunk came
 * between them, else at the end, waiting for room.  Under q_mutex.
 */
static void
ops_ask(enum text_op_kind kind, int value)
{
	struct text_op *last;

	if (q_ops_head != q_ops_tail) {
		last = &q_ops[(q_ops_head - 1) % OPS_DEPTH];
		if (last->kind == kind && last->after == q_head) {
			if (kind == OP_SWITCH)
				last->value = value;
			else
				last->value += value;
			return;
		}
	}
	while (q_ops_head - q_ops_tail >= OPS_DEPTH)
		pthread_cond_wait(&q_ops_room, &q_mutex);
	q_ops[q_ops_head % OPS_DEPTH].kind = kind;
	q_ops[q_ops_head % OPS_DEPTH].value = value;
	q_ops[q_ops_head % OPS_DEPTH].after = q_head;
	q_ops_head++;
}

/*
 * #499: the surface switch and the scroll, for the worker to make -- see
 * q_ops.  Before the worker exists, made here, as text is.
 */
void
gpu_text_render_set_active(uint32_t surface)
{
	if (!q_initialised) {
		(void)gpu_core_text_set_active(surface);
		return;
	}
	pthread_mutex_lock(&q_mutex);
	ops_ask(OP_SWITCH, (int)surface);
	pthread_cond_signal(&q_not_empty);
	pthread_mutex_unlock(&q_mutex);
}

void
gpu_text_render_scroll(int delta)
{
	if (!q_initialised) {
		(void)gpu_core_text_scroll(delta);
		return;
	}
	pthread_mutex_lock(&q_mutex);
	ops_ask(OP_SCROLL, delta);
	pthread_cond_signal(&q_not_empty);
	pthread_mutex_unlock(&q_mutex);
}

/*
 * #970: back once the worker has drawn everything taken before this call and
 * has nothing pending.  Before the worker exists, text is drawn as it comes,
 * so there is nothing to wait for.
 */
void
gpu_text_render_sync(void)
{
	if (!q_initialised)
		return;
	pthread_mutex_lock(&q_mutex);
	while (q_head != q_tail || q_ops_head != q_ops_tail ||
	       q_pending_refresh || q_drawing)
		pthread_cond_wait(&q_idle, &q_mutex);
	pthread_mutex_unlock(&q_mutex);
}

/* #970: a display whose driver died, for the worker to make its module's again. */
void
gpu_text_render_refresh(void)
{
	if (!q_initialised) {
		gpu_core_text_refresh();
		return;
	}
	pthread_mutex_lock(&q_mutex);
	q_pending_refresh = 1;
	pthread_cond_signal(&q_not_empty);
	pthread_mutex_unlock(&q_mutex);
}
