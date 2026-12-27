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
 * kernel's console step back from it -- and draws a cleared screen and one
 * line, the one it says on the wire, in the console's own font and colours, so
 * that what reads the console's screen (scripts/fbcons-readback.py) reads this
 * too.
 *
 * Then it serves display.defs on its chora's control port, for gpu_server, the
 * control plane above it (#970, decided 05/12/2026): one session at a time,
 * bound with a RESOURCE_FRAMEBUFFER capability for this device, on a port only
 * the client holds; the client lends a buffer of the framebuffer's size and
 * layout, through a memory entry, and each rectangle it presents is copied from
 * it onto the framebuffer before the answer.  The session ends when the
 * client's last send right goes, and the screen keeps what was presented last.
 *
 * A display device that holds no framebuffer of the firmware's -- the second
 * GPU of a hybrid laptop -- or a kernel that publishes none is said, and the
 * module stays, drawing nothing: an attach that failed would have the HAL start
 * it again until its limit, for a device there is nothing to do with.  A depth
 * other than 32 bits is said the same way, until bootfb draws in it.
 */

#include "libdriver.h"
#include "chora_module.h"
#include "display_types.h"		/* display.defs's types (#970) */
#include "display_server.h"		/* display.defs's server half */

#include <device/fbcons_font.h>		/* the console's 8x16 font (#568) */
#include <mach/notify.h>		/* the no-senders notification, #981 */
#include <mach/urmach_identity.h>	/* urmach_msg_sender() (#747) */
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

/* #970: the session gpu_server draws through (display.defs). */
static struct driver		*dev;		/* the device, for the routines */
static struct display_geometry	 display;	/* what display_bind() answers */
static mach_port_t		 session;	/* MACH_PORT_NULL: none */
static const volatile uint8_t	*lent;		/* the client's buffer, mapped */
static uint64_t			 sender;	/* who sent the request served */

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

	dev = d;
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
		/* The console has stepped back for as long as it is mapped. */
		if (kr == KERN_SUCCESS)
			(void)driver_unmap_region(d, va, size);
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

	/* #970: what a session draws in, rows of 32-bit pixels, packed. */
	display.width = geo.width;
	display.height = geo.height;
	display.bpp = geo.bpp;
	display.stride = geo.width * 4;
	display.buffer_size = display.stride * geo.height;
	display.red_pos = geo.red_pos;
	display.red_size = geo.red_size;
	display.green_pos = geo.green_pos;
	display.green_size = geo.green_size;
	display.blue_pos = geo.blue_pos;
	display.blue_size = geo.blue_size;
	return 0;
}

/*
 * #970: display.defs.
 */

/* The session over: the buffer unmapped, the port gone, said why. */
static void
end_session(const char *why)
{
	if (lent != NULL) {
		driver_unmap_lent(dev, lent, display.buffer_size);
		lent = NULL;
	}
	driver_client_port_end(dev, session);
	session = MACH_PORT_NULL;
	driver_log(dev, "the session is over: %s (#970)", why);
}

kern_return_t
display_S_bind(mach_port_t control, display_cap_t cap, mach_port_t *port,
	       display_geometry_t *geometry)
{
	kern_return_t	kr;

	(void)control;
	if (fb == NULL) {
		driver_log(dev, "no session for task 0x%llx: this device holds no "
			   "framebuffer bootfb draws on", (unsigned long long)sender);
		return KERN_FAILURE;
	}
	kr = driver_client_holds(dev, &cap, sender, RESOURCE_FRAMEBUFFER,
				 CAP_OP_FB_PRESENT);
	if (kr != KERN_SUCCESS) {
		driver_log(dev, "no session for task 0x%llx: what it showed is no "
			   "capability of its own to present on this display "
			   "(0x%x)", (unsigned long long)sender, kr);
		return KERN_NO_ACCESS;
	}
	if (MACH_PORT_VALID(session)) {
		driver_log(dev, "no session for task 0x%llx: another holds the "
			   "display", (unsigned long long)sender);
		return KERN_RESOURCE_SHORTAGE;
	}
	kr = driver_client_port(dev, &session);
	if (kr != KERN_SUCCESS) {
		session = MACH_PORT_NULL;
		driver_log(dev, "no session for task 0x%llx: no port for it "
			   "(0x%x)", (unsigned long long)sender, kr);
		return kr;
	}
	*port = session;
	*geometry = display;
	driver_log(dev, "a session for task 0x%llx: %ux%ux%u, a buffer of %u "
		   "bytes in rows of %u (#970)", (unsigned long long)sender,
		   display.width, display.height, display.bpp,
		   display.buffer_size, display.stride);
	return KERN_SUCCESS;
}

/*
 * ⚠️ A refusal leaves the entry's right to mach_msg_server(), which destroys
 * a request whose answer is an error; the right is this routine's to give back
 * only once it has taken it.
 */
kern_return_t
display_S_attach_buffer(mach_port_t port, mach_port_t buffer, vm_size_t size)
{
	const volatile void	*va = NULL;
	kern_return_t		 kr;

	if (!MACH_PORT_VALID(session) || port != session)
		return KERN_NO_ACCESS;
	if (size < display.buffer_size)
		return KERN_INVALID_ARGUMENT;
	kr = driver_map_lent(dev, buffer, display.buffer_size, &va);
	if (kr != KERN_SUCCESS) {
		driver_log(dev, "the buffer lent was not mapped: 0x%x", kr);
		return kr;
	}
	(void)mach_port_deallocate(mach_task_self(), buffer);
	if (lent != NULL)
		driver_unmap_lent(dev, lent, display.buffer_size);
	lent = (const volatile uint8_t *)va;
	return KERN_SUCCESS;
}

kern_return_t
display_S_present(mach_port_t port, unsigned x, unsigned y, unsigned width,
		  unsigned height)
{
	unsigned int	row, col;

	if (!MACH_PORT_VALID(session) || port != session)
		return KERN_NO_ACCESS;
	if (lent == NULL)
		return KERN_FAILURE;
	if (width == 0 || height == 0 || x >= display.width ||
	    y >= display.height || width > display.width - x ||
	    height > display.height - y)
		return KERN_INVALID_ARGUMENT;
	for (row = y; row < y + height; row++) {
		const volatile uint32_t *src = (const volatile uint32_t *)
		    (lent + (uint64_t)row * display.stride) + x;
		volatile uint32_t *dst = row_at(row) + x;

		for (col = 0; col < width; col++)
			dst[col] = src[col];
	}
	return KERN_SUCCESS;
}

/*
 * The requests chora's own routines did not take: the session's end, when the
 * kernel says its last send right went (#981: only the kernel's, which comes
 * through the send-once right asked for it), and display.defs, with its
 * sender's identity for display_S_bind() to check the capability against.
 */
static boolean_t
bootfb_serve(mach_msg_header_t *in, mach_msg_header_t *out)
{
	if (in->msgh_id == MACH_NOTIFY_NO_SENDERS &&
	    urmach_notification_from_kernel(in)) {
		if (MACH_PORT_VALID(session) && in->msgh_local_port == session)
			end_session("its last send right went");
		((mig_reply_error_t *)out)->RetCode = MIG_NO_REPLY;
		((mig_reply_error_t *)out)->Head.msgh_size =
			sizeof(mig_reply_error_t);
		return TRUE;
	}
	sender = urmach_msg_sender(in);
	return display_server(in, out);
}

const struct chora_module_ops bootfb_chora_ops = {
	.name		= "bootfb",
	.attach		= bootfb_attach,
	.serve		= bootfb_serve,
	.serve_max	= display_S_display_subsystem_MAX_MESSAGE,
};
