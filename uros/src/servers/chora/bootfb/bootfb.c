/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * bootfb -- a module of chora for the framebuffer the loader lit (#970): the
 * firmware's, set up through UEFI's GOP or VBE, which the kernel publishes as a
 * region of the display device that holds it (#499).
 *
 * It sets no mode and knows no card.  It asks the kernel for the framebuffer of
 * the device chora claimed, maps the region it is in -- which is what makes the
 * kernel's console step back from it -- and draws: for now a cleared screen and
 * one line, the one it says on the wire, in the console's own font and colours,
 * so that what reads the console's screen (scripts/fbcons-readback.py) reads
 * this too.  gpu_server is
 * to reach it over ports, as the control plane above it (#970).
 *
 * A display device that holds no framebuffer of the firmware's -- the second
 * GPU of a hybrid laptop -- or a kernel that publishes none is said, and the
 * module stays, drawing nothing: an attach that failed would have the HAL start
 * it again until its limit, for a device there is nothing to do with.  A depth
 * other than 32 bits is said the same way, until bootfb draws in it.
 */

#include "libdriver.h"
#include "chora_module.h"

#include <device/fbcons_font.h>		/* the console's 8x16 font (#568) */
#include <stdio.h>			/* snprintf */
#include <string.h>

#define FONT_W		8
#define FONT_H		16
#define BOOTFB_LINE_MAX	160

/* Any display controller; a module that names its card's id goes first. */
CHORA_DRIVES(CHORA_DRIVES_PCI_CLASS(0x030000, 0xff0000));

static volatile uint8_t		*fb;		/* the framebuffer's first byte */
static struct device_framebuffer geo;
static uint32_t			 fg, bg;

/* An eight-bit intensity, in a channel of the pixel's own layout. */
static uint32_t
channel(unsigned int v8, unsigned int pos, unsigned int size)
{
	uint32_t v = size >= 8 ? (uint32_t)v8 << (size - 8)
			       : (uint32_t)v8 >> (8 - size);

	return v << pos;
}

static volatile uint32_t *
row_at(unsigned int y)
{
	return (volatile uint32_t *)(fb + (uint64_t)y * geo.pitch);
}

static void
clear(void)
{
	unsigned int x, y;

	for (y = 0; y < geo.height; y++) {
		volatile uint32_t *row = row_at(y);

		for (x = 0; x < geo.width; x++)
			row[x] = bg;
	}
}

/* One line of text at character cell (col, row), cut at the screen's edge. */
static void
draw_text(unsigned int col, unsigned int row, const char *s)
{
	unsigned int gy, gx;

	for (; *s != '\0'; s++, col++) {
		const unsigned char *g = fbcons_font8x16[(unsigned char)*s];
		unsigned int x0 = col * FONT_W, y0 = row * FONT_H;

		if (x0 + FONT_W > geo.width || y0 + FONT_H > geo.height)
			return;
		for (gy = 0; gy < FONT_H; gy++) {
			volatile uint32_t *p = row_at(y0 + gy) + x0;

			for (gx = 0; gx < FONT_W; gx++)
				p[gx] = (g[gy] & (0x80u >> gx)) ? fg : bg;
		}
	}
}

static int
bootfb_attach(struct driver *d)
{
	volatile void	*va = NULL;
	vm_size_t	 size = 0;
	kern_return_t	 kr;
	char		 line[BOOTFB_LINE_MAX], text[BOOTFB_LINE_MAX];

	memset(&geo, 0, sizeof(geo));
	kr = driver_framebuffer(d, &geo);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "the kernel did not answer for the framebuffer: "
			   "0x%x", kr);
		return -1;
	}
	if ((geo.flags & DEVICE_FB_PUBLISHED) == 0) {
		driver_log(d, "the kernel publishes no framebuffer, so there is "
			   "nothing for bootfb to draw on; it stays");
		return 0;
	}
	if ((geo.flags & DEVICE_FB_IN_DEVICE) == 0) {
		driver_log(d, "the firmware's framebuffer is not in this device, "
			   "so there is nothing to draw on here; it stays");
		return 0;
	}
	if (geo.bpp != 32) {
		driver_log(d, "a framebuffer of %u bits per pixel, which bootfb "
			   "does not draw in yet; it stays", geo.bpp);
		return 0;
	}

	kr = driver_map_region(d, geo.region, &va, &size);
	if (kr != KERN_SUCCESS ||
	    geo.offset + (uint64_t)geo.pitch * geo.height > size) {
		driver_log(d, "region %u, which holds the framebuffer, was not "
			   "mapped whole: 0x%x, %lu bytes", geo.region, kr,
			   (unsigned long)size);
		return -1;
	}
	fb = (volatile uint8_t *)va + geo.offset;

	/* The console's colours, white on black, in this mode's layout. */
	fg = channel(255, geo.red_pos, geo.red_size) |
	     channel(255, geo.green_pos, geo.green_size) |
	     channel(255, geo.blue_pos, geo.blue_size);
	bg = 0;
	if (fg == 0) {
		/* No layout given: every bit set is white in any 32-bit one. */
		fg = 0xffffffffu;
		driver_log(d, "the loader gave no colour layout; white is every "
			   "bit of a pixel");
	}

	/*
	 * The line on the screen is the line on the wire: driver_log() puts the
	 * task's name in front of what it is given, and so does this.  What
	 * reads the screen back (scripts/fbcons-readback.py) finds it in the
	 * serial log, as it finds the console's.
	 */
	clear();
	(void)snprintf(text, sizeof(text), "the firmware's framebuffer, "
		       "%ux%ux%u, drawn by this task (#970)", geo.width,
		       geo.height, geo.bpp);
	(void)snprintf(line, sizeof(line), "%s: %s", d->name, text);
	draw_text(0, 0, line);
	driver_log(d, "%s", text);

	driver_log(d, "%ux%ux%u, pitch %u, region %u at offset 0x%lx: the "
		   "screen is this task's, and its first line says so",
		   geo.width, geo.height, geo.bpp, geo.pitch, geo.region,
		   (unsigned long)geo.offset);
	return 0;
}

const struct chora_module_ops bootfb_chora_ops = {
	.name	= "bootfb",
	.attach	= bootfb_attach,
};
