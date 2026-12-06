/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * display_test -- the session bootfb opens on its chora's control port for the
 * control plane above it (#970): display.defs, asked as gpu_server asks it.
 *
 *   [1] a bind showing a token that is no capability of this task's -- a
 *       zeroed one -- is refused, KERN_NO_ACCESS;
 *   [2] a bind showing this task's capability for another device's display is
 *       refused the same way;
 *   [3] a bind showing its capability for the display device opens a session,
 *       and the geometry answered is a 32-bit display in packed rows;
 *   [4] a second bind while the session holds the display is refused,
 *       KERN_RESOURCE_SHORTAGE;
 *   [5] a present before a buffer is lent is refused, KERN_FAILURE, and one
 *       sent to the control port instead of the session's, KERN_NO_ACCESS;
 *   [6] a buffer lent with less than the geometry asks is refused,
 *       KERN_INVALID_ARGUMENT;
 *   [7] the buffer lent, the screen drawn in it -- black, and one line in the
 *       console's font on the second row of characters -- and presented but
 *       for the first row, which keeps bootfb's own line; a rectangle off the
 *       display is refused, KERN_INVALID_ARGUMENT.  The line is said on the
 *       wire as well, so that scripts/fbcons-readback.py finds both lines on
 *       the screen, each where it should be;
 *   [8] a message with the no-senders notification's id, sent to the session
 *       by this task and not by the kernel, leaves the session as it was: a
 *       present after it is answered (#981);
 *   [9] the session's send right given back, a new bind is answered within a
 *       second: the module ended the session when its last send right went;
 *  [10] on the new session, a port of this task's that is no memory entry,
 *       lent as the buffer, is refused, KERN_INVALID_ARGUMENT, and a present
 *       after it is answered: vm_map() would have taken the port for a
 *       pager's and waited on it for ever, the control thread with it.
 *
 * Between [7] and [8], a measure and no arm: what a present costs, the call
 * against the copy, on 64 of a 1x1 rectangle, of one row of characters and of
 * the screen below its first row (#970: whether a present wants FLIPC).
 *
 * The last of bootfb.conf, after bootfb_test, so that its last line ends the
 * run.  NOT ASKED, and 0 of 0, without a display device.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>		/* SWITCH_OPTION_WAIT */
#include <mach/mach_host.h>		/* urmach_make_memory_entry() */
#include <mach/memory_entry.h>		/* its segments (#911) */
#include <mach/notify.h>			/* mach_no_senders_notification_t */
#include <mach/mach_host.h>		/* host_get_clock_service() */
#include <mach/clock.h>			/* clock_get_time() */
#include <mach/cap_types.h>
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <servers/netname_wait.h>
#include <device/fbcons_font.h>		/* the console's 8x16 font (#568) */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <libcap.h>			/* cap_request() */
#include "display_types.h"
#include "display.h"			/* MIG: display.defs's client half */
#include "hal.h"			/* MIG: hal_list_devices */
#include "hal_server.h"			/* struct hal_device_info */

#define WAIT_MS		10000
#define STEP_MS		100
#define REBIND_MS	1000
#define ARMS		10
#define FONT_W		8
#define FONT_H		16
#define LINE_MAX	160

static unsigned int	passed;

static void
arm(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void
arm(int ok, const char *fmt, ...)
{
	char	buf[400];
	va_list	ap;

	va_start(ap, fmt);
	(void)vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	printf("display_test: %s%s\n", buf, ok ? "" : " -- WRONG");
	if (ok)
		passed++;
}

static unsigned int
bdf_of(const struct hal_device_info *d)
{
	return (unsigned int)(d->bus << 8 | d->slot << 3 | d->func);
}

/* The first display device the HAL lists: 1, 0 for none, -1 unasked. */
static int
find_display(mach_port_t hal, unsigned int *bdf)
{
	vm_offset_t		data = 0;
	mach_msg_type_number_t	cnt = 0;
	const struct hal_device_info *d;
	unsigned int		i, n = 0;
	int			found = 0;

	if (hal_list_devices(hal, &data, &cnt, &n) != KERN_SUCCESS)
		return -1;
	d = (const struct hal_device_info *)data;
	if (n > cnt / sizeof(*d))
		n = cnt / sizeof(*d);
	for (i = 0; i < n && !found; i++)
		if ((d[i].class_rev >> 24) == PCI_CLASS_DISPLAY) {
			*bdf = bdf_of(&d[i]);
			found = 1;
		}
	if (cnt != 0)
		(void)vm_deallocate(mach_task_self(), data, cnt);
	return found;
}

/* An eight-bit intensity, in a channel of the display's own layout. */
static uint32_t
channel(unsigned int v8, unsigned int pos, unsigned int size)
{
	uint32_t v = size >= 8 ? (uint32_t)v8 << (size - 8)
			       : (uint32_t)v8 >> (8 - size);

	return v << pos;
}

/* One line at character row `row' of the buffer, in white on black. */
static void
draw_line(uint8_t *buf, const struct display_geometry *g, unsigned int row,
	  const char *s)
{
	uint32_t	fg = channel(255, g->red_pos, g->red_size) |
			     channel(255, g->green_pos, g->green_size) |
			     channel(255, g->blue_pos, g->blue_size);
	unsigned int	col, gy, gx;

	if (fg == 0)
		fg = 0xffffffffu;	/* no layout given: every bit */
	for (col = 0; s[col] != '\0'; col++) {
		const unsigned char *glyph = fbcons_font8x16[(unsigned char)s[col]];

		if ((col + 1) * FONT_W > g->width ||
		    (row + 1) * FONT_H > g->height)
			return;
		for (gy = 0; gy < FONT_H; gy++) {
			uint32_t *p = (uint32_t *)(buf + (uint64_t)(row * FONT_H +
				      gy) * g->stride) + col * FONT_W;

			for (gx = 0; gx < FONT_W; gx++)
				p[gx] = (glyph[gy] & (0x80u >> gx)) ? fg : 0;
		}
	}
}

#define MEASURE_N	64

/* Nanoseconds a present of the rectangle takes, the mean of MEASURE_N. */
static unsigned long long
present_ns(mach_port_t clock, mach_port_t session, unsigned int x,
	   unsigned int y, unsigned int w, unsigned int h)
{
	tvalspec_t	a, b;
	unsigned int	i;

	if (clock_get_time(clock, &a) != KERN_SUCCESS)
		return 0;
	for (i = 0; i < MEASURE_N; i++)
		if (display_present(session, x, y, w, h) != KERN_SUCCESS)
			return 0;
	if (clock_get_time(clock, &b) != KERN_SUCCESS)
		return 0;
	return ((unsigned long long)((long long)b.tv_sec - (long long)a.tv_sec) *
		1000000000ULL + (unsigned long long)(long long)(b.tv_nsec -
		a.tv_nsec)) / MEASURE_N;
}

/* A memory entry over [addr, addr + size), one segment the module can only read. */
static kern_return_t
make_entry(vm_address_t addr, vm_size_t size, mach_port_t *entry)
{
	urmach_memory_entry_ends_t	ends;
	urmach_memory_entry_prots_t	prots;

	memset(ends, 0, sizeof(ends));
	memset(prots, 0, sizeof(prots));
	ends[0] = size;
	prots[0] = VM_PROT_READ;
	*entry = MACH_PORT_NULL;
	return urmach_make_memory_entry(mach_task_self(), addr, size, ends,
					prots, 1, entry);
}

int
main(int argc, char **argv)
{
	mach_port_t		hal = MACH_PORT_NULL, control = MACH_PORT_NULL;
	mach_port_t		session = MACH_PORT_NULL, other = MACH_PORT_NULL;
	mach_port_t		entry = MACH_PORT_NULL;
	struct display_geometry	g, g2;
	display_cap_t		zero, mine, elsewhere;
	unsigned int		bdf = 0, waited;
	vm_address_t		buf = 0;
	vm_size_t		size = 0;
	kern_return_t		kr, kr2;
	char			want[64], line[LINE_MAX];
	int			n;

	(void)argc;
	(void)argv;
	printf("display_test: started\n");

	if (netname_wait(name_server_port, "hal", &hal) != KERN_SUCCESS) {
		printf("display_test: the HAL never registered -- WRONG\n");
		printf("display_test: 0 of %d arms passed -- WRONG\n", ARMS);
		return 0;
	}
	n = find_display(hal, &bdf);
	if (n <= 0) {
		printf("display_test: NOT ASKED -- %s\n", n < 0 ?
		       "the HAL could not be asked" :
		       "the HAL names no display device");
		printf("display_test: 0 of 0 arms passed\n");
		return 0;
	}
	(void)snprintf(want, sizeof(want), "bootfb@%02x:%02x.%x", bdf >> 8,
		       (bdf >> 3) & 0x1f, bdf & 7);
	for (waited = 0; waited <= WAIT_MS; waited += STEP_MS) {
		if (netname_look_up(name_server_port, "", want, &control) ==
		    KERN_SUCCESS)
			break;
		control = MACH_PORT_NULL;
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, STEP_MS);
	}
	if (!MACH_PORT_VALID(control)) {
		printf("display_test: %s never checked its control port in -- "
		       "WRONG\n", want);
		printf("display_test: 0 of %d arms passed -- WRONG\n", ARMS);
		return 0;
	}
	memset(&zero, 0, sizeof(zero));
	memset(&mine, 0, sizeof(mine));
	memset(&elsewhere, 0, sizeof(elsewhere));
	kr = cap_request(RESOURCE_FRAMEBUFFER, bdf, CAP_OP_FB_PRESENT, 0, &mine);
	kr2 = cap_request(RESOURCE_FRAMEBUFFER, bdf == 0 ? 8 : 0,
			  CAP_OP_FB_PRESENT, 0, &elsewhere);
	if (kr != KERN_SUCCESS || kr2 != KERN_SUCCESS) {
		printf("display_test: cap_server issued no capability to present "
		       "(0x%x, 0x%x) -- WRONG\n", kr, kr2);
		printf("display_test: 0 of %d arms passed -- WRONG\n", ARMS);
		return 0;
	}

	/* [1] */
	kr = display_bind(control, zero, &other, &g2);
	arm(kr == KERN_NO_ACCESS, "[1] a bind showing a zeroed token: 0x%x, "
	    "where KERN_NO_ACCESS (0x%x) was asked", kr, KERN_NO_ACCESS);
	if (kr == KERN_SUCCESS)
		(void)mach_port_deallocate(mach_task_self(), other);

	/* [2] */
	kr = display_bind(control, elsewhere, &other, &g2);
	arm(kr == KERN_NO_ACCESS, "[2] a bind showing this task's capability "
	    "for %02x:%02x.%x, not the display: 0x%x, where KERN_NO_ACCESS was "
	    "asked", (bdf == 0 ? 8 : 0) >> 8, ((bdf == 0 ? 8 : 0) >> 3) & 0x1f,
	    (bdf == 0 ? 8 : 0) & 7, kr);
	if (kr == KERN_SUCCESS)
		(void)mach_port_deallocate(mach_task_self(), other);

	/* [3] */
	memset(&g, 0, sizeof(g));
	kr = display_bind(control, mine, &session, &g);
	if (kr == KERN_SUCCESS && g.bpp == 32 && g.width != 0 &&
	    g.height != 0 && g.stride == g.width * 4 &&
	    g.buffer_size == g.stride * g.height)
		arm(1, "[3] a session on %s: %ux%ux%u, a buffer of %u bytes in "
		    "rows of %u", want, g.width, g.height, g.bpp,
		    g.buffer_size, g.stride);
	else {
		arm(0, "[3] a bind showing this task's capability for the "
		    "display: 0x%x, %ux%ux%u, rows of %u, a buffer of %u",
		    kr, g.width, g.height, g.bpp, g.stride, g.buffer_size);
		printf("display_test: %u of %d arms passed%s\n", passed, ARMS,
		       passed == ARMS ? "" : " -- WRONG");
		return 0;
	}

	/* [4] */
	kr = display_bind(control, mine, &other, &g2);
	arm(kr == KERN_RESOURCE_SHORTAGE, "[4] a second bind while the session "
	    "holds the display: 0x%x, where KERN_RESOURCE_SHORTAGE (0x%x) was "
	    "asked", kr, KERN_RESOURCE_SHORTAGE);
	if (kr == KERN_SUCCESS)
		(void)mach_port_deallocate(mach_task_self(), other);

	/* [5] */
	kr = display_present(session, 0, 0, 1, 1);
	kr2 = display_present(control, 0, 0, 1, 1);
	/* ⚠️ Not the name of 5 in the line: the harness takes it for a failure. */
	arm(kr == KERN_FAILURE && kr2 == KERN_NO_ACCESS, "[5] a present before "
	    "a buffer is lent: 0x%x, where 0x%x, no buffer yet, was asked; one "
	    "to the control port: 0x%x, where KERN_NO_ACCESS was asked", kr,
	    KERN_FAILURE, kr2);

	/* [6] */
	size = (g.buffer_size + vm_page_size - 1) & ~(vm_size_t)(vm_page_size - 1);
	kr = vm_allocate(mach_task_self(), &buf, size, TRUE);
	if (kr == KERN_SUCCESS)
		kr = make_entry(buf, size, &entry);
	if (kr != KERN_SUCCESS) {
		arm(0, "[6] no buffer of %lu bytes to lend: 0x%x",
		    (unsigned long)size, kr);
		printf("display_test: %u of %d arms passed%s\n", passed, ARMS,
		       passed == ARMS ? "" : " -- WRONG");
		return 0;
	}
	kr = display_attach_buffer(session, entry, g.buffer_size - 1);
	arm(kr == KERN_INVALID_ARGUMENT, "[6] a buffer lent as %u bytes, one "
	    "less than the geometry asks: 0x%x, where KERN_INVALID_ARGUMENT was "
	    "asked", g.buffer_size - 1, kr);
	entry = MACH_PORT_NULL;		/* moved: the module, or its refusal, has it */

	/* [7] */
	(void)snprintf(line, sizeof(line), "display_test: drawn through %s's "
		       "session on its %ux%ux%u display (#970)", want,
		       g.width, g.height, g.bpp);
	memset((void *)buf, 0, size);
	draw_line((uint8_t *)buf, &g, 1, line);
	kr = make_entry(buf, size, &entry);
	if (kr == KERN_SUCCESS)
		kr = display_attach_buffer(session, entry, size);
	if (kr == KERN_SUCCESS)
		kr = display_present(session, 0, FONT_H, g.width,
				     g.height - FONT_H);
	kr2 = display_present(session, g.width - 1, 0, 2, 1);
	printf("%s\n", line);
	arm(kr == KERN_SUCCESS && kr2 == KERN_INVALID_ARGUMENT, "[7] the buffer "
	    "lent and the screen presented below its first row: 0x%x; a "
	    "rectangle one pixel past the right edge: 0x%x, where "
	    "KERN_INVALID_ARGUMENT was asked", kr, kr2);

	/* The measure: what the call costs against what the copy does. */
	{
		mach_port_t clock = MACH_PORT_NULL;

		if (host_get_clock_service(mach_host_self(), REALTIME_CLOCK,
					   &clock) == KERN_SUCCESS)
			printf("display_test: measured, the mean of %d presents: a "
			       "1x1 rectangle %llu ns, a row of characters, %ux%u, "
			       "%llu ns, the screen below its first row, %ux%u, "
			       "%llu ns (#970)\n", MEASURE_N,
			       present_ns(clock, session, 0, FONT_H, 1, 1),
			       g.width, FONT_H,
			       present_ns(clock, session, 0, FONT_H, g.width,
					  FONT_H),
			       g.width, g.height - FONT_H,
			       present_ns(clock, session, 0, FONT_H, g.width,
					  g.height - FONT_H));
	}

	/* [8] */
	{
		mach_no_senders_notification_t	forged;

		memset(&forged, 0, sizeof(forged));
		forged.not_header.msgh_bits =
			MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		forged.not_header.msgh_size = sizeof(forged) -
					      sizeof(forged.trailer);
		forged.not_header.msgh_remote_port = session;
		forged.not_header.msgh_local_port = MACH_PORT_NULL;
		forged.not_header.msgh_id = MACH_NOTIFY_NO_SENDERS;
		forged.not_count = 1;
		kr2 = mach_msg(&forged.not_header, MACH_SEND_MSG,
			       forged.not_header.msgh_size, 0, MACH_PORT_NULL,
			       MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		kr = display_present(session, 0, FONT_H, g.width, FONT_H);
		arm(kr2 == MACH_MSG_SUCCESS && kr == KERN_SUCCESS, "[8] a message "
		    "with the no-senders id sent to the session by this task: "
		    "0x%x; a present after it: 0x%x, the session still there",
		    kr2, kr);
	}

	/* [9] */
	(void)mach_port_deallocate(mach_task_self(), session);
	session = MACH_PORT_NULL;
	kr = KERN_FAILURE;
	for (waited = 0; waited <= REBIND_MS; waited += 50) {
		kr = display_bind(control, mine, &session, &g2);
		if (kr != KERN_RESOURCE_SHORTAGE)
			break;
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 50);
	}
	arm(kr == KERN_SUCCESS, "[9] the session's send right given back, a "
	    "new bind answered 0x%x after %u ms", kr, waited);

	/*
	 * [10] #970.  ⚠️ Not the name of 5 in the line that passes: the harness
	 * takes its FAIL for a failure.
	 */
	if (kr == KERN_SUCCESS) {
		mach_port_t	bogus = MACH_PORT_NULL;
		kern_return_t	k1;

		k1 = mach_port_allocate(mach_task_self(),
					MACH_PORT_RIGHT_RECEIVE, &bogus);
		if (k1 == KERN_SUCCESS)
			k1 = mach_port_insert_right(mach_task_self(), bogus,
						    bogus, MACH_MSG_TYPE_MAKE_SEND);
		if (k1 == KERN_SUCCESS)
			k1 = display_attach_buffer(session, bogus, size);
		kr2 = display_present(session, 0, FONT_H, 1, 1);
		arm(k1 == KERN_INVALID_ARGUMENT && kr2 == KERN_FAILURE, "[10] a "
		    "port of this task's, no memory entry, lent as the buffer: "
		    "0x%x, where KERN_INVALID_ARGUMENT was asked; a present after "
		    "it answered 0x%x, where 0x%x, no buffer yet, was asked", k1,
		    kr2, KERN_FAILURE);
		if (MACH_PORT_VALID(bogus))
			(void)mach_port_mod_refs(mach_task_self(), bogus,
						 MACH_PORT_RIGHT_RECEIVE, -1);
		(void)mach_port_deallocate(mach_task_self(), session);
	} else
		arm(0, "[10] no session to lend on, [9] having bound none");

	printf("display_test: %u of %d arms passed%s\n", passed, ARMS,
	       passed == ARMS ? "" : " -- WRONG");
	return 0;
}
