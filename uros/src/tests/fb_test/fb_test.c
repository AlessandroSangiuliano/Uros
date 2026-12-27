/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * fb_test -- the framebuffer the loader lit, as the kernel publishes it, and the
 * console stepping back while a task maps it (#499).
 *
 *   [1] the HAL names a display device, and a capability for its function
 *       claims it, with the right to map its regions;
 *   [2] device_framebuffer() on it answers a framebuffer published and inside
 *       one of its regions, with a geometry a screen can have: a width and a
 *       height, a pitch no shorter than a row of its pixels, a depth of 16, 24
 *       or 32 bits, and channels the depth holds;
 *   [3] device_framebuffer() on a device this task has not claimed is refused;
 *   [4] device_region_map() maps that region, and a pixel written at the offset
 *       reads back;
 *   [5] while it is mapped the kernel draws on it no more: the whole screen
 *       filled with a colour the console never draws, this task prints lines,
 *       and after them every pixel is still that colour;
 *   [6] unmapped, the screen is the kernel's again and repainted from its cell
 *       grid: mapped a second time, none of that colour is left in the part of
 *       the screen any console's grid covers, its first 640 by 400 pixels;
 *   [7] the same, the mapping ended by vm_deallocate() and not by
 *       device_mmio_unmap(): the VM tells the kernel's records (#1101);
 *   [8] the same, the mapping unmapped in two pieces, the first half and then
 *       the rest: the record goes with its last piece (#1101).
 *
 * NOT ASKED, and 0 of 0, without a display device or with gpu_server
 * registered, whose the framebuffer then is; from [2] on where the kernel
 * publishes no framebuffer (flags 0: i386, or a machine without one); from [4]
 * on for a depth other than 32 bits, the only one this test draws in.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>		/* SWITCH_OPTION_WAIT */
#include <mach/bootstrap.h>		/* bootstrap_ports() */
#include <mach/cap_types.h>
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <servers/netname_wait.h>
#include <stdio.h>
#include <string.h>

#include <libcap.h>			/* cap_request() */
#include <device/framebuffer.h>		/* struct device_framebuffer */
#include "device_master.h"		/* MIG: device_claim, device_framebuffer */
#include "hal.h"			/* MIG: hal_list_devices */
#include "hal_server.h"			/* struct hal_device_info */

#define ARMS		8
#define FILL		0x00a53cc3u	/* neither of the console's two */
#define LINES		8		/* printed while the screen is handed */
#define CHECK_W		640		/* [6]: the part any console grid covers */
#define CHECK_H		400

static int		passed;
static int		set_aside;	/* #1106: NOT ASKED from [2] or [4] on */
static mach_port_t	fb_master;

static unsigned int
bdf_of(const struct hal_device_info *d)
{
	return (unsigned int)(d->bus << 8 | d->slot << 3 | d->func);
}

/*
 * The first display device the HAL lists, and the first device that is not
 * it, for [3].  -1 when the HAL cannot be asked.
 */
static int
find_devices(unsigned int *display, unsigned int *other)
{
	mach_port_t		hal = MACH_PORT_NULL;
	vm_offset_t		data = 0;
	mach_msg_type_number_t	cnt = 0;
	const struct hal_device_info *d;
	unsigned int		i, n = 0;
	int			found = 0, other_found = 0;

	if (netname_wait(name_server_port, "hal", &hal) != KERN_SUCCESS)
		return -1;
	if (hal_list_devices(hal, &data, &cnt, &n) != KERN_SUCCESS) {
		(void)mach_port_deallocate(mach_task_self(), hal);
		return -1;
	}
	(void)mach_port_deallocate(mach_task_self(), hal);
	d = (const struct hal_device_info *)data;
	if (n > cnt / sizeof(*d))
		n = cnt / sizeof(*d);
	for (i = 0; i < n; i++) {
		if (!found && (d[i].class_rev >> 24) == PCI_CLASS_DISPLAY) {
			*display = bdf_of(&d[i]);
			found = 1;
		} else if (!other_found) {
			*other = bdf_of(&d[i]);
			other_found = 1;
		}
	}
	if (cnt != 0)
		(void)vm_deallocate(mach_task_self(), data, cnt);
	return found;
}

/* A channel's mask in a pixel of `bpp' bits, or 0 if it does not fit. */
static int
channel_fits(unsigned int pos, unsigned int size, unsigned int bpp)
{
	return size > 0 && pos + size <= bpp;
}

static void
nap_ms(unsigned int ms)
{
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, ms);
}

/* The pixels of the screen that are not `colour', within w x h. */
static unsigned long
count_not(volatile uint8_t *fb, const struct device_framebuffer *g,
	  uint32_t colour, unsigned int w, unsigned int h)
{
	unsigned long	differ = 0;
	unsigned int	x, y;

	for (y = 0; y < h; y++) {
		volatile uint32_t *row =
			(volatile uint32_t *)(fb + (uint64_t)y * g->pitch);

		for (x = 0; x < w; x++)
			if (row[x] != colour)
				differ++;
	}
	return differ;
}

static void
fill(volatile uint8_t *fb, const struct device_framebuffer *g, uint32_t colour)
{
	unsigned int x, y;

	for (y = 0; y < g->height; y++) {
		volatile uint32_t *row =
			(volatile uint32_t *)(fb + (uint64_t)y * g->pitch);

		for (x = 0; x < g->width; x++)
			row[x] = colour;
	}
}

/* #1106: of the arms asked, and WRONG when one of them did not pass. */
static int
done(void)
{
	printf("fb_test: %d of %d arms passed%s\n", passed, ARMS - set_aside,
	       passed == ARMS - set_aside ? "" : " -- WRONG");
	return 0;
}

/*
 * [7], [8]: the region mapped again once the arm ended its mapping some other
 * way than [6]; 0, and a WRONG said, if it was not.
 */
static int
again(unsigned int display, vm_address_t *uva, vm_size_t *size,
      volatile uint8_t **pix, const struct device_framebuffer *fb, int arm)
{
	kern_return_t kr;

	nap_ms(100);
	*uva = 0;
	kr = device_region_map(fb_master, display, fb->region, mach_task_self(),
			       uva, size);
	if (kr != KERN_SUCCESS) {
		printf("fb_test: [%d] the region was not mapped again: 0x%x -- "
		       "WRONG\n", arm, kr);
		return 0;
	}
	*pix = (volatile uint8_t *)(uintptr_t)(*uva + fb->offset);
	return 1;
}

/*
 * [6]'s question, for [7] and [8]: mapped again, none of this task's colour is
 * left where any console's grid draws -- the kernel took its screen back when
 * the mapping ended, and repainted it.
 */
static int
repainted(volatile uint8_t *pix, const struct device_framebuffer *fb, int arm,
	  const char *how)
{
	unsigned int	w = fb->width < CHECK_W ? fb->width : CHECK_W;
	unsigned int	h = fb->height < CHECK_H ? fb->height : CHECK_H;
	unsigned long	changed = count_not(pix, fb, FILL, w, h);

	if (changed == (unsigned long)w * h) {
		printf("fb_test: [%d] %s and mapped again, none of this task's "
		       "colour is left in the first %ux%u pixels: the kernel "
		       "took its screen back and repainted it (#1101)\n", arm,
		       how, w, h);
		return 1;
	}
	printf("fb_test: [%d] %s and mapped again, %lu pixel(s) of the first "
	       "%ux%u are still this task's colour: the kernel kept the "
	       "mapping's record, and its console quiet -- WRONG\n", arm, how,
	       (unsigned long)w * h - changed, w, h);
	return 0;
}

int
main(int argc, char **argv)
{
	mach_port_t		hostp = MACH_PORT_NULL, devp = MACH_PORT_NULL;
	mach_port_t		wired = MACH_PORT_NULL, paged = MACH_PORT_NULL;
	mach_port_t		security = MACH_PORT_NULL, gpu = MACH_PORT_NULL;
	struct uros_cap		tok;
	struct device_framebuffer fb, other_fb;
	unsigned int		display = 0, other = 0;
	vm_address_t		uva = 0;
	vm_size_t		size = 0, half;
	volatile uint8_t	*pix;
	unsigned long		changed;
	kern_return_t		kr;
	int			n, i;

	(void)argc;
	(void)argv;
	printf("fb_test: started\n");

	if (bootstrap_ports(bootstrap_port, &hostp, &devp, &wired, &paged,
			    &security) != KERN_SUCCESS || devp == MACH_PORT_NULL) {
		printf("fb_test: [1] no device port from bootstrap -- WRONG\n");
		return done();
	}
	fb_master = devp;

	if (netname_look_up(name_server_port, "", "gpu", &gpu) == KERN_SUCCESS) {
		printf("fb_test: NOT ASKED -- gpu_server is registered, and the "
		       "framebuffer is its\n");
		printf("fb_test: 0 of 0 arms passed\n");
		return 0;
	}

	/* [1] */
	n = find_devices(&display, &other);
	if (n <= 0) {
		printf("fb_test: NOT ASKED -- %s\n", n < 0 ?
		       "the HAL could not be asked" :
		       "the HAL names no display device");
		printf("fb_test: 0 of 0 arms passed\n");
		return 0;
	}
	memset(&tok, 0, sizeof(tok));
	kr = cap_request(RESOURCE_PCI_FUNCTION, display,
			 CAP_OP_PCI_MMIO_MAP | CAP_OP_PCI_UNCONFINED, 0, &tok);
	if (kr == KERN_SUCCESS)
		kr = device_claim(fb_master, display, (char *)&tok, sizeof(tok));
	if (kr != KERN_SUCCESS) {
		printf("fb_test: [1] the display device at %02x:%02x.%u was not "
		       "claimed: 0x%x -- WRONG\n", display >> 8,
		       (display >> 3) & 0x1f, display & 7, kr);
		return done();
	}
	printf("fb_test: [1] the display device at %02x:%02x.%u is this "
	       "task's, with its regions to map\n", display >> 8,
	       (display >> 3) & 0x1f, display & 7);
	passed++;

	/* [2] */
	memset(&fb, 0, sizeof(fb));
	kr = device_framebuffer(fb_master, display, &fb);
	if (kr != KERN_SUCCESS) {
		printf("fb_test: [2] device_framebuffer() answered 0x%x -- "
		       "WRONG\n", kr);
		return done();
	}
	if ((fb.flags & DEVICE_FB_PUBLISHED) == 0) {
		printf("fb_test: NOT ASKED from [2] on -- the kernel publishes "
		       "no framebuffer\n");
		set_aside = ARMS - 1;
		return done();
	}
	printf("fb_test: [2] %ux%ux%u, pitch %u, in region %u at offset 0x%lx, "
	       "red %u/%u green %u/%u blue %u/%u%s\n", fb.width, fb.height,
	       fb.bpp, fb.pitch, fb.region, (unsigned long)fb.offset,
	       fb.red_pos, fb.red_size, fb.green_pos, fb.green_size,
	       fb.blue_pos, fb.blue_size,
	       (fb.flags & DEVICE_FB_IN_DEVICE) ? "" : ", and in NO region");
	if ((fb.flags & DEVICE_FB_IN_DEVICE) == 0 ||
	    fb.width == 0 || fb.height == 0 ||
	    (fb.bpp != 16 && fb.bpp != 24 && fb.bpp != 32) ||
	    fb.pitch < fb.width * (fb.bpp / 8) ||
	    !channel_fits(fb.red_pos, fb.red_size, fb.bpp) ||
	    !channel_fits(fb.green_pos, fb.green_size, fb.bpp) ||
	    !channel_fits(fb.blue_pos, fb.blue_size, fb.bpp)) {
		printf("fb_test: [2] that is no screen this display device "
		       "holds -- WRONG\n");
		return done();
	}
	passed++;

	/* [3] */
	if (other == display) {
		printf("fb_test: [3] the HAL names no other device to ask about "
		       "-- WRONG\n");
	} else {
		kr = device_framebuffer(fb_master, other, &other_fb);
		if (kr == KERN_NO_ACCESS) {
			printf("fb_test: [3] asked about %02x:%02x.%u, a device "
			       "this task has not claimed, it was refused\n",
			       other >> 8, (other >> 3) & 0x1f, other & 7);
			passed++;
		} else
			printf("fb_test: [3] asked about %02x:%02x.%u, a device "
			       "this task has not claimed, it answered 0x%x -- "
			       "WRONG\n", other >> 8, (other >> 3) & 0x1f,
			       other & 7, kr);
	}

	if (fb.bpp != 32) {
		printf("fb_test: NOT ASKED from [4] on -- a depth of %u bits, and "
		       "this test draws in 32\n", fb.bpp);
		set_aside = ARMS - 3;
		return done();
	}

	/* [4] */
	kr = device_region_map(fb_master, display, fb.region, mach_task_self(),
			       &uva, &size);
	if (kr != KERN_SUCCESS ||
	    fb.offset + (uint64_t)fb.pitch * fb.height > size) {
		printf("fb_test: [4] region %u was not mapped whole: 0x%x, %lu "
		       "bytes -- WRONG\n", fb.region, kr, (unsigned long)size);
		return done();
	}
	pix = (volatile uint8_t *)(uintptr_t)(uva + fb.offset);
	*(volatile uint32_t *)pix = FILL;
	if (*(volatile uint32_t *)pix != FILL) {
		printf("fb_test: [4] a pixel written at the offset read back "
		       "0x%08x -- WRONG\n", *(volatile uint32_t *)pix);
		return done();
	}
	printf("fb_test: [4] region %u is mapped, %lu bytes, and a pixel "
	       "written at the offset reads back\n", fb.region,
	       (unsigned long)size);
	passed++;

	/* [5] */
	fill(pix, &fb, FILL);
	for (i = 1; i <= LINES; i++)
		printf("fb_test:   a line the kernel's console must not draw, "
		       "%d of %d\n", i, LINES);
	nap_ms(300);		/* the console's drain, which draws, has run */
	changed = count_not(pix, &fb, FILL, fb.width, fb.height);
	if (changed == 0) {
		printf("fb_test: [5] the screen filled and %d lines printed, "
		       "every pixel is still this task's\n", LINES);
		passed++;
	} else
		printf("fb_test: [5] the screen filled and %d lines printed, %lu "
		       "pixel(s) changed: the kernel drew on a framebuffer this "
		       "task maps -- WRONG\n", LINES, changed);

	/* [6] */
	kr = device_mmio_unmap(fb_master, uva, size, mach_task_self());
	if (kr != KERN_SUCCESS) {
		printf("fb_test: [6] the region was not unmapped: 0x%x -- WRONG\n",
		       kr);
		return done();
	}
	nap_ms(100);
	uva = 0;
	kr = device_region_map(fb_master, display, fb.region, mach_task_self(),
			       &uva, &size);
	if (kr != KERN_SUCCESS) {
		printf("fb_test: [6] the region was not mapped again: 0x%x -- "
		       "WRONG\n", kr);
		return done();
	}
	pix = (volatile uint8_t *)(uintptr_t)(uva + fb.offset);
	changed = count_not(pix, &fb, FILL,
			    fb.width < CHECK_W ? fb.width : CHECK_W,
			    fb.height < CHECK_H ? fb.height : CHECK_H);
	if (changed == (unsigned long)(fb.width < CHECK_W ? fb.width : CHECK_W) *
		       (fb.height < CHECK_H ? fb.height : CHECK_H)) {
		printf("fb_test: [6] unmapped and mapped again, none of this "
		       "task's colour is left in the first %ux%u pixels: the "
		       "kernel repainted its screen\n",
		       fb.width < CHECK_W ? fb.width : CHECK_W,
		       fb.height < CHECK_H ? fb.height : CHECK_H);
		passed++;
	} else
		printf("fb_test: [6] unmapped and mapped again, %lu pixel(s) of "
		       "the first %ux%u are still this task's colour: the kernel "
		       "did not repaint its screen -- WRONG\n",
		       (unsigned long)(fb.width < CHECK_W ? fb.width : CHECK_W) *
		       (fb.height < CHECK_H ? fb.height : CHECK_H) - changed,
		       fb.width < CHECK_W ? fb.width : CHECK_W,
		       fb.height < CHECK_H ? fb.height : CHECK_H);

	/* [7] #1101: ended by vm_deallocate() */
	fill(pix, &fb, FILL);
	kr = vm_deallocate(mach_task_self(), uva, size);
	if (kr != KERN_SUCCESS) {
		printf("fb_test: [7] vm_deallocate() of the mapping: 0x%x -- "
		       "WRONG\n", kr);
		return done();
	}
	if (!again(display, &uva, &size, &pix, &fb, 7))
		return done();
	if (repainted(pix, &fb, 7, "deallocated with vm_deallocate()"))
		passed++;

	/* [8] #1101: unmapped in two pieces */
	fill(pix, &fb, FILL);
	half = (size / 2) & ~((vm_size_t)vm_page_size - 1);
	kr = device_mmio_unmap(fb_master, uva, half, mach_task_self());
	if (kr == KERN_SUCCESS)
		kr = device_mmio_unmap(fb_master, uva + half, size - half,
				       mach_task_self());
	if (kr != KERN_SUCCESS) {
		printf("fb_test: [8] the mapping unmapped in two pieces: 0x%x "
		       "-- WRONG\n", kr);
		return done();
	}
	if (!again(display, &uva, &size, &pix, &fb, 8))
		return done();
	if (repainted(pix, &fb, 8, "unmapped in two pieces"))
		passed++;
	return done();
}
