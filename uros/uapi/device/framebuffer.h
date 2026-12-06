/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The framebuffer the loader lit, as the kernel publishes it (#499).
 *
 * device_framebuffer() (device_master.defs) answers it for a display device
 * the caller has claimed:
 *   - whether the kernel has a framebuffer to publish;
 *   - whether it lies inside one of that device's regions, which one, and
 *     where in it;
 *   - its geometry and colour layout.
 * The caller maps the region with device_region_map() and draws at the offset.
 * Nothing here is a physical address: a region is the Nth thing the device
 * decodes, and the kernel knows where it is (#511).
 *
 * ⚠️ FIXED WIDTHS, EIGHT-BYTE ALIGNED, FORTY BYTES.  It crosses as struct[5]
 * of unsigned64, and in `struct[N] of T' the element type carries the field's
 * alignment as well as its size (#553).
 */

#ifndef _DEVICE_FRAMEBUFFER_H_
#define _DEVICE_FRAMEBUFFER_H_

#include <stdint.h>

/* The kernel has a direct-RGB framebuffer from the loader to publish. */
#define DEVICE_FB_PUBLISHED	0x1u
/* And it lies wholly inside one of the asked device's regions. */
#define DEVICE_FB_IN_DEVICE	0x2u

struct device_framebuffer {
	uint32_t	flags;		/* DEVICE_FB_* */
	uint32_t	region;		/* which, as device_region_map() counts */
	uint64_t	offset;		/* where in that region it starts, bytes */
	uint32_t	width;		/* pixels */
	uint32_t	height;		/* pixels */
	uint32_t	pitch;		/* bytes per scanline: may pass width */
	uint32_t	bpp;		/* bits per pixel */
	/*
	 * Where each channel's bits start in a pixel, and how many there are.
	 * Zero sizes where the loader did not say.
	 */
	uint8_t		red_pos;
	uint8_t		red_size;
	uint8_t		green_pos;
	uint8_t		green_size;
	uint8_t		blue_pos;
	uint8_t		blue_size;
	uint8_t		reserved[2];
};

typedef struct device_framebuffer device_framebuffer_t;

_Static_assert(sizeof(struct device_framebuffer) == 40,
	       "struct device_framebuffer crosses as five unsigned64 words");

#endif /* _DEVICE_FRAMEBUFFER_H_ */
