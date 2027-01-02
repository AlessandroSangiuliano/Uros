/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * gpu_server/gpu_mig.c — Server-side handlers for gpu_server.defs.
 *
 * Naming follows the `gpu_` server prefix declared in gpu_server.defs,
 * so MIG wires the demux in main.c straight to these functions.
 *
 * 0.1.0 (#194) is a skeleton:
 *   - text_puts and query_devices have real (minimal) implementations.
 *   - everything else returns KERN_FAILURE so clients can probe
 *     the surface but cannot do anything destructive.
 *
 * Subsequent issues fill them in:
 *   #195 vga module       — display_set_mode/display_scanout become real
 *                            for the lone VGA device
 *   #196 text_render      — text_puts becomes real (cell grid + scroll)
 *   #197 cap_server glue  — gpu_core_cap_check stops returning 0
 *   future                — bo_alloc/bo_free/context_create
 */

#include <mach.h>
#include <mach/kern_return.h>
#include <mach/gpu_stats.h>
#include <mach/cap_types.h>
#include <stdio.h>
#include <string.h>
#include "gpu_server.h"

/*
 * Pull the cap_id out of the wire-format `struct uros_cap` token the
 * client passed.  device_open / device_close need it to key the
 * handle table; gpu_core_cap_check has already validated the token
 * size by the time we read it.  Returns 0 on token-less callers
 * (handle table won't track them).
 */
static uint64_t
cap_id_from_token(const char *token, mach_msg_type_number_t cnt)
{
	struct uros_cap cap;

	if (token == NULL || cnt != sizeof(cap))
		return 0;
	memcpy(&cap, token, sizeof(cap));
	return cap.cap_id;
}

/* MIG generates a leading mach_port_t argument named gpu_port even
 * for simpleroutines; we just acknowledge and ignore it. */

/* ============================================================
 * Text plane
 * ============================================================ */

kern_return_t
gpu_text_puts(mach_port_t gpu_port,
	      char *cap, mach_msg_type_number_t cap_count,
	      char *buf, mach_msg_type_number_t buf_count)
{
	(void)gpu_port;

	/* Cap check up front so a forged token is rejected before we
	 * touch the queue.  #204: writing the log's surface, 0, of the text
	 * plane -- it was GPU_CAP_DISPLAY_SCANOUT on resource 0, which every
	 * text-plane call asked, so a token for any of them did all of them. */
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_SURFACE_WRITE,
			       GPU_RES_SURFACE(GPU_TEXT_DEV, GPU_TEXT_DISP,
					       0)) != 0)
		return KERN_PROTECTION_FAILURE;

	/* Hand off to the text_render worker.  This is a MIG
	 * simpleroutine, so any blocking here would push the cost of
	 * VGA paint onto the producer — design doc §11.3 rule 2
	 * forbids that. */
	gpu_text_render_enqueue(buf, (size_t)buf_count);
	return KERN_SUCCESS;
}

/*
 * text_puts_on / text_set_active (#204/#364) — surface-addressed text
 * plane.  #204: each asks for the resource it touches -- writing that
 * surface, or showing and scrolling the display -- where all of them asked
 * resource 0, so that any holder of the text-write cap addressed any VT.
 */
kern_return_t
gpu_text_puts_on(mach_port_t gpu_port,
		 char *cap, mach_msg_type_number_t cap_count,
		 uint32_t surface,
		 char *buf, mach_msg_type_number_t buf_count)
{
	(void)gpu_port;

	if (surface >= GPU_TEXT_SURFACES) {
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_SURFACE_WRITE,
			       GPU_RES_SURFACE(GPU_TEXT_DEV, GPU_TEXT_DISP,
					       surface)) != 0)
		return KERN_PROTECTION_FAILURE;

	gpu_text_render_enqueue_surface(surface, buf, (size_t)buf_count);
	return KERN_SUCCESS;
}

kern_return_t
gpu_text_set_active(mach_port_t gpu_port,
		    char *cap, mach_msg_type_number_t cap_count,
		    uint32_t surface)
{
	(void)gpu_port;

	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_DISPLAY_SCANOUT,
			       GPU_RES_DISPLAY(GPU_TEXT_DEV,
					       GPU_TEXT_DISP)) != 0)
		return KERN_PROTECTION_FAILURE;

	gpu_text_render_set_active(surface);	/* #499: the worker makes it */
	return KERN_SUCCESS;
}

kern_return_t
gpu_text_scroll(mach_port_t gpu_port,
		char *cap, mach_msg_type_number_t cap_count,
		int delta)
{
	(void)gpu_port;

	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_DISPLAY_SCANOUT,
			       GPU_RES_DISPLAY(GPU_TEXT_DEV,
					       GPU_TEXT_DISP)) != 0)
		return KERN_PROTECTION_FAILURE;

	gpu_text_render_scroll(delta);		/* #499: the worker makes it */
	return KERN_SUCCESS;
}

/*
 * #970: text_sync, answered once the worker has drawn what came before.  The
 * dispatch thread waits here, and the worker never waits for it, so the wait
 * ends: a request from the same sender sent earlier was taken before this one.
 * #204: a token for the text plane -- one of its surfaces or its display --
 * checked for the resource it names.
 */
kern_return_t
gpu_text_sync(mach_port_t gpu_port,
	      char *cap, mach_msg_type_number_t cap_count)
{
	(void)gpu_port;

	if (gpu_core_cap_check_text_plane(cap, cap_count) != 0)
		return KERN_PROTECTION_FAILURE;

	gpu_text_render_sync();
	return KERN_SUCCESS;
}

/* ============================================================
 * Device queries
 * ============================================================ */

kern_return_t
gpu_query_devices(mach_port_t gpu_port,
		  vm_offset_t *devices, mach_msg_type_number_t *devices_count,
		  uint32_t *n_devices)
{
	unsigned int n = gpu_core_dev_count();
	vm_size_t bytes;
	vm_offset_t buf;
	kern_return_t kr;

	(void)gpu_port;

	bytes = (vm_size_t)n * sizeof(struct gpu_device_info);
	if (bytes == 0) {
		*devices = 0;
		*devices_count = 0;
		*n_devices = 0;
		return KERN_SUCCESS;
	}

	buf = 0;
	kr = vm_allocate(mach_task_self(), &buf, bytes, TRUE);
	if (kr != KERN_SUCCESS)
		return kr;

	(void)gpu_core_dev_copy_all((struct gpu_device_info *)buf, n);

	*devices = buf;
	*devices_count = (mach_msg_type_number_t)bytes;
	*n_devices = (uint32_t)n;
	return KERN_SUCCESS;
}

kern_return_t
gpu_device_open(mach_port_t gpu_port,
		char *cap, mach_msg_type_number_t cap_count,
		uint32_t dev_id)
{
	struct gpu_device_entry *dev;

	(void)gpu_port;

	if (dev_id > GPU_RES_DEV_MAX) {		/* #204: the id's field */
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_DEV_OPEN,
			       GPU_RES_DEVICE(dev_id)) != 0)
		return KERN_PROTECTION_FAILURE;

	dev = gpu_core_dev_lookup((gpu_dev_id_t)dev_id);
	if (dev == NULL)
		return KERN_INVALID_ARGUMENT;

	/* #202: register the (cap_id, dev_id) pair so cap_revoke_notify
	 * can tear it down when cap_server revokes the issuing cap.  A
	 * full table is the only failure mode; a token-less open, which
	 * shared row 0, is refused since #204. */
	if (gpu_core_handle_open(cap_id_from_token(cap, cap_count),
				 (gpu_dev_id_t)dev_id) < 0)
		return KERN_RESOURCE_SHORTAGE;
	return KERN_SUCCESS;
}

kern_return_t
gpu_device_close(mach_port_t gpu_port,
		 char *cap, mach_msg_type_number_t cap_count,
		 uint32_t dev_id)
{
	(void)gpu_port;

	if (dev_id > GPU_RES_DEV_MAX) {		/* #204: the id's field */
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_DEV_OPEN,
			       GPU_RES_DEVICE(dev_id)) != 0)
		return KERN_PROTECTION_FAILURE;

	if (gpu_core_handle_close(cap_id_from_token(cap, cap_count),
				  (gpu_dev_id_t)dev_id) < 0)
		return KERN_INVALID_ARGUMENT;
	return KERN_SUCCESS;
}

kern_return_t
gpu_query_displays(mach_port_t gpu_port,
		   uint32_t dev_id,
		   vm_offset_t *displays, mach_msg_type_number_t *displays_count,
		   uint32_t *n_displays)
{
	struct gpu_device_entry *dev;
	uint32_t n;
	vm_size_t bytes;
	vm_offset_t buf;
	kern_return_t kr;
	uint32_t i;
	gpu_mode_t *modes;

	(void)gpu_port;

	dev = gpu_core_dev_lookup((gpu_dev_id_t)dev_id);
	if (dev == NULL)
		return KERN_INVALID_ARGUMENT;

	n = dev->info.n_displays;
	bytes = (vm_size_t)n * sizeof(gpu_mode_t);
	if (bytes == 0) {
		*displays = 0;
		*displays_count = 0;
		*n_displays = 0;
		return KERN_SUCCESS;
	}

	buf = 0;
	kr = vm_allocate(mach_task_self(), &buf, bytes, TRUE);
	if (kr != KERN_SUCCESS)
		return kr;

	modes = (gpu_mode_t *)buf;
	memset(modes, 0, bytes);
	for (i = 0; i < n; i++) {
		/* Skeleton: report a fake 80x25 text mode for slot 0; the
		 * real values come from module->display_get when #195
		 * lands. */
		modes[i].kind   = GPU_MODE_TEXT;
		modes[i].width  = 80;
		modes[i].height = 25;
	}

	*displays = buf;
	*displays_count = (mach_msg_type_number_t)bytes;
	*n_displays = n;
	return KERN_SUCCESS;
}

/* ============================================================
 * Display ops — stubs in 0.1.0
 * ============================================================ */

kern_return_t
gpu_display_set_mode(mach_port_t gpu_port,
		     char *cap, mach_msg_type_number_t cap_count,
		     uint32_t dev_id, uint32_t disp_id,
		     uint32_t width, uint32_t height, uint32_t bpp)
{
	(void)gpu_port; (void)dev_id; (void)disp_id;
	(void)width; (void)height; (void)bpp;

	if (dev_id > GPU_RES_DEV_MAX || disp_id > GPU_RES_DISP_MAX) {
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_DISPLAY_MODESET,
			       GPU_RES_DISPLAY(dev_id, disp_id)) != 0)
		return KERN_PROTECTION_FAILURE;
	return KERN_FAILURE;
}

kern_return_t
gpu_display_scanout(mach_port_t gpu_port,
		    char *cap, mach_msg_type_number_t cap_count,
		    uint32_t dev_id, uint32_t disp_id, uint32_t bo_id)
{
	(void)gpu_port; (void)dev_id; (void)disp_id; (void)bo_id;

	if (dev_id > GPU_RES_DEV_MAX || disp_id > GPU_RES_DISP_MAX) {
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_DISPLAY_SCANOUT,
			       GPU_RES_DISPLAY(dev_id, disp_id)) != 0)
		return KERN_PROTECTION_FAILURE;
	return KERN_FAILURE;
}

/* ============================================================
 * Buffer-object ops — stubs in 0.1.0
 * ============================================================ */

kern_return_t
gpu_bo_alloc(mach_port_t gpu_port,
	     char *cap, mach_msg_type_number_t cap_count,
	     uint32_t dev_id, uint32_t size, uint32_t flags,
	     uint32_t *bo_id)
{
	(void)gpu_port; (void)dev_id; (void)size; (void)flags;

	*bo_id = 0;
	if (dev_id > GPU_RES_DEV_MAX) {
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	/* #204: a buffer object is made on its device */
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_BO_RW,
			       GPU_RES_DEVICE(dev_id)) != 0)
		return KERN_PROTECTION_FAILURE;
	return KERN_FAILURE;
}

kern_return_t
gpu_bo_free(mach_port_t gpu_port,
	    char *cap, mach_msg_type_number_t cap_count,
	    uint32_t dev_id, uint32_t bo_id)
{
	(void)gpu_port; (void)dev_id; (void)bo_id;

	if (dev_id > GPU_RES_DEV_MAX) {
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_BO_RW,
			       GPU_RES_BO(dev_id, bo_id)) != 0)
		return KERN_PROTECTION_FAILURE;
	return KERN_FAILURE;
}

/* ============================================================
 * Context ops — stubs in 0.1.0
 * ============================================================ */

kern_return_t
gpu_context_create(mach_port_t gpu_port,
		   char *cap, mach_msg_type_number_t cap_count,
		   uint32_t dev_id, uint32_t *ctx_id)
{
	(void)gpu_port; (void)dev_id;

	*ctx_id = 0;
	if (dev_id > GPU_RES_DEV_MAX) {
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	/* #204: a context is made on its device */
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_CTX_SUBMIT,
			       GPU_RES_DEVICE(dev_id)) != 0)
		return KERN_PROTECTION_FAILURE;
	return KERN_FAILURE;
}

kern_return_t
gpu_context_destroy(mach_port_t gpu_port,
		    char *cap, mach_msg_type_number_t cap_count,
		    uint32_t dev_id, uint32_t ctx_id)
{
	(void)gpu_port; (void)dev_id; (void)ctx_id;

	if (dev_id > GPU_RES_DEV_MAX) {
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_CTX_SUBMIT,
			       GPU_RES_CONTEXT(dev_id, ctx_id)) != 0)
		return KERN_PROTECTION_FAILURE;
	return KERN_FAILURE;
}

/* ============================================================
 * Diagnostics (#203)
 * ============================================================ */

static void
stats_fill(char *stats, mach_msg_type_number_t *stats_count)
{
	struct gpu_stats s;
	uint64_t	 taken, drawn;

	gpu_text_render_chunks(&taken, &drawn);
	memset(&s, 0, sizeof(s));
	s.version			   = GPU_STATS_VERSION;
	s.devices_attached		   = gpu_core_dev_count();
	s.text_render_drops		   = gpu_text_render_drops();
	s.text_render_chunks_processed	   = drawn;		/* #1125 */
	s.text_render_chunks_taken	   = taken;
	s.scroll_count			   = gpu_core_sum_scrolls();
	s.calls_refused			   = gpu_core_refusals();	/* #204 */
	s.handles_open			   = gpu_port_handles_open();

	memcpy(stats, &s, sizeof(s));
	*stats_count = (mach_msg_type_number_t)sizeof(s);
}

kern_return_t
gpu_query_stats(mach_port_t gpu_port,
		char *cap, mach_msg_type_number_t cap_count,
		char *stats, mach_msg_type_number_t *stats_count)
{
	struct uros_cap tok;

	(void)gpu_port;

	/*
	 * Cap-gated: this surface exposes internal counters, so we restrict it
	 * to admin holders.  The stats are server-wide: #204, a token for
	 * administering one of the devices gpu_server attached, by the id the
	 * token names -- it asked resource 0 of the 'GPU\0' tag, which anyone
	 * was issued.
	 */
	if (cap == NULL || cap_count != sizeof(tok)) {
		gpu_core_refusal();
		return KERN_PROTECTION_FAILURE;
	}
	memcpy(&tok, cap, sizeof(tok));
	if (GPU_RES_KIND_OF(tok.resource_id) != GPU_RES_KIND_DEVICE ||
	    GPU_RES_DISP_OF(tok.resource_id) != 0 ||
	    GPU_RES_INDEX_OF(tok.resource_id) != 0 ||
	    gpu_core_dev_lookup((gpu_dev_id_t)
				GPU_RES_DEV_OF(tok.resource_id)) == NULL) {
		gpu_core_refusal();
		return KERN_PROTECTION_FAILURE;
	}
	if (gpu_core_cap_check(cap, cap_count, GPU_CAP_DEV_ADMIN,
			       tok.resource_id) != 0)
		return KERN_PROTECTION_FAILURE;

	stats_fill(stats, stats_count);
	return KERN_SUCCESS;
}

/* ============================================================
 * Handles (#204) -- see handle.c.  The routines above ask a token at
 * every call; these ask the handle the request came on, whose token was
 * verified when it was opened and is asked again only when the kernel's
 * revocation epoch has moved.  Each refusal is counted (gpu_stats), as a
 * simpleroutine has no reply to carry it.
 * ============================================================ */

kern_return_t
gpu_handle_open(mach_port_t gpu_port,
		char *cap, mach_msg_type_number_t cap_count,
		uint64_t resource, uint64_t ops, mach_port_t *handle)
{
	(void)gpu_port;
	return gpu_port_handle_open(cap, cap_count, resource, ops, handle);
}

kern_return_t
gpu_handle_puts(mach_port_t handle,
		char *buf, mach_msg_type_number_t buf_count)
{
	struct gpu_port_handle *h =
		gpu_port_handle_for(handle, GPU_CAP_SURFACE_WRITE);

	if (h == NULL)
		return KERN_PROTECTION_FAILURE;
	gpu_text_render_enqueue_surface((uint32_t)GPU_RES_INDEX_OF(h->resource),
					buf, (size_t)buf_count);
	return KERN_SUCCESS;
}

kern_return_t
gpu_handle_set_active(mach_port_t handle, uint32_t surface)
{
	if (gpu_port_handle_for(handle, GPU_CAP_DISPLAY_SCANOUT) == NULL)
		return KERN_PROTECTION_FAILURE;
	if (surface >= GPU_TEXT_SURFACES) {
		gpu_core_refusal();
		return KERN_INVALID_ARGUMENT;
	}
	gpu_text_render_set_active(surface);	/* #499: the worker makes it */
	return KERN_SUCCESS;
}

kern_return_t
gpu_handle_scroll(mach_port_t handle, int delta)
{
	if (gpu_port_handle_for(handle, GPU_CAP_DISPLAY_SCANOUT) == NULL)
		return KERN_PROTECTION_FAILURE;
	gpu_text_render_scroll(delta);		/* #499: the worker makes it */
	return KERN_SUCCESS;
}

kern_return_t
gpu_handle_sync(mach_port_t handle)
{
	struct gpu_port_handle *h = gpu_port_handle_for(handle, 0);

	/* Any handle on the text plane: one of its surfaces, or its display. */
	if (h == NULL)
		return KERN_PROTECTION_FAILURE;
	if (gpu_core_text_plane_op(h->resource) == 0) {
		gpu_core_refusal();
		return KERN_PROTECTION_FAILURE;
	}
	gpu_text_render_sync();
	return KERN_SUCCESS;
}

kern_return_t
gpu_handle_query_stats(mach_port_t handle,
		       char *stats, mach_msg_type_number_t *stats_count)
{
	if (gpu_port_handle_for(handle, GPU_CAP_DEV_ADMIN) == NULL)
		return KERN_PROTECTION_FAILURE;
	stats_fill(stats, stats_count);
	return KERN_SUCCESS;
}
