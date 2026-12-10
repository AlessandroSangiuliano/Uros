/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * libgpu_console — implementation.  See gpu_console.h.
 *
 * Lifecycle:
 *   1. gpu_console_init(tag) resolves "gpu" via netname, and on i386
 *      opens a handle on the log's surface and installs a printf mirror
 *      hook in libsa_mach -- on x86-64 it installs none (#1103, at
 *      gpu_console_init()).
 *   2. #204: a surface the task writes, or the display it switches and
 *      scrolls, gets a handle the first time: a capability for that
 *      resource, which the task's manifest grants or not, shown to
 *      gpu_server once (gpu_server.defs, handle_open).  The text, the
 *      switch and the scroll go to the handle, with no token.
 *   3. On i386 every libsa_mach printf flush runs through `mirror_hook`,
 *      which sends handle_puts as a MIG simpleroutine — fire-and-
 *      forget, never blocks the printf flush path.
 *   4. Failures (gpu_server not registered, a capability refused, send
 *      error) are silent: printf still reaches the kernel console
 *      (serial after #199) so log output is never lost.
 *
 * No threads, no queue: the gpu_server side already has its own
 * text_render queue (#196) that absorbs paint-side latency.  Adding a
 * second queue here would just double the drop budget for no gain.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/mach_port.h>
#include <mach/thread_switch.h>	/* gc_handle()'s wait */
#include <mach/gpu_server_types.h>	/* GPU_BUF_MAX */
#include <pthread.h>
#include <sa_mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <servers/netname.h>
#include <gpu/gpu_types.h>
#include <mach/cap_types.h>

#include "libcap.h"
#include "gpu_console.h"

/* MIG-generated user stub for gpu_server.defs.  The header `gpu_server.h`
 * lives alongside the MIG output for libgpu_console (see CMakeLists). */
#include "gpu_server.h"

/* libsa_mach hook — see printf.c (#199 prep): if non-NULL, every
 * console flush also calls this with the buffered string.  We declare
 * it here as an extern so libgpu_console can install it without
 * pulling in a libsa_mach header. */
extern void printf_set_mirror(void (*hook)(const char *buf, size_t len));

/* ============================================================
 * State.
 *
 * #204: a handle for each surface this task writes and one for the
 * display, if it shows or scrolls -- each opened the first time it is
 * wanted, with a capability for that resource and nothing more, and kept
 * for the task's life.  A task that never writes asks for nothing: on
 * x86-64 most servers call gpu_console_init() for i386's mirror alone.
 * ============================================================ */

static int		gc_ready;		/* "gpu" found */
static mach_port_t	gc_gpu_port = MACH_PORT_NULL;
static mach_port_t	gc_surface[GPU_TEXT_SURFACES];
static int		gc_surface_refused[GPU_TEXT_SURFACES];
static mach_port_t	gc_display = MACH_PORT_NULL;
static int		gc_display_refused;
static int		gc_opening;		/* one open at a time */

#define GC_TAG_MAX	16
#if !defined(__x86_64__)		/* the mirror's: #1103, at gpu_console_init() */
static char		gc_tag[GC_TAG_MAX + 2];	/* "[tag] " + NUL */
static size_t		gc_tag_len;
#endif

/*
 * A handle on `resource' for `ops': a capability from cap_server, which the
 * task's manifest grants or not, shown to gpu_server once.  MACH_PORT_NULL
 * when either says no.
 */
static mach_port_t
gc_open(uint64_t resource, uint64_t ops)
{
	struct uros_cap	cap;
	mach_port_t	h = MACH_PORT_NULL;

	memset(&cap, 0, sizeof(cap));
	if (cap_request(RESOURCE_GPU, resource, ops, 0, &cap) != KERN_SUCCESS)
		return MACH_PORT_NULL;
	if (gpu_handle_open(gc_gpu_port, (char *)&cap, sizeof(cap), resource,
			    ops, &h) != KERN_SUCCESS)
		h = MACH_PORT_NULL;
	return h;
}

/*
 * The handle in *slot, opened the first time, or MACH_PORT_NULL if it was
 * refused -- asked once: a manifest does not change while the task lives.
 *
 * ⚠️ A lock of its own and not a pthread mutex: bootstrap links this library
 * and its drain is no pthread.  An open happens once a resource, so the
 * waiting is rare.  Nothing here prints: on i386 a line printed goes through
 * the mirror below, which writes surface 0.
 */
static mach_port_t
gc_handle(mach_port_t *slot, int *refused, uint64_t resource, uint64_t ops)
{
	mach_port_t h;

	if (!gc_ready)
		return MACH_PORT_NULL;
	h = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
	if (h != MACH_PORT_NULL || __atomic_load_n(refused, __ATOMIC_ACQUIRE))
		return h;
	while (__atomic_exchange_n(&gc_opening, 1, __ATOMIC_ACQUIRE))
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1);
	if (*slot == MACH_PORT_NULL && !*refused) {
		h = gc_open(resource, ops);
		if (h == MACH_PORT_NULL)
			__atomic_store_n(refused, 1, __ATOMIC_RELEASE);
		else
			__atomic_store_n(slot, h, __ATOMIC_RELEASE);
	}
	h = *slot;
	__atomic_store_n(&gc_opening, 0, __ATOMIC_RELEASE);
	return h;
}

static mach_port_t
gc_surface_handle(uint32_t surface)
{
	if (surface >= GPU_TEXT_SURFACES)
		return MACH_PORT_NULL;
	return gc_handle(&gc_surface[surface], &gc_surface_refused[surface],
			 GPU_RES_SURFACE(GPU_TEXT_DEV, GPU_TEXT_DISP, surface),
			 GPU_CAP_SURFACE_WRITE);
}

static mach_port_t
gc_display_handle(void)
{
	return gc_handle(&gc_display, &gc_display_refused,
			 GPU_RES_DISPLAY(GPU_TEXT_DEV, GPU_TEXT_DISP),
			 GPU_CAP_DISPLAY_SCANOUT);
}

/* ============================================================
 * Sending.
 *
 * gpu_server.defs sends handle_puts, handle_set_active and handle_scroll
 * with MACH_SEND_TIMEOUT and a timeout of zero: a handle whose queue is
 * full drops the chunk rather than block the caller -- the semantic a log
 * mirror wants, the real log reaching the kernel console by the COM1 path.
 * It was done here by hand, a message built for text_puts with the token
 * in it, for the generated stub waited forever.
 * ============================================================ */

static void
gc_send(uint32_t surface, const char *buf, size_t len)
{
	mach_port_t h;

	if (buf == NULL || len == 0)
		return;
	h = gc_surface_handle(surface);
	if (h == MACH_PORT_NULL)
		return;
	if (len > GPU_BUF_MAX)
		len = GPU_BUF_MAX;
	(void)gpu_handle_puts(h, (char *)buf, (mach_msg_type_number_t)len);
}

void
gpu_console_puts_surface(uint32_t surface, const char *buf, size_t len)
{
	gc_send(surface, buf, len);
}

void
gpu_console_set_active_surface(uint32_t surface)
{
	mach_port_t h = gc_display_handle();

	if (h != MACH_PORT_NULL)
		(void)gpu_handle_set_active(h, surface);
}

void
gpu_console_scroll(int delta)
{
	mach_port_t h = gc_display_handle();

	if (h != MACH_PORT_NULL)
		(void)gpu_handle_scroll(h, delta);
}

/*
 * #204: answered once everything this task sent is drawn -- text_sync's
 * question, asked on a handle the task holds: the display's, or a
 * surface's.  KERN_FAILURE when it holds none.
 */
kern_return_t
gpu_console_sync(void)
{
	mach_port_t	h = __atomic_load_n(&gc_display, __ATOMIC_ACQUIRE);
	unsigned int	i;

	for (i = 0; h == MACH_PORT_NULL && i < GPU_TEXT_SURFACES; i++)
		h = __atomic_load_n(&gc_surface[i], __ATOMIC_ACQUIRE);
	if (h == MACH_PORT_NULL)
		return KERN_FAILURE;
	return gpu_handle_sync(h);
}

/* ============================================================
 * libsa_mach printf hook.  Adds the optional tag prefix at every
 * line break — without it, the screen would mix output from N
 * servers into an unreadable stream.
 *
 * The flush buffer libsa_mach hands us is at most PRINTF_BUFMAX (128
 * bytes) and is already \r\n-cooked.  We treat each call as one
 * "burst": tag once at the start, send the rest as-is.  Newlines in
 * the middle don't get re-tagged — keeps overhead low and matches
 * the way a serial console looks anyway.
 * ============================================================ */

#if !defined(__x86_64__)
static void
mirror_hook(const char *buf, size_t len)
{
	if (gc_tag_len > 0) {
		gc_send(0, gc_tag, gc_tag_len);
	}
	gc_send(0, buf, len);
}
#endif

/* ============================================================
 * Init
 * ============================================================ */

int
gpu_console_init(const char *tag)
{
	kern_return_t kr;

	if (gc_ready)
		return 0;

	kr = netname_look_up(name_server_port, "", "gpu", &gc_gpu_port);
	if (kr != KERN_SUCCESS)
		return -1;

	gc_ready = 1;

	/*
	 * #1103: the log's surface gets a line by ONE road.  On x86-64 every
	 * line a task prints reaches the kernel's log ring through the console
	 * (x86_64/cpu/console_cdev.c, #497), and bootstrap's drain draws the
	 * ring on the log's surface (servers/bootstrap/log_forwarder.c): a
	 * mirror here drew each line a second time, behind its tag.  On i386
	 * the ring holds the kernel's lines alone, and the mirror is the road a
	 * task's line takes to that surface.
	 *
	 * #204: and on i386 only a task its manifest lets write the log's
	 * surface has the mirror.  Its handle is opened here and not at the
	 * first line: the mirror runs inside printf, and cap_server's own
	 * printf would ask cap_server -- its one thread, printing.
	 */
#if defined(__x86_64__)
	(void)tag;
#else
	if (gc_surface_handle(0) != MACH_PORT_NULL) {
		if (tag != NULL && tag[0] != '\0') {
			size_t n = strlen(tag);
			if (n > GC_TAG_MAX) n = GC_TAG_MAX;
			gc_tag[0] = '[';
			memcpy(&gc_tag[1], tag, n);
			gc_tag[n + 1] = ']';
			gc_tag[n + 2] = ' ';
			gc_tag_len = n + 3;
		} else {
			gc_tag_len = 0;
		}
		printf_set_mirror(mirror_hook);
	}
#endif
	return 0;
}

void
gpu_console_puts(const char *buf, size_t len)
{
	gc_send(0, buf, len);
}

/* ============================================================
 * Async / retrying init (#209)
 *
 * Servers booted before gpu_server (today only cap_server) use
 * this so they don't have to think about bootstrap.conf order.
 * The worker thread is detached: nobody joins it, it exits as
 * soon as gpu_console_init() succeeds or the retry budget runs
 * out.
 * ============================================================ */

struct gpu_console_async_arg {
	char		tag[GC_TAG_MAX + 1];
	unsigned int	retry_us;
	unsigned int	max_tries;
};

static void *
gpu_console_async_worker(void *raw)
{
	struct gpu_console_async_arg *a = raw;
	unsigned int n;

	for (n = 0; n < a->max_tries; n++) {
		if (gc_ready)
			break;	/* somebody else won */
		if (gpu_console_init(a->tag) == 0)
			break;
		usleep(a->retry_us);
	}

	free(a);
	return NULL;
}

int
gpu_console_init_async(const char *tag,
		       unsigned int retry_ms,
		       unsigned int max_tries)
{
	pthread_t       tid;
	pthread_attr_t  attr;
	struct gpu_console_async_arg *a;
	int             rc;

	if (gc_ready)
		return 0;

	a = malloc(sizeof(*a));
	if (a == NULL)
		return -1;

	if (tag != NULL) {
		size_t n = strlen(tag);
		if (n > GC_TAG_MAX) n = GC_TAG_MAX;
		memcpy(a->tag, tag, n);
		a->tag[n] = '\0';
	} else {
		a->tag[0] = '\0';
	}
	a->retry_us  = (retry_ms ? retry_ms : 100u) * 1000u;
	a->max_tries = (max_tries ? max_tries : 50u);

	rc = pthread_attr_init(&attr);
	if (rc == 0)
		(void)pthread_attr_setdetachstate(&attr,
				PTHREAD_CREATE_DETACHED);

	rc = pthread_create(&tid, (rc == 0) ? &attr : NULL,
			    gpu_console_async_worker, a);
	(void)pthread_attr_destroy(&attr);

	if (rc != 0) {
		free(a);
		return -1;
	}
	return 0;
}
