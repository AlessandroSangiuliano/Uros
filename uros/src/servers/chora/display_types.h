/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * display_types.h -- what display.defs carries (#970).
 *
 * Included by both halves: a display module of chora, which serves the
 * interface on its control port, and gpu_server, its client.
 */

#ifndef _DISPLAY_TYPES_H_
#define _DISPLAY_TYPES_H_

#include <stdint.h>
#include <mach/cap_types.h>	/* struct uros_cap */

/*
 * The display a session draws on, as display_bind() answers it: its size in
 * pixels, its depth, and where each colour lies in a pixel.  The buffer the
 * client lends has that layout, row after row, `stride' bytes apart from its
 * first byte, and is at least `buffer_size' bytes long.  A colour of size 0
 * is one the loader did not say, and then white is every bit of a pixel.
 */
struct display_geometry {
	uint32_t	width;		/* pixels */
	uint32_t	height;
	uint32_t	bpp;		/* bits a pixel */
	uint32_t	stride;		/* bytes from a row of the buffer to the next */
	uint32_t	buffer_size;	/* the least a buffer lent may be */
	uint8_t		red_pos, red_size;
	uint8_t		green_pos, green_size;
	uint8_t		blue_pos, blue_size;
	uint8_t		reserved[2];
};

_Static_assert(sizeof(struct display_geometry) == 28,
	       "display.defs carries the geometry as seven words");

typedef struct display_geometry	display_geometry_t;

/* The capability a client shows to bind, as cap_server issued it (#747). */
typedef struct uros_cap		display_cap_t;

#endif /* _DISPLAY_TYPES_H_ */
