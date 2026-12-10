/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * gpu_types.h — Public types shared between gpu_server, its back-end
 * modules, and gpu_server clients.
 *
 * See docs/gpu_server_design.md §3 (resource model) and §5 (capability
 * model).  This header is part of the stable export surface; bumping any
 * of the GPU_*_VERSION constants signals a non-backwards-compatible
 * change.
 */

#ifndef _GPU_GPU_TYPES_H_
#define _GPU_GPU_TYPES_H_

#include <stdint.h>

/* ============================================================
 * Versioning
 * ============================================================ */

#define GPU_TYPES_VERSION	2u	/* #204: RESOURCE_GPU, ids in fields */

/* ============================================================
 * Opaque handles passed across the Mach control plane.
 *
 * A `gpu_handle_t` is server-local (per gpu_server task instance).
 * Clients keep them as opaque integers; revocation invalidates them.
 * ============================================================ */

typedef uint32_t	gpu_dev_id_t;	/* index into gpu_server device table */
typedef uint32_t	gpu_disp_id_t;	/* per-device display index */
typedef uint32_t	gpu_bo_id_t;	/* per-context buffer-object index */
typedef uint32_t	gpu_ctx_id_t;	/* per-task context index */
typedef uint64_t	gpu_fence_id_t;	/* monotonic per-context fence */

/* ============================================================
 * Display modes
 *
 * The 0.1.0 vga back-end exposes a single fixed text mode and (when
 * BGA/Bochs DISPI is wired up later) one linear framebuffer mode.
 * Future drivers will report a list of these.
 * ============================================================ */

#define GPU_MODE_TEXT		0u	/* width=cols, height=rows, bpp=0 */
#define GPU_MODE_LINEAR		1u	/* width/height in pixels, bpp matters */

typedef struct gpu_mode {
	uint32_t	kind;		/* GPU_MODE_TEXT | GPU_MODE_LINEAR */
	uint32_t	width;
	uint32_t	height;
	uint32_t	bpp;		/* 0 for text, 8/16/24/32 for linear */
	uint32_t	refresh_mhz;	/* 0 if unknown / N/A */
	uint32_t	flags;
} gpu_mode_t;

/* ============================================================
 * Buffer-object flags
 *
 * The 0.1.0 vga back-end ignores everything except SCANOUT (text mode
 * has a single implicit BO at 0xB8000).  Real drivers will care.
 * ============================================================ */

#define GPU_BO_FLAG_SCANOUT		(1u << 0)
#define GPU_BO_FLAG_LINEAR		(1u << 1)
#define GPU_BO_FLAG_TILED		(1u << 2)
#define GPU_BO_FLAG_CACHED		(1u << 3)	/* default: WC */
#define GPU_BO_FLAG_HOST_VISIBLE	(1u << 4)

/* ============================================================
 * Capability ops mask — see §5.
 *
 * Carried in the `ops` field of a uros_cap token (cap_server) and
 * checked by gpu_server on every Mach RPC that targets a resource.
 * Layout pinned now so the cap_server policy table can reference these
 * constants directly.
 *
 * #204: the resource type is RESOURCE_GPU (<mach/cap_types.h>), a type
 * cap_server models, so that a manifest says who holds what.  It was the
 * tag 'GPU\0', above the types cap_server models, and issued to anyone.
 * ============================================================ */

#define GPU_CAP_DEV_OPEN		(1ull << 0)
#define GPU_CAP_DEV_ADMIN		(1ull << 1)
#define GPU_CAP_DISPLAY_SCANOUT		(1ull << 2)
#define GPU_CAP_DISPLAY_MODESET		(1ull << 3)
#define GPU_CAP_BO_RW			(1ull << 4)
#define GPU_CAP_BO_SCANOUT		(1ull << 5)
#define GPU_CAP_BO_EXPORT		(1ull << 6)
#define GPU_CAP_CTX_SUBMIT		(1ull << 7)
#define GPU_CAP_CTX_DEBUG		(1ull << 8)
#define GPU_CAP_VBLANK_SUB		(1ull << 9)
/*
 * #204: write a text surface -- on a GPU_RES_SURFACE id.  Showing a surface
 * and scrolling are GPU_CAP_DISPLAY_SCANOUT on the display's id: a task that
 * writes its VT does not decide what the screen shows.
 */
#define GPU_CAP_SURFACE_WRITE		(1ull << 10)

/* The tag, until its last users move to RESOURCE_GPU (#204). */
#define GPU_CAP_RESOURCE_TYPE		0x47505500u	/* 'GPU\0' */

/* ============================================================
 * Resource ids (#204) — see §3.
 *
 * The resource_id of a RESOURCE_GPU capability, in fields:
 *
 *	63-56	kind	GPU_RES_KIND_*
 *	55-48	device	gpu_dev_id_t, as query_devices names it
 *	47-40	display	gpu_disp_id_t, of that device
 *	39-0	index	the surface, buffer object or context; 0 otherwise
 *
 * VT 1 on display 0 of device 1 is GPU_RES_SURFACE(1, 0, 1) =
 * 0x0301000000000001, and that display GPU_RES_DISPLAY(1, 0) =
 * 0x0201000000000000.  A manifest names them by these numbers.
 * ============================================================ */

#define GPU_RES_KIND_DEVICE		1u
#define GPU_RES_KIND_DISPLAY		2u
#define GPU_RES_KIND_SURFACE		3u	/* a text surface: a VT */
#define GPU_RES_KIND_BO			4u
#define GPU_RES_KIND_CONTEXT		5u

#define GPU_RES_INDEX_MASK		0xffffffffffull	/* bits 39-0 */
#define GPU_RES_DEV_MAX			0xffu		/* bits 55-48 */
#define GPU_RES_DISP_MAX		0xffu		/* bits 47-40 */

#define GPU_RES_ID(kind, dev, disp, index)				\
	(((uint64_t)((kind) & 0xffu) << 56) |				\
	 ((uint64_t)((dev) & 0xffu) << 48) |				\
	 ((uint64_t)((disp) & 0xffu) << 40) |				\
	 ((uint64_t)(index) & GPU_RES_INDEX_MASK))

#define GPU_RES_DEVICE(dev)		GPU_RES_ID(GPU_RES_KIND_DEVICE, dev, 0, 0)
#define GPU_RES_DISPLAY(dev, disp)	GPU_RES_ID(GPU_RES_KIND_DISPLAY, dev, disp, 0)
#define GPU_RES_SURFACE(dev, disp, n)	GPU_RES_ID(GPU_RES_KIND_SURFACE, dev, disp, n)
#define GPU_RES_BO(dev, n)		GPU_RES_ID(GPU_RES_KIND_BO, dev, 0, n)
#define GPU_RES_CONTEXT(dev, n)		GPU_RES_ID(GPU_RES_KIND_CONTEXT, dev, 0, n)

#define GPU_RES_KIND_OF(id)		((uint32_t)((uint64_t)(id) >> 56))
#define GPU_RES_DEV_OF(id)		((uint32_t)(((uint64_t)(id) >> 48) & 0xffu))
#define GPU_RES_DISP_OF(id)		((uint32_t)(((uint64_t)(id) >> 40) & 0xffu))
#define GPU_RES_INDEX_OF(id)		((uint64_t)(id) & GPU_RES_INDEX_MASK)

/*
 * The device the text plane is drawn on: the first gpu_server attaches, the
 * vga module's on i386 and the display module's on x86-64, each of which is
 * the one device there -- and display 0 of it.  The manifests name its
 * surfaces and its display by it, and libgpu_console asks for them by it.
 */
#define GPU_TEXT_DEV			1u
#define GPU_TEXT_DISP			0u

/*
 * Its surfaces: 0, the log, and the VTs 1 to 3 -- as many as each module
 * keeps (modules/vga.c, modules/display.c) and char_server's console drives
 * (CONSOLE_VT_MAX).
 */
#define GPU_TEXT_SURFACES		4u

/* ============================================================
 * Device info (returned by gpu_query_displays / gpu_query_devices)
 *
 * POD layout, written back-to-back into an OOL buffer in MIG calls,
 * so clients can iterate without MIG typing help.
 * ============================================================ */

#define GPU_DEV_NAME_LEN		32

struct gpu_device_info {
	gpu_dev_id_t	id;
	uint32_t	pci_bdf;	/* (bus<<16)|(slot<<8)|func, 0 if non-PCI */
	uint32_t	vendor_device;	/* PCI 0x00, 0 if non-PCI */
	uint32_t	n_displays;
	char		module_name[GPU_DEV_NAME_LEN];	/* "vga", "intel_gen", ... */
};

#endif /* _GPU_GPU_TYPES_H_ */
