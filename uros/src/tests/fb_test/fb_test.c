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
 *   [3] device_framebuffer() on a device nobody has claimed is refused, and so
 *       is another task that asks about the display, which this one has: the
 *       same program, started before it as `fb_test beside' (#1125);
 *   [4] device_region_map() maps that region: at the offset is the screen, with
 *       the console's text on it, read in the console's font, and a pixel
 *       written there reads back;
 *   [5] while it is mapped the kernel draws on it no more: the whole screen
 *       filled with a colour the console never draws, this task prints lines,
 *       and after them every pixel is still that colour;
 *   [6] unmapped, the screen is the kernel's again and repainted from its cell
 *       grid: mapped a second time, none of that colour is left in the part of
 *       the screen any console's grid covers, its first 640 by 400 pixels, and
 *       the last of the lines said meanwhile is on it (#1125);
 *   [7] the same, the mapping ended by vm_deallocate() and not by
 *       device_mmio_unmap(): the VM tells the kernel's records (#1101);
 *   [8] the same, the mapping unmapped in pieces that cut the framebuffer:
 *       while one is left that covers any of it the screen is this task's, and
 *       with the last it is the kernel's (#1101).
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
#include <mach_init.h>			/* name_server_port, the signature */
#include <servers/netname.h>
#include <servers/netname_wait.h>
#include <stddef.h>			/* offsetof() */
#include <stdio.h>
#include <string.h>

#include <libcap.h>			/* cap_request() */
#include <device/framebuffer.h>		/* struct device_framebuffer */
#include <device/fbcons_font.h>		/* the console's 8x16 font (#568) */
#include "device_master.h"		/* MIG: device_claim, device_framebuffer */
#include "hal.h"			/* MIG: hal_list_devices */
#include "hal_server.h"			/* struct hal_device_info */

#define ARMS		8
#define FILL		0x00a53cc3u	/* neither of the console's two */
#define LINES		8		/* printed while the screen is handed */
#define LOOKS		20		/* for a text on it, 100 ms apart */
#define FONT_W		8
#define FONT_H		16
#define BESIDE_NAME	"fb_test_beside"	/* [3]'s other task */
#define BESIDE_ID	1125
#define BESIDE_MS	10000		/* for it to be there, and to answer */
#define CHECK_W		640		/* [6]: the part any console grid covers */
#define CHECK_H		400

/*
 * [8]'s pieces, in tenths of the framebuffer and in the order they go: the
 * tenth is the region's end, and 0 its start.  Between them they cut a record
 * in each way there is, and each but the last leaves the task a part of the
 * screen.
 */
static const struct {
	unsigned int	from, to;
} piece[] = {
	{ 0, 2 },		/* its head: the tail is left */
	{ 4, 6 },		/* out of its middle: two are left */
	{ 3, 4 },		/* the first one's tail: its head is left */
	{ 2, 3 },		/* the first one, whole */
	{ 6, 10 },		/* and the second, the last */
};
#define PIECES		((int)(sizeof(piece) / sizeof(piece[0])))

static int		passed;
static int		set_aside;	/* #1106: NOT ASKED from [2] or [4] on */
static mach_port_t	fb_master;

/* [3]: the device to ask about, and what the other task was answered. */
struct beside_msg {
	mach_msg_header_t	head;
	unsigned int		bdf;
	kern_return_t		kr;
	char			trailer[64];	/* a receive's */
};
#define BESIDE_SIZE	offsetof(struct beside_msg, trailer)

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

/*
 * [8]: where a tenth of the framebuffer falls in its region of `size' bytes, on
 * a page.
 */
static vm_size_t
tenth(const struct device_framebuffer *g, vm_size_t size, unsigned int n)
{
	if (n == 0)
		return 0;
	if (n == 10)
		return size;
	return (g->offset + (uint64_t)g->pitch * g->height * n / 10) &
	       ~((vm_size_t)vm_page_size - 1);
}

/* The pixels that are not `colour' among those in [from, to) of the region. */
static unsigned long
count_not_in(vm_address_t uva, const struct device_framebuffer *g,
	     uint32_t colour, vm_size_t from, vm_size_t to)
{
	uint64_t	at = from < g->offset ? g->offset : from;
	uint64_t	end = g->offset + (uint64_t)g->pitch * g->height;
	unsigned long	differ = 0;

	if (end > to)
		end = to;
	for (; at < end; at += 4)
		if ((at - g->offset) % g->pitch < (uint64_t)g->width * 4 &&
		    *(volatile uint32_t *)(uintptr_t)(uva + at) != colour)
			differ++;
	return differ;
}

/*
 * Does `text' stand on the screen with its first pixel at (x0, y0), as the
 * console draws it: white on black, in its font?
 */
static int
stands_at(volatile uint8_t *fb, const struct device_framebuffer *g,
	  const char *text, unsigned int x0, unsigned int y0)
{
	unsigned int x, y;

	for (; *text != '\0'; text++, x0 += FONT_W)
		for (y = 0; y < FONT_H; y++) {
			unsigned char	bits =
				fbcons_font8x16[(unsigned char)*text][y];
			volatile uint32_t *row = (volatile uint32_t *)
				(fb + (uint64_t)(y0 + y) * g->pitch) + x0;

			for (x = 0; x < FONT_W; x++)
				if ((row[x] & 0xffffffu) !=
				    ((bits & (0x80u >> x)) ? 0xffffffu : 0u))
					return 0;
		}
	return 1;
}

/* How many of the screen's rows of characters have `text' in them (#1125). */
static unsigned int
rows_saying(volatile uint8_t *fb, const struct device_framebuffer *g,
	    const char *text)
{
	unsigned int	wide = (unsigned int)strlen(text) * FONT_W;
	unsigned int	x, y, rows = 0;

	for (y = 0; y + FONT_H <= g->height; y += FONT_H)
		for (x = 0; x + wide <= g->width; x += FONT_W)
			if (stands_at(fb, g, text, x, y)) {
				rows++;
				break;
			}
	return rows;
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
 * The region mapped with `text' on the screen, which the console was told
 * before: 1.  A line may still be in the console's ring as its screen is taken,
 * so where it is not to be read the screen is given back and looked at again,
 * LOOKS times; 0 then, the region mapped all the same.  -1, and a WRONG said,
 * when it could not be mapped, or not given back.
 */
static int
mapped_with(unsigned int display, vm_address_t *uva, vm_size_t *size,
	    volatile uint8_t **pix, const struct device_framebuffer *fb,
	    int arm, const char *text)
{
	kern_return_t	kr;
	int		look;

	for (look = 1; ; look++) {
		nap_ms(100);
		*uva = 0;
		kr = device_region_map(fb_master, display, fb->region,
				       mach_task_self(), uva, size);
		if (kr != KERN_SUCCESS ||
		    fb->offset + (uint64_t)fb->pitch * fb->height > *size) {
			printf("fb_test: [%d] region %u was not mapped whole: "
			       "0x%x, %lu bytes -- WRONG\n", arm, fb->region,
			       kr, (unsigned long)*size);
			return -1;
		}
		*pix = (volatile uint8_t *)(uintptr_t)(*uva + fb->offset);
		if (rows_saying(*pix, fb, text) != 0)
			return 1;
		if (look == LOOKS || count_not(*pix, fb, FILL, 1, 1) == 0)
			return 0;
		kr = device_mmio_unmap(fb_master, *uva, *size,
				       mach_task_self());
		if (kr != KERN_SUCCESS) {
			printf("fb_test: [%d] the region was not unmapped: "
			       "0x%x -- WRONG\n", arm, kr);
			return -1;
		}
	}
}

/*
 * [6] to [8]: mapped again, none of this task's colour is left where any
 * console's grid draws, and `text', which this task said while the screen was
 * its own, is on it -- the kernel took its screen back when the mapping ended,
 * and painted on it what the console had been told, and not a blank screen
 * (#1125).  1 for both, 0 with a WRONG said, -1 when there is no mapping to go
 * on with.
 */
static int
came_back(unsigned int display, vm_address_t *uva, vm_size_t *size,
	  volatile uint8_t **pix, const struct device_framebuffer *fb, int arm,
	  const char *how, const char *text, const char *kept)
{
	unsigned int	w = fb->width < CHECK_W ? fb->width : CHECK_W;
	unsigned int	h = fb->height < CHECK_H ? fb->height : CHECK_H;
	unsigned long	changed;
	int		there;

	there = mapped_with(display, uva, size, pix, fb, arm, text);
	if (there < 0)
		return -1;
	changed = count_not(*pix, fb, FILL, w, h);
	if (changed != (unsigned long)w * h) {
		printf("fb_test: [%d] %s and mapped again, %lu pixel(s) of the "
		       "first %ux%u are still this task's colour: %s -- "
		       "WRONG\n", arm, how, (unsigned long)w * h - changed, w,
		       h, kept);
		return 0;
	}
	if (!there) {
		printf("fb_test: [%d] %s and mapped again, none of this task's "
		       "colour is left, and \"%s\" is nowhere on the screen: "
		       "what the console was told is lost -- WRONG\n", arm, how,
		       text);
		return 0;
	}
	printf("fb_test: [%d] %s and mapped again, none of this task's colour "
	       "is left in the first %ux%u pixels, and what it said meanwhile "
	       "is on the screen: the kernel repainted it (#1101)\n", arm, how,
	       w, h);
	return 1;
}

/*
 * The other task: it claims nothing, asks device_framebuffer() once about the
 * device it is told, and says what it was answered.
 */
static int
beside(mach_port_t master)
{
	mach_port_t		mine = MACH_PORT_NULL, sig = MACH_PORT_NULL;
	struct device_framebuffer fb;
	struct beside_msg	m;
	kern_return_t		kr;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&mine);
	if (kr == KERN_SUCCESS)
		kr = urmach_netname_signature(&sig);
	if (kr == KERN_SUCCESS)
		kr = netname_check_in(name_server_port, BESIDE_NAME, sig, mine);
	if (kr != KERN_SUCCESS) {
		printf("fb_test: [3] the other task has no name to be found "
		       "by: 0x%x -- WRONG\n", kr);
		return 1;
	}
	memset(&m, 0, sizeof(m));
	kr = mach_msg(&m.head, MACH_RCV_MSG, 0, sizeof(m), mine,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS)
		return 1;
	memset(&fb, 0, sizeof(fb));
	m.kr = device_framebuffer(master, m.bdf, &fb);
	m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	m.head.msgh_size = BESIDE_SIZE;
	m.head.msgh_local_port = MACH_PORT_NULL;
	return mach_msg(&m.head, MACH_SEND_MSG, BESIDE_SIZE, 0, MACH_PORT_NULL,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)
	       != MACH_MSG_SUCCESS;
}

/* What the other task is answered about `bdf': 0, and *kr; or why not. */
static kern_return_t
ask_beside(unsigned int bdf, kern_return_t *kr)
{
	mach_port_t		to = MACH_PORT_NULL, reply = MACH_PORT_NULL;
	struct beside_msg	m;
	kern_return_t		mr;

	mr = netname_wait_for(name_server_port, BESIDE_NAME, BESIDE_MS, &to);
	if (mr != KERN_SUCCESS)
		return mr;
	mr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&reply);
	if (mr != KERN_SUCCESS)
		return mr;
	memset(&m, 0, sizeof(m));
	m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND,
					  MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.head.msgh_size = BESIDE_SIZE;
	m.head.msgh_remote_port = to;
	m.head.msgh_local_port = reply;
	m.head.msgh_id = BESIDE_ID;
	m.bdf = bdf;
	m.kr = KERN_FAILURE;
	mr = mach_msg(&m.head, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
		      BESIDE_SIZE, sizeof(m), reply, BESIDE_MS, MACH_PORT_NULL);
	(void)mach_port_mod_refs(mach_task_self(), reply,
				 MACH_PORT_RIGHT_RECEIVE, -1);
	*kr = m.kr;
	return mr;
}

int
main(int argc, char **argv)
{
	mach_port_t		hostp = MACH_PORT_NULL, devp = MACH_PORT_NULL;
	mach_port_t		wired = MACH_PORT_NULL, paged = MACH_PORT_NULL;
	mach_port_t		security = MACH_PORT_NULL, gpu = MACH_PORT_NULL;
	struct uros_cap		tok;
	struct device_framebuffer fb, other_fb;
	kern_return_t		kr_beside = KERN_SUCCESS;
	unsigned int		display = 0, other = 0;
	vm_address_t		uva = 0;
	vm_size_t		size = 0;
	volatile uint8_t	*pix;
	unsigned long		changed;
	kern_return_t		kr;
	int			n, i, j, kept = 1;
	char			last[120];	/* said while it is ours */

	if (argc > 1 && strcmp(argv[1], "beside") == 0) {
		if (bootstrap_ports(bootstrap_port, &hostp, &devp, &wired,
				    &paged, &security) != KERN_SUCCESS)
			return 1;
		return beside(devp);
	}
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

	/* [3]: a device that is nobody's, and one that is another task's */
	if (other == display) {
		printf("fb_test: [3] the HAL names no other device to ask about "
		       "-- WRONG\n");
	} else {
		kern_return_t	asked = ask_beside(display, &kr_beside);

		kr = device_framebuffer(fb_master, other, &other_fb);
		if (kr != KERN_NO_ACCESS)
			printf("fb_test: [3] asked about %02x:%02x.%u, a device "
			       "this task has not claimed, it answered 0x%x -- "
			       "WRONG\n", other >> 8, (other >> 3) & 0x1f,
			       other & 7, kr);
		if (asked != KERN_SUCCESS)
			printf("fb_test: [3] the other task was not to be "
			       "asked: 0x%x -- WRONG\n", asked);
		else if (kr_beside != KERN_NO_ACCESS)
			printf("fb_test: [3] another task, asking about the "
			       "display that this one has claimed, was "
			       "answered 0x%x -- WRONG\n", kr_beside);
		else if (kr == KERN_NO_ACCESS) {
			printf("fb_test: [3] asked about %02x:%02x.%u, a "
			       "device nobody has claimed, it was refused, and "
			       "so was another task that asked about the "
			       "display, which this one has\n", other >> 8,
			       (other >> 3) & 0x1f, other & 7);
			passed++;
		}
	}

	if (fb.bpp != 32) {
		printf("fb_test: NOT ASKED from [4] on -- a depth of %u bits, and "
		       "this test draws in 32\n", fb.bpp);
		set_aside = ARMS - 3;
		return done();
	}

	/* [4]: a pixel reads back wherever the mapping goes, and a text not */
	snprintf(last, sizeof(last), "fb_test:   the last line that the "
		 "console draws before this task has its screen");
	printf("%s\n", last);
	n = mapped_with(display, &uva, &size, &pix, &fb, 4, last);
	if (n < 0)
		return done();
	*(volatile uint32_t *)pix = FILL;
	if (*(volatile uint32_t *)pix != FILL) {
		printf("fb_test: [4] a pixel written at the offset read back "
		       "0x%08x -- WRONG\n", *(volatile uint32_t *)pix);
		return done();
	}
	if (n == 0)
		printf("fb_test: [4] region %u is mapped, %lu bytes, and the "
		       "console's last line is not to be read at the offset: "
		       "that is not its screen -- WRONG\n", fb.region,
		       (unsigned long)size);
	else {
		printf("fb_test: [4] region %u is mapped, %lu bytes, the "
		       "console's last line stands at the offset, and a pixel "
		       "written there reads back\n", fb.region,
		       (unsigned long)size);
		passed++;
	}

	/* [5] */
	fill(pix, &fb, FILL);
	for (i = 1; i <= LINES; i++) {
		snprintf(last, sizeof(last), "fb_test:   a line the kernel's "
			 "console must not draw, %d of %d", i, LINES);
		printf("%s\n", last);
	}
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
	n = came_back(display, &uva, &size, &pix, &fb, 6, "unmapped", last,
		      "the kernel did not repaint its screen");
	if (n < 0)
		return done();
	passed += n;

	/* [7] #1101: ended by vm_deallocate() */
	fill(pix, &fb, FILL);
	snprintf(last, sizeof(last), "fb_test:   a line said before the "
		 "mapping is deallocated");
	printf("%s\n", last);
	kr = vm_deallocate(mach_task_self(), uva, size);
	if (kr != KERN_SUCCESS) {
		printf("fb_test: [7] vm_deallocate() of the mapping: 0x%x -- "
		       "WRONG\n", kr);
		return done();
	}
	n = came_back(display, &uva, &size, &pix, &fb, 7, "deallocated with "
		      "vm_deallocate()", last, "the kernel kept the mapping's "
		      "record, and its console quiet");
	if (n < 0)
		return done();
	passed += n;

	/*
	 * [8] #1101: unmapped in pieces.  The framebuffer is a quarter of its
	 * region on QEMU's display, at its start: halves of the region, which
	 * this arm cut before #1125, left nothing of the screen to the second.
	 */
	fill(pix, &fb, FILL);
	for (i = 0; i < PIECES; i++) {
		vm_size_t from = tenth(&fb, size, piece[i].from);
		vm_size_t to = tenth(&fb, size, piece[i].to);

		kr = device_mmio_unmap(fb_master, uva + from, to - from,
				       mach_task_self());
		if (kr != KERN_SUCCESS) {
			printf("fb_test: [8] piece %d of %d of the mapping, "
			       "%lu bytes at 0x%lx, was not unmapped: 0x%x -- "
			       "WRONG\n", i + 1, PIECES,
			       (unsigned long)(to - from), (unsigned long)from,
			       kr);
			return done();
		}
		if (i + 1 == PIECES)
			break;
		snprintf(last, sizeof(last), "fb_test:   a line the kernel's "
			 "console must not draw, piece %d of %d of the mapping "
			 "gone", i + 1, PIECES);
		printf("%s\n", last);
		nap_ms(100);
		for (changed = 0, j = i + 1; j < PIECES; j++)
			changed += count_not_in(uva, &fb, FILL,
						tenth(&fb, size, piece[j].from),
						tenth(&fb, size, piece[j].to));
		if (changed != 0) {
			printf("fb_test: [8] piece %d of %d unmapped, and %lu "
			       "pixel(s) of what is left changed: the kernel "
			       "drew on a framebuffer this task still maps a "
			       "part of -- WRONG\n", i + 1, PIECES, changed);
			kept = 0;
		}
	}
	n = came_back(display, &uva, &size, &pix, &fb, 8, kept ?
		      "unmapped in five pieces, the screen this task's until "
		      "the last went," : "unmapped in five pieces", last,
		      "the kernel kept the mapping's record, and its console "
		      "quiet");
	if (n > 0 && kept)
		passed++;
	return done();
}
