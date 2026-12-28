/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * display -- gpu_server's back-end on x86-64: the display, reached through the
 * module of chora that drives it, over ports (#970, decided 05/12/2026).
 *
 * gpu_server maps nothing of the GPU's.  The HAL names the display device and
 * the driver it started for it (bootfb@BB:DD.F today, virtio-gpu's tomorrow);
 * this module waits for that driver's control port, shows it a
 * RESOURCE_FRAMEBUFFER capability for the device and opens a session on it
 * (display.defs).  It draws in a buffer of its own memory that it lends the
 * driver through a memory entry (#911), and asks the driver to present the
 * rectangles that changed: the driver copies them onto the device.
 *
 * The text console lives here, in gpu_server, as #970 decided: four surfaces,
 * 0 the system log and 1-3 the virtual terminals, each a grid of character
 * cells the size of the screen in the console's 8x16 font, with rows scrolled
 * off kept for Shift+PgUp, and UTF-8 decoded to the font's glyphs as the
 * kernel's console decodes it (device/fbcons_utf8.h).  Only the active
 * surface is drawn.  Every call comes from text_render's worker, one at a
 * time (#499), so nothing here takes a lock.
 *
 * When the driver dies the kernel says so on gpu_notify_port, and the HAL
 * starts it again: refresh() opens a session on the new one and draws the
 * active surface whole, so that the clients' screen comes back (#970).
 *
 * Built into gpu_server, not loaded from the gpu pool: that pool is chora's
 * (bootfb.so), and its modules export chora's table, not this one.
 */

#include <mach.h>
#include <mach/kern_return.h>
#include <mach/mach_host.h>		/* urmach_make_memory_entry() (#911) */
#include <mach/memory_entry.h>
#include <mach/thread_switch.h>		/* SWITCH_OPTION_WAIT */
#include <mach/notify.h>		/* MACH_NOTIFY_DEAD_NAME (#970) */
#include <mach/cap_types.h>		/* RESOURCE_FRAMEBUFFER (#970) */
#include <mach/task_name.h>		/* URMACH_TASK_NAME_MAX */
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <servers/netname_wait.h>
#include <device/fbcons_font.h>		/* the console's 8x16 font (#568) */
#include <device/fbcons_utf8.h>		/* and its UTF-8 (#661) */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>

#include <gpu/gpu_module_abi.h>
#include <gpu/gpu_types.h>

#include "../gpu_server.h"
#include <libcap.h>			/* cap_request() */
#include "hal.h"			/* MIG: hal_get_device_driver */
#include "hal_server.h"			/* struct hal_device_info */
#include "display_types.h"		/* display.defs's types */
#include "display.h"			/* MIG: display.defs's client half */

#define FONT_W		8
#define FONT_H		16
#define NSURFACES	4		/* 0 the log, 1-3 the VTs (console.c) */
#define HIST_ROWS	256		/* rows kept above each surface */
#define DRIVER_WAIT_MS	10000		/* for the HAL's driver to check in */
#define DRIVER_STEP_MS	100

struct surface {
	unsigned char	*cells;		/* rows x cols glyphs, what it shows */
	unsigned char	*hist;		/* HIST_ROWS x cols, a ring */
	unsigned int	 hist_head;	/* the next row the ring takes */
	unsigned int	 hist_count;	/* rows in it */
	unsigned int	 view_off;	/* rows scrolled back; 0 is live */
	unsigned int	 row, col;	/* the cursor */
	struct fbcons_utf8 utf8;
};

struct display_priv {
	struct hal_device_info	 dev;
	unsigned int		 bdf;		/* bus << 8 | slot << 3 | func */
	char			 driver[URMACH_TASK_NAME_MAX];	/* its driver's */
	mach_port_t		 session;	/* MACH_PORT_NULL: none */
	struct display_geometry	 g;
	uint8_t			*shadow;	/* the buffer lent */
	vm_size_t		 shadow_size;
	unsigned int		 cols, rows;
	uint32_t		 fg, bg;
	struct surface		 surf[NSURFACES];
	unsigned int		 active;
	unsigned int		 dirty_lo, dirty_hi;	/* rows to present */
	uint64_t		 scrolls;
	int			 lost;		/* the driver went away */
};

static struct display_priv	the_display;

/* An eight-bit intensity, in a channel of the display's own layout. */
static uint32_t
channel(unsigned int v8, unsigned int pos, unsigned int size)
{
	uint32_t v = size >= 8 ? (uint32_t)v8 << (size - 8)
			       : (uint32_t)v8 >> (8 - size);

	return v << pos;
}

static void
mark(struct display_priv *p, unsigned int lo, unsigned int hi)
{
	if (lo < p->dirty_lo)
		p->dirty_lo = lo;
	if (hi > p->dirty_hi)
		p->dirty_hi = hi;
}

/* What screen row `r' of the active surface shows, as the view stands. */
static const unsigned char *
screen_row(struct display_priv *p, const struct surface *s, unsigned int r)
{
	if (r < s->view_off) {
		unsigned int back = s->view_off - r;	/* 1: the last kept */
		unsigned int i = (s->hist_head + HIST_ROWS - back) % HIST_ROWS;

		return s->hist + (size_t)i * p->cols;
	}
	return s->cells + (size_t)(r - s->view_off) * p->cols;
}

/* Draw rows [lo, hi) of the active surface into the buffer. */
static void
render(struct display_priv *p, unsigned int lo, unsigned int hi)
{
	const struct surface *s = &p->surf[p->active];
	unsigned int r, c, gy, gx;

	for (r = lo; r < hi; r++) {
		const unsigned char *cells = screen_row(p, s, r);

		for (gy = 0; gy < FONT_H; gy++) {
			uint32_t *px = (uint32_t *)(p->shadow +
				(uint64_t)(r * FONT_H + gy) * p->g.stride);

			for (c = 0; c < p->cols; c++) {
				unsigned char bits = fbcons_font8x16[cells[c]][gy];

				for (gx = 0; gx < FONT_W; gx++)
					px[c * FONT_W + gx] =
					    (bits & (0x80u >> gx)) ? p->fg : p->bg;
			}
		}
	}
}

/* The rows marked, drawn and presented; the mark cleared. */
static void
flush(struct display_priv *p)
{
	kern_return_t	kr;

	if (p->dirty_lo < p->dirty_hi && !p->lost) {
		render(p, p->dirty_lo, p->dirty_hi);
		kr = display_present(p->session, 0, p->dirty_lo * FONT_H,
				     p->g.width,
				     (p->dirty_hi - p->dirty_lo) * FONT_H);
		if (kr != KERN_SUCCESS) {
			printf("gpu_server: display: %s did not present rows "
			       "%u-%u: 0x%x -- the screen stays as it was "
			       "(#970)\n", p->driver, p->dirty_lo,
			       p->dirty_hi - 1, kr);
			if (kr == MACH_SEND_INVALID_DEST ||
			    kr == MIG_SERVER_DIED)
				p->lost = 1;
		}
	}
	p->dirty_lo = p->rows;
	p->dirty_hi = 0;
}

/* The top row into the ring, the rest up one, the last one blank. */
static void
scroll_up(struct display_priv *p, struct surface *s, int shown)
{
	memcpy(s->hist + (size_t)s->hist_head * p->cols, s->cells, p->cols);
	s->hist_head = (s->hist_head + 1) % HIST_ROWS;
	if (s->hist_count < HIST_ROWS)
		s->hist_count++;
	memmove(s->cells, s->cells + p->cols, (size_t)(p->rows - 1) * p->cols);
	memset(s->cells + (size_t)(p->rows - 1) * p->cols, ' ', p->cols);
	p->scrolls++;
	if (shown)
		mark(p, 0, p->rows);
}

/* One thing to draw at the cursor: a byte below 0x100, or a glyph. */
static void
put(struct display_priv *p, struct surface *s, unsigned int code, int shown)
{
	if (code & FBCONS_UTF8_GLYPH) {
		if (s->col >= p->cols) {
			s->col = 0;
			if (++s->row == p->rows) {
				scroll_up(p, s, shown);
				s->row = p->rows - 1;
			}
		}
		s->cells[(size_t)s->row * p->cols + s->col] =
			(unsigned char)(code & 0xff);
		if (shown)
			mark(p, s->row, s->row + 1);
		s->col++;
		return;
	}
	switch (code) {
	case '\n':
		s->col = 0;
		if (++s->row == p->rows) {
			scroll_up(p, s, shown);
			s->row = p->rows - 1;
		}
		break;
	case '\r':
		s->col = 0;
		break;
	case '\b':
		if (s->col > 0)
			s->col--;
		break;
	case '\t':
		s->col = (s->col + 8) & ~7u;
		if (s->col > p->cols)
			s->col = p->cols;
		break;
	default:
		if (code >= 0x20 && code < 0x7f)
			put(p, s, FBCONS_UTF8_GLYPH | code, shown);
		break;
	}
}

static int
display_text_puts(void *priv, uint32_t surface, const char *buf, size_t len)
{
	struct display_priv	*p = priv;
	struct surface		*s;
	unsigned int		 out[2], n, i;
	size_t			 k;
	int			 shown;

	if (surface >= NSURFACES)
		surface = 0;
	s = &p->surf[surface];
	/* Text for the surface on the screen brings its view back to live. */
	shown = surface == p->active;
	if (shown && s->view_off != 0) {
		s->view_off = 0;
		mark(p, 0, p->rows);
	}
	for (k = 0; k < len; k++) {
		n = fbcons_utf8_feed(&s->utf8, (unsigned char)buf[k], out);
		for (i = 0; i < n; i++)
			put(p, s, out[i], shown);
	}
	if (shown)
		flush(p);
	return 0;
}

static int
display_text_set_active(void *priv, uint32_t surface)
{
	struct display_priv *p = priv;

	if (surface >= NSURFACES)
		return -1;
	p->active = surface;
	mark(p, 0, p->rows);
	flush(p);
	return 0;
}

static int
display_text_scroll(void *priv, int delta)
{
	struct display_priv	*p = priv;
	struct surface		*s = &p->surf[p->active];
	long			 v = (long)s->view_off + delta;

	if (v < 0)
		v = 0;
	if (v > (long)s->hist_count)
		v = (long)s->hist_count;
	if ((unsigned int)v != s->view_off) {
		s->view_off = (unsigned int)v;
		mark(p, 0, p->rows);
		flush(p);
	}
	return 0;
}

static uint32_t
display_text_surface_count(void *priv)
{
	(void)priv;
	return NSURFACES;
}

static uint64_t
display_get_scroll_count(void *priv)
{
	return ((struct display_priv *)priv)->scrolls;
}

static uint32_t
display_display_count(void *priv)
{
	return ((struct display_priv *)priv)->session != MACH_PORT_NULL ? 1 : 0;
}

/* The display device the HAL named; the rest is attach's. */
static void *
display_probe(const struct hal_device_info *dev)
{
	struct display_priv *p = &the_display;

	if (dev == NULL) {
		printf("gpu_server: display: the HAL names no display device, "
		       "so there is nothing to draw on\n");
		return NULL;
	}
	memset(p, 0, sizeof(*p));
	p->dev = *dev;
	p->bdf = dev->bus << 8 | dev->slot << 3 | dev->func;
	return p;
}

/*
 * The driver the HAL started for the device, by its name, and its control
 * port once it has checked it in: the HAL starts it on its own time, and a
 * chora checks its port in only once its module drives the device (#964).
 */
static mach_port_t
driver_port(struct display_priv *p)
{
	mach_port_t		hal = MACH_PORT_NULL, port = MACH_PORT_NULL;
	mach_msg_type_number_t	len;
	unsigned int		waited;

	if (netname_wait(name_server_port, "hal", &hal) != KERN_SUCCESS)
		return MACH_PORT_NULL;
	for (waited = 0; waited <= DRIVER_WAIT_MS; waited += DRIVER_STEP_MS) {
		len = sizeof(p->driver);
		memset(p->driver, 0, sizeof(p->driver));
		if (hal_get_device_driver(hal, p->dev.bus, p->dev.slot,
					  p->dev.func, p->driver, &len) ==
		    KERN_SUCCESS && p->driver[0] != '\0') {
			p->driver[sizeof(p->driver) - 1] = '\0';
			if (netname_look_up(name_server_port, "", p->driver,
					    &port) == KERN_SUCCESS)
				break;
		}
		port = MACH_PORT_NULL;
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				    DRIVER_STEP_MS);
	}
	(void)mach_port_deallocate(mach_task_self(), hal);
	return port;
}

/* A memory entry over the buffer: one segment, which the driver only reads. */
static kern_return_t
lend(struct display_priv *p, mach_port_t *entry)
{
	urmach_memory_entry_ends_t	ends;
	urmach_memory_entry_prots_t	prots;

	memset(ends, 0, sizeof(ends));
	memset(prots, 0, sizeof(prots));
	ends[0] = p->shadow_size;
	prots[0] = VM_PROT_READ;
	*entry = MACH_PORT_NULL;
	return urmach_make_memory_entry(mach_task_self(),
					(vm_address_t)p->shadow, p->shadow_size,
					ends, prots, 1, entry);
}

/*
 * #970: an attach that failed after its bind lets the session go, so that the
 * driver's display is free again: a session gpu_server kept and never used
 * would have the driver refuse every later bind for as long as gpu_server
 * lives.  ⚠️ Not the entry's right after a send that failed: whether the send
 * left it here is not said, and a name the dispatch thread may have been given
 * since is not this module's to deallocate.
 */
static int
attach_failed(struct display_priv *p)
{
	if (MACH_PORT_VALID(p->session))
		(void)mach_port_deallocate(mach_task_self(), p->session);
	p->session = MACH_PORT_NULL;
	return -1;
}

/*
 * #970: a geometry gpu_server can draw in: 32-bit pixels, room for a cell,
 * rows of the width at least, and a buffer that holds them all -- the driver's
 * word, which sizes the buffer and every row render() writes.
 */
static int
geometry_drawable(const struct display_geometry *g)
{
	return g->bpp == 32 && g->width >= FONT_W && g->height >= FONT_H &&
	       g->width <= 0x40000000u / 4 && g->stride >= g->width * 4 &&
	       (uint64_t)g->stride * g->height <= g->buffer_size;
}

/*
 * A session on the display's driver: its control port, a capability for the
 * device, the bind, the buffer lent, and the kernel's word when the driver's
 * port dies (#970).  The buffer is made the first time and lent as it is after;
 * a driver started again answers the geometry it answered before, and one that
 * does not is refused, since the cells are the old screen's size.  A bind on
 * the name the dead driver left, before the name server has taken it out, finds
 * a dead port: the name is asked again, for the time the HAL has to start one.
 */
static int
open_session(struct display_priv *p)
{
	struct display_geometry	 g;
	mach_port_t		 control, entry = MACH_PORT_NULL;
	mach_port_t		 prev = MACH_PORT_NULL;
	struct uros_cap		 cap;
	vm_address_t		 a = 0;
	unsigned int		 waited;
	kern_return_t		 kr = KERN_FAILURE;

	memset(&cap, 0, sizeof(cap));
	if (cap_request(RESOURCE_FRAMEBUFFER, p->bdf, CAP_OP_FB_PRESENT, 0,
			&cap) != KERN_SUCCESS) {
		printf("gpu_server: display: cap_server issued no capability to "
		       "present on %02x:%02x.%x (#970)\n", p->dev.bus,
		       p->dev.slot, p->dev.func);
		return -1;
	}
	for (waited = 0; waited <= DRIVER_WAIT_MS; waited += DRIVER_STEP_MS) {
		control = driver_port(p);
		if (!MACH_PORT_VALID(control))
			break;
		memset(&g, 0, sizeof(g));
		kr = display_bind(control, cap, &p->session, &g);
		(void)mach_port_deallocate(mach_task_self(), control);
		if (kr != MACH_SEND_INVALID_DEST && kr != MIG_SERVER_DIED)
			break;
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				    DRIVER_STEP_MS);
	}
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: display: no session on %s: 0x%x (#970)\n",
		       p->driver[0] ? p->driver : "its driver", kr);
		return -1;
	}
	if (!geometry_drawable(&g)) {
		printf("gpu_server: display: no session on %s: %ux%ux%u, rows "
		       "of %u, a buffer of %u (#970)\n", p->driver, g.width,
		       g.height, g.bpp, g.stride, g.buffer_size);
		return attach_failed(p);
	}
	if (p->shadow != NULL && memcmp(&g, &p->g, sizeof(g)) != 0) {
		printf("gpu_server: display: %s answers %ux%ux%u, and the "
		       "screen was %ux%ux%u: not drawn on (#970)\n", p->driver,
		       g.width, g.height, g.bpp, p->g.width, p->g.height,
		       p->g.bpp);
		return attach_failed(p);
	}
	p->g = g;

	if (p->shadow == NULL) {
		p->shadow_size = (p->g.buffer_size + vm_page_size - 1) &
				 ~(vm_size_t)(vm_page_size - 1);
		kr = vm_allocate(mach_task_self(), &a, p->shadow_size, TRUE);
		if (kr != KERN_SUCCESS) {
			printf("gpu_server: display: no buffer to lend: 0x%x\n",
			       kr);
			return attach_failed(p);
		}
		p->shadow = (uint8_t *)a;
	}
	kr = lend(p, &entry);
	if (kr == KERN_SUCCESS)
		kr = display_attach_buffer(p->session, entry, p->shadow_size);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: display: no buffer lent to %s: 0x%x\n",
		       p->driver, kr);
		return attach_failed(p);
	}

	/* #970: word when the driver dies, so that a new one is drawn on;
	 * at once, if it is dead by now (#1199). */
	if (MACH_PORT_VALID(gpu_notify_port)) {
		kr = mach_port_request_notification(mach_task_self(),
						    p->session,
						    MACH_NOTIFY_DEAD_NAME,
						    TRUE, gpu_notify_port,
						    MACH_MSG_TYPE_MAKE_SEND_ONCE,
						    &prev);
		if (kr == KERN_SUCCESS && MACH_PORT_VALID(prev))
			(void)mach_port_deallocate(mach_task_self(), prev);
		if (kr != KERN_SUCCESS)
			printf("gpu_server: display: no word asked of %s's "
			       "death: 0x%x -- a driver started again is not "
			       "drawn on again\n", p->driver, kr);
	}
	return 0;
}

static int
display_attach(void *priv)
{
	struct display_priv	*p = priv;
	vm_address_t		 a = 0;
	vm_size_t		 grid;
	kern_return_t		 kr;
	unsigned int		 i;

	if (open_session(p) != 0)
		return -1;

	p->cols = p->g.width / FONT_W;
	p->rows = p->g.height / FONT_H;
	grid = (vm_size_t)(p->rows + HIST_ROWS) * p->cols;
	for (i = 0; i < NSURFACES; i++) {
		a = 0;
		kr = vm_allocate(mach_task_self(), &a, grid, TRUE);
		if (kr != KERN_SUCCESS) {
			printf("gpu_server: display: no room for surface %u's "
			       "cells: 0x%x\n", i, kr);
			return attach_failed(p);
		}
		p->surf[i].cells = (unsigned char *)a;
		p->surf[i].hist = (unsigned char *)a +
				  (size_t)p->rows * p->cols;
		memset(p->surf[i].cells, ' ', grid);
	}
	p->fg = channel(255, p->g.red_pos, p->g.red_size) |
		channel(255, p->g.green_pos, p->g.green_size) |
		channel(255, p->g.blue_pos, p->g.blue_size);
	if (p->fg == 0)
		p->fg = 0xffffffffu;	/* no layout given: every bit */
	p->bg = 0;
	p->active = 0;
	p->dirty_lo = 0;
	p->dirty_hi = p->rows;
	flush(p);			/* the whole screen, black */
	printf("gpu_server: display: %s's session, %ux%ux%u, %ux%u "
	       "characters on %u surfaces, drawn here and presented there "
	       "(#970)\n", p->driver, p->g.width, p->g.height, p->g.bpp,
	       p->cols, p->rows, NSURFACES);
	return 0;
}

/*
 * #970: the driver's port died -- the kernel said so on gpu_notify_port -- and
 * the HAL starts the driver again: the old session let go, a new one opened on
 * the new driver, and the active surface drawn whole, which is the screen the
 * clients had.  Until then the cells go on taking text and nothing is
 * presented.
 */
static int
display_refresh(void *priv)
{
	struct display_priv *p = priv;

	if (MACH_PORT_VALID(p->session))
		(void)mach_port_deallocate(mach_task_self(), p->session);
	p->session = MACH_PORT_NULL;
	p->lost = 1;
	printf("gpu_server: display: %s's session died with it; waiting for "
	       "the HAL to start it again (#970)\n", p->driver);
	if (open_session(p) != 0)
		return -1;
	p->lost = 0;
	mark(p, 0, p->rows);
	flush(p);
	printf("gpu_server: display: %s's session again, the driver started "
	       "again and surface %u drawn whole (#970)\n", p->driver,
	       p->active);
	return 0;
}

static void
display_detach(void *priv)
{
	struct display_priv *p = priv;

	if (MACH_PORT_VALID(p->session))
		(void)mach_port_deallocate(mach_task_self(), p->session);
	p->session = MACH_PORT_NULL;
}

const gpu_module_ops_t display_module_ops = {
	.name			= "display",
	.abi_version		= GPU_MODULE_ABI_VERSION,
	.priority		= 0,
	.probe			= display_probe,
	.attach			= display_attach,
	.detach			= display_detach,
	.display_count		= display_display_count,
	.text_puts		= display_text_puts,
	.get_scroll_count	= display_get_scroll_count,
	.text_surface_count	= display_text_surface_count,
	.text_set_active	= display_text_set_active,
	.text_scroll		= display_text_scroll,
	.refresh		= display_refresh,
};
