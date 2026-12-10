/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * gpu_server/core.c — Resource registry + module orchestration.
 *
 * Owns:
 *   - the device table              (gpu_dev_id_t → struct gpu_device_entry)
 *   - the static-module registry    (back-end ops loaded at startup)
 *   - the discovery driver          (calls each module's probe/attach)
 *   - the cap_check stub            (real verification arrives in #197)
 *   - the text_puts internal sink   (text_render arrives in #196)
 *
 * 0.1.0 skeleton intentionally keeps tables flat and lock-free: the
 * gpu_server is single-threaded inside mach_msg_server today, and the
 * render thread that #196 introduces will own its own state.
 */

#include <mach.h>
#include <stdio.h>
#include <string.h>
#include <mach/cap_types.h>
#include "gpu_server.h"
#include "hal_server.h"	/* struct hal_device_info (#511) */
#include "hal.h"		/* the user half of hal.defs (#511) */

/* ================================================================
 * Device table
 *
 * Slot 0 is reserved as "invalid handle"; live entries use ids 1..N.
 * ================================================================ */

static struct gpu_device_entry devices[GPU_MAX_DEVICES];
static unsigned int             n_devices;	/* count of live entries */

static struct gpu_device_entry *
alloc_dev_slot(void)
{
	unsigned int i;

	/* slot 0 reserved for "invalid" sentinel */
	for (i = 1; i < GPU_MAX_DEVICES; i++) {
		if (!devices[i].in_use) {
			memset(&devices[i], 0, sizeof(devices[i]));
			devices[i].in_use = 1;
			devices[i].id     = (gpu_dev_id_t)i;
			return &devices[i];
		}
	}
	return NULL;
}

struct gpu_device_entry *
gpu_core_dev_lookup(gpu_dev_id_t id)
{
	if (id == 0 || id >= GPU_MAX_DEVICES)
		return NULL;
	if (!devices[id].in_use)
		return NULL;
	return &devices[id];
}

unsigned int
gpu_core_dev_count(void)
{
	return n_devices;
}

uint64_t
gpu_core_sum_scrolls(void)
{
	uint64_t total = 0;
	unsigned int i;

	for (i = 1; i < GPU_MAX_DEVICES; i++) {
		if (!devices[i].in_use)
			continue;
		if (devices[i].module == NULL)
			continue;
		if (devices[i].module->get_scroll_count == NULL)
			continue;
		total += devices[i].module->get_scroll_count(devices[i].priv);
	}
	return total;
}

int
gpu_core_dev_copy_all(struct gpu_device_info *out, unsigned int max)
{
	unsigned int i, n = 0;

	for (i = 1; i < GPU_MAX_DEVICES && n < max; i++) {
		if (devices[i].in_use) {
			out[n++] = devices[i].info;
		}
	}
	return (int)n;
}

/* ================================================================
 * Discovery
 *
 * 🔴 THIS USED TO PASS NULL AND IGNORE hal_port, and the comment that
 * stood here said why: "the vga module does not need HAL -- it claims the
 * legacy VGA framebuffer unconditionally".  That was true while mapping
 * 0xB8000 needed nothing but the master device port, and it is what #511
 * takes away.  A physical range belongs to a device now, and the kernel
 * maps it only for the task holding that device's claim -- so a module
 * that does not know which device it is driving cannot drive it.
 *
 * 🔑 The HAL was already being passed in and thrown away.  Asking it for
 * the display-class device is the thing the old comment said future
 * modules would do; the future is a module that has to name its device
 * in order to touch it.
 *
 * ⚠️ A NULL hint is still passed when the HAL has nothing, and that is
 * not a fallback to the old behaviour -- the module will simply fail to
 * claim and say so.  What it preserves is a boot with no HAL reaching
 * the same place it reached before, rather than stopping here.
 * ================================================================ */

#define GPU_HAL_MAX_DEVS	64
#define PCI_CLASS_DISPLAY_BYTE	0x03u

static const struct hal_device_info *
find_display_device(mach_port_t hal_port,
		    struct hal_device_info *out, unsigned int max)
{
	vm_offset_t                   buf = 0;
	mach_msg_type_number_t        bytes = 0;
	unsigned int                  n = 0, i;
	const struct hal_device_info *devs;
	const struct hal_device_info *found = NULL;

	if (hal_port == MACH_PORT_NULL)
		return NULL;

	if (hal_list_devices(hal_port, &buf, &bytes, &n) != KERN_SUCCESS)
		return NULL;

	devs = (const struct hal_device_info *)buf;
	if (n > max)
		n = max;
	for (i = 0; i < n; i++)
		if ((devs[i].class_rev >> 24) == PCI_CLASS_DISPLAY_BYTE) {
			out[0] = devs[i];
			found = &out[0];
			break;
		}

	/* The registry arrives out-of-line and is given back either way. */
	if (bytes != 0)
		(void)vm_deallocate(mach_task_self(), buf, bytes);
	return found;
}

void
gpu_core_run_discovery(const gpu_module_ops_t * const *modules,
		       unsigned int n_modules,
		       mach_port_t hal_port)
{
	unsigned int m;
	struct hal_device_info        display;
	const struct hal_device_info *hint;

	if (modules == NULL || n_modules == 0) {
		printf("gpu_server: no back-end modules loaded — discovery "
		       "skipped\n");
		return;
	}

	hint = find_display_device(hal_port, &display, GPU_HAL_MAX_DEVS);
	if (hint != NULL)
		printf("gpu_server: HAL names %u:%u.%u class 0x%06x as the "
		       "display device\n",
		       (unsigned)hint->bus, (unsigned)hint->slot,
		       (unsigned)hint->func,
		       (unsigned)(hint->class_rev >> 8));
	else
		printf("gpu_server: the HAL named no display device — a "
		       "module that must claim one will say so\n");

	for (m = 0; m < n_modules; m++) {
		const gpu_module_ops_t *ops = modules[m];
		void *priv;
		struct gpu_device_entry *dev;

		if (ops == NULL)
			continue;
		if (ops->abi_version != GPU_MODULE_ABI_VERSION) {
			printf("gpu_server: rejecting module \"%s\" — "
			       "ABI %u != %u\n",
			       ops->name ? ops->name : "(unnamed)",
			       (unsigned)ops->abi_version,
			       (unsigned)GPU_MODULE_ABI_VERSION);
			continue;
		}
		if (ops->probe == NULL)
			continue;
		priv = ops->probe(hint);
		if (priv == NULL)
			continue;

		dev = alloc_dev_slot();
		if (dev == NULL) {
			printf("gpu_server: device table full, "
			       "skipping \"%s\"\n", ops->name);
			if (ops->detach)
				ops->detach(priv);
			continue;
		}

		dev->module = ops;
		dev->priv   = priv;
		dev->info.id          = dev->id;
		dev->info.pci_bdf     = 0;
		dev->info.vendor_device = 0;
		strncpy(dev->info.module_name, ops->name,
			GPU_DEV_NAME_LEN - 1);
		dev->info.module_name[GPU_DEV_NAME_LEN - 1] = '\0';

		if (ops->attach != NULL && ops->attach(priv) < 0) {
			printf("gpu_server: module \"%s\" attach failed\n",
			       ops->name);
			dev->in_use = 0;
			continue;
		}
		/*
		 * #970: counted once attached.  Asked before, the display
		 * module answered 0, its session not yet open; vga's count
		 * is fixed, which hid the order.
		 */
		dev->info.n_displays  = (ops->display_count != NULL)
					? ops->display_count(priv) : 0;

		n_devices++;
		printf("gpu_server: device %u attached "
		       "(module=\"%s\", n_displays=%u)\n",
		       (unsigned)dev->id, ops->name,
		       (unsigned)dev->info.n_displays);
	}
}

/* ================================================================
 * Capability check (#197)
 *
 * Routes every Mach RPC through urmach_cap_verify — same UrMach
 * fast-path block_device_server uses for partition I/O.  The token
 * blob the client passes over MIG is a wire-format `struct uros_cap`;
 * we memcpy into a stack copy and hand it to the kernel trap.
 *
 * #204: a call with no token is refused, as one with a token of any size
 * but sizeof(struct uros_cap) is.  An empty one passed, for every routine:
 * the comment here said it was for the bootstrap log_forwarder before its
 * cap was issued, and since #198 libgpu_console asks for one before it
 * writes anything, so the only callers it let in were ones with no
 * capability at all -- any task that could look up "gpu" wrote any surface,
 * switched and scrolled the screen, opened a device and read the stats.
 * ================================================================ */

#include <mach/mach_traps.h>	/* the traps, declared once (#426) */

/*
 * #204: the calls refused, by this check or by a handle's (handle.c).  A
 * simpleroutine has no reply to say it in, so gpu_stats counts them.
 */
static uint64_t gpu_core_refused;

void
gpu_core_refusal(void)
{
	__atomic_add_fetch(&gpu_core_refused, 1, __ATOMIC_RELAXED);
}

uint64_t
gpu_core_refusals(void)
{
	return __atomic_load_n(&gpu_core_refused, __ATOMIC_RELAXED);
}

/*
 * #204: checked for RESOURCE_GPU, a type cap_server models, and for the
 * resource the call touches, by its id in fields (gpu/gpu_types.h).  The
 * type was the tag 'GPU\0', which cap_server issued to anyone, and the id
 * 0 at every text-plane call: any holder wrote any VT.
 */
int
gpu_core_cap_check(const char *token, unsigned int token_count,
		   uint64_t op, uint64_t resource_id)
{
	struct uros_cap cap;
	kern_return_t kr;

	if (token == NULL || token_count == 0 ||	/* #204: no token, no call */
	    token_count != sizeof(struct uros_cap)) {
		gpu_core_refusal();
		return -1;
	}

	memcpy(&cap, token, sizeof(cap));
	kr = urmach_cap_verify(&cap, gpu_request_sender,	/* #747 */
			       RESOURCE_GPU, (uint32_t)op,
			       resource_id);	/* #599: typed */
	/*
	 * ⚠️ "refused", not "FAIL", as the block server says it (#744): turning
	 * a token away is this check working -- gpu_test provokes it on purpose
	 * -- and the harness reads a FAIL in a boot's log as the boot failing.
	 */
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: refused a call: its token does not grant "
		       "op=0x%llx on 0x%llx (kr=%d, #204)\n",
		       (unsigned long long)op,
		       (unsigned long long)resource_id, (int)kr);
		gpu_core_refusal();
		return -1;
	}
	return 0;
}

/*
 * #204: the text plane's resource a token names, by the token's own id: a
 * surface of the text plane, with GPU_CAP_SURFACE_WRITE, or its display,
 * with GPU_CAP_DISPLAY_SCANOUT -- for a call that touches the text plane as
 * a whole, as text_sync does.  -1 for any other token, counted.
 */
int
gpu_core_cap_check_text_plane(const char *token, unsigned int token_count)
{
	struct uros_cap cap;
	uint64_t op;

	if (token == NULL || token_count != sizeof(struct uros_cap)) {
		gpu_core_refusal();
		return -1;
	}
	memcpy(&cap, token, sizeof(cap));
	op = gpu_core_text_plane_op(cap.resource_id);
	if (op == 0) {
		gpu_core_refusal();
		return -1;
	}
	return gpu_core_cap_check(token, token_count, op, cap.resource_id);
}

/*
 * #204: what a resource of the text plane is checked for -- writing, for one
 * of its surfaces; showing and scrolling, for its display -- or 0 when the id
 * names no resource of it.  The text plane is named on GPU_TEXT_DEV's display
 * GPU_TEXT_DISP whether or not a module draws it: with none, a VT's text
 * still reaches the console (gpu_core_text_puts()).
 */
uint64_t
gpu_core_text_plane_op(uint64_t resource_id)
{
	if (GPU_RES_DEV_OF(resource_id) != GPU_TEXT_DEV ||
	    GPU_RES_DISP_OF(resource_id) != GPU_TEXT_DISP)
		return 0;
	if (GPU_RES_KIND_OF(resource_id) == GPU_RES_KIND_SURFACE &&
	    GPU_RES_INDEX_OF(resource_id) < GPU_TEXT_SURFACES)
		return GPU_CAP_SURFACE_WRITE;
	if (GPU_RES_KIND_OF(resource_id) == GPU_RES_KIND_DISPLAY &&
	    GPU_RES_INDEX_OF(resource_id) == 0)
		return GPU_CAP_DISPLAY_SCANOUT;
	return 0;
}

/* ================================================================
 * Per-cap handle table (#202)
 *
 * One row per (cap_id, dev_id) opened by a client.  device_open
 * inserts; device_close removes; cap_revoke_notify walks and frees
 * every row carrying the revoked cap_id.  The table is intentionally
 * small (GPU_MAX_HANDLES) — a single VGA in 0.1.0 has at most one
 * "real" client (the bootstrap log_forwarder), so 32 rows leave room
 * for the test harnesses that #197/#202 wires.
 *
 * Single-threaded server: lock-free reads/writes are correct here —
 * the dispatch loop in main.c serialises every MIG handler and the
 * cap_revoke_notify message lands on the same thread.  When the
 * render thread starts touching this table (post-0.2 BO lifetimes)
 * the access pattern grows a lock; today it does not.
 * ================================================================ */

struct gpu_handle {
	int		in_use;
	uint64_t	cap_id;
	gpu_dev_id_t	dev_id;
};

static struct gpu_handle handles[GPU_MAX_HANDLES];

static struct gpu_handle *
handle_lookup(uint64_t cap_id, gpu_dev_id_t dev_id)
{
	unsigned int i;

	for (i = 0; i < GPU_MAX_HANDLES; i++) {
		if (handles[i].in_use &&
		    handles[i].cap_id == cap_id &&
		    handles[i].dev_id == dev_id)
			return &handles[i];
	}
	return NULL;
}

int
gpu_core_handle_open(uint64_t cap_id, gpu_dev_id_t dev_id)
{
	unsigned int i;

	if (handle_lookup(cap_id, dev_id) != NULL) {
		/* Duplicate open of (cap, dev): caller is confused.
		 * Don't error — treat as no-op, the table still has the
		 * row and revocation will tear it down once. */
		return 0;
	}
	for (i = 0; i < GPU_MAX_HANDLES; i++) {
		if (!handles[i].in_use) {
			handles[i].in_use = 1;
			handles[i].cap_id = cap_id;
			handles[i].dev_id = dev_id;
			return 0;
		}
	}
	printf("gpu_server: handle table full, rejecting open "
	       "cap=%llu dev=%u\n",
	       (unsigned long long)cap_id, (unsigned)dev_id);
	return -1;
}

int
gpu_core_handle_close(uint64_t cap_id, gpu_dev_id_t dev_id)
{
	struct gpu_handle *h = handle_lookup(cap_id, dev_id);
	if (h == NULL)
		return -1;
	h->in_use = 0;
	h->cap_id = 0;
	h->dev_id = 0;
	return 0;
}

unsigned int
gpu_core_handle_revoke(uint64_t cap_id)
{
	unsigned int i, freed = 0;

	for (i = 0; i < GPU_MAX_HANDLES; i++) {
		if (handles[i].in_use && handles[i].cap_id == cap_id) {
			handles[i].in_use = 0;
			handles[i].cap_id = 0;
			handles[i].dev_id = 0;
			freed++;
		}
	}
	return freed;
}

/* ================================================================
 * Core init
 * ================================================================ */

int
gpu_core_init(void)
{
	memset(devices, 0, sizeof(devices));
	memset(handles, 0, sizeof(handles));
	n_devices = 0;
	return 0;
}

/* ================================================================
 * Text plane
 *
 * What a surface is given -- each chunk text_render.c's worker takes,
 * or the text itself before the worker is up -- goes to the first
 * attached device whose module draws text (#196).
 * ================================================================ */

/*
 * #1108: when no module draws text.  What reaches surface 0 is the kernel's
 * log, by bootstrap's drain, and on i386 a task's line, by libgpu_console's
 * mirror: the console has each of them already.  Printed here, as it was, it
 * went into the log the drain reads and came back, to be printed again behind
 * one more "text_puts(N): ", for as long as the boot lasted -- some 500 lines
 * a boot in the 8 boots of #1108's union's merge test where gpu_server had
 * named no display.  So surface 0's text is dropped, and that is said once.
 * A VT's text is printed still, a line a call: the line reaches surface 0 by
 * the drain, and ends there.
 */
static int gpu_core_log_drop_said;

void
gpu_core_text_puts(uint32_t surface, const char *buf, size_t len)
{
	unsigned int i;

	if (buf == NULL || len == 0)
		return;

	/* Route to the first attached device whose module supports
	 * text_puts: the vga module on i386, the display module on x86-64
	 * (#970).  A module may decline (text_puts == NULL), and with none
	 * left the text goes where the comment above the function says.
	 * `surface` selects the virtual text surface (#204/#364): 0 = system
	 * console, others = on-screen VTs. */
	for (i = 1; i < GPU_MAX_DEVICES; i++) {
		struct gpu_device_entry *dev = gpu_core_dev_lookup(i);
		if (dev == NULL)
			continue;
		if (dev->module == NULL || dev->module->text_puts == NULL)
			continue;
		(void)dev->module->text_puts(dev->priv, surface, buf, len);
		return;
	}

	if (surface == 0) {
		if (__atomic_exchange_n(&gpu_core_log_drop_said, 1,
					__ATOMIC_RELAXED) == 0)
			printf("gpu_server: no module draws text, so the log's "
			       "surface is not drawn -- the console has the log "
			       "(#1108)\n");
		return;
	}

	/* A VT's text, with no module to draw it: through the console, so
	 * that it still reaches the user. */
	{
		char line[128];
		size_t n = (len < sizeof(line) - 1) ? len : sizeof(line) - 1;
		memcpy(line, buf, n);
		line[n] = '\0';
		printf("gpu_server: text_puts(%u): %s\n", (unsigned)len, line);
	}
}

/* ================================================================
 * VT switch (#204/#364): make `surface` the one scanned out to the
 * physical display.  Routes to the first module that supports it;
 * single-surface modules (no text_set_active) return -1 harmlessly.
 * ================================================================ */

int
gpu_core_text_set_active(uint32_t surface)
{
	unsigned int i;

	for (i = 1; i < GPU_MAX_DEVICES; i++) {
		struct gpu_device_entry *dev = gpu_core_dev_lookup(i);
		if (dev == NULL || dev->module == NULL)
			continue;
		if (dev->module->text_set_active == NULL)
			continue;
		return dev->module->text_set_active(dev->priv, surface);
	}
	return -1;
}

uint32_t
gpu_core_text_surface_count(void)
{
	unsigned int i;

	for (i = 1; i < GPU_MAX_DEVICES; i++) {
		struct gpu_device_entry *dev = gpu_core_dev_lookup(i);
		if (dev == NULL || dev->module == NULL)
			continue;
		if (dev->module->text_surface_count == NULL)
			continue;
		return dev->module->text_surface_count(dev->priv);
	}
	return 1;
}

int
gpu_core_text_scroll(int delta)
{
	unsigned int i;

	for (i = 1; i < GPU_MAX_DEVICES; i++) {
		struct gpu_device_entry *dev = gpu_core_dev_lookup(i);
		if (dev == NULL || dev->module == NULL)
			continue;
		if (dev->module->text_scroll == NULL)
			continue;
		return dev->module->text_scroll(dev->priv, delta);
	}
	return -1;
}

/*
 * #970: every attached module that keeps its display through a driver, asked
 * to make it its own again -- the worker's, after a driver's port died.
 */
void
gpu_core_text_refresh(void)
{
	unsigned int i;

	for (i = 1; i < GPU_MAX_DEVICES; i++) {
		struct gpu_device_entry *dev = gpu_core_dev_lookup(i);

		if (dev == NULL || dev->module == NULL ||
		    dev->module->refresh == NULL)
			continue;
		(void)dev->module->refresh(dev->priv);
	}
}
