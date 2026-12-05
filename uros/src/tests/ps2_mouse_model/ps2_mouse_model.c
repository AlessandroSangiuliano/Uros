/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * ps2_mouse_model -- ps2_mouse.so's packets, its attach and its detach,
 * against a model of the 8042 and of a mouse, on the build machine (#1042).
 *
 * 🔑 A HOST TEST, for uart_irq_model's reason (#1034): what it asks of the
 * module no boot under qemu puts to it.  A byte goes missing from a packet
 * only when something else reads the mouse's byte, which #1042 stops ps2.so
 * from doing; qemu clamps a motion to +-127 (hw/input/ps2.c,
 * ps2_mouse_send_packet()), so a motion of 9 bits never reaches the module;
 * and qemu's mouse answers every command, so an attach that fails after
 * ENABLE_AUX never happens there.
 *
 * The module is ps2_mouse.c itself, included below.  The kernel's
 * device_io_port_read and device_io_port_write reach:
 *   - an 8042: one output buffer, its status saying whether a byte waits
 *     (OBF, bit 0) and whose (AUX, bit 5); the commands the module sends --
 *     ENABLE_AUX (0xA8), DISABLE_AUX (0xA7), READ_CFG (0x20), WRITE_CFG
 *     (0x60), WRITE_AUX (0xD4) -- and its configuration byte;
 *   - a mouse behind port 2, which ACKs (0xFA) every command and answers
 *     GET_DEV_ID (0xF2) with 3 once the IntelliMouse knock, sample rates 200,
 *     100 and 80, has been made, or a mouse that answers nothing.
 * A packet is the PS/2 one (qemu's hw/input/ps2.c, FreeBSD's
 * sys/sys/mouse.h): byte 0 with bit 3 set, X's sign in bit 4 and Y's in
 * bit 5, the overflow bits 6 and 7 clear; the low 8 bits of X, then of Y,
 * PS/2's Y counting up; then the wheel.  The clock is the model's, and moves
 * only when a case moves it.
 *
 * The questions, each a case:
 *   [1] a byte lost at each of a packet's four places, among packets whose
 *       bytes cannot pass for a first one (qemu's mouse_move 4 8: 28 04 F8
 *       00) and packets one of whose can (4, -8: 08 04 08 00): the packets
 *       after the mouse's next pause read as sent;
 *   [2] among packets whose bytes cannot pass for a first one, no pause: at
 *       most one event otherwise, and every packet after it as sent;
 *   [3] motions past +-127, both signs, on both axes: each read as itself;
 *   [4] a mouse that answers nothing: the attach fails, and port 2 and IRQ
 *       12 are off again; and the detach of one that attached turns them off.
 *   [5] no byte lost, but one byte of a packet read 3 s late, at each place
 *       after the first, among packets none of whose bytes but the first can
 *       start one: every packet as sent -- a slow byte is not a lost one.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int model_says;

static int model_printf(const char *fmt, ...)
	__attribute__((format(printf, 1, 2)));

/* The module's own lines, kept only with -v. */
static int
model_printf(const char *fmt, ...)
{
	va_list	ap;
	int	n;

	if (!model_says)
		return 0;
	va_start(ap, fmt);
	n = vprintf(fmt, ap);
	va_end(ap);
	return n;
}

#define printf model_printf
#include "modules/ps2_mouse.c"
#undef printf

/* ============================================================
 * The 8042 and the mouse behind its port 2.
 * ============================================================ */

#define	Q_MAX	512u

static struct {
	uint8_t		q[Q_MAX];	/* the bytes behind the output buffer */
	int		aux[Q_MAX];	/* whose each is */
	unsigned int	head, n;
	uint8_t		cfg;		/* the configuration byte */
	int		aux_on;		/* port 2 enabled */
	uint8_t		data_for;	/* what the next write of 0x60 is */
} kbc;

static struct {
	int		answers;	/* 0: a mouse that answers nothing */
	int		rate_next;	/* the next byte is a sample rate */
	uint8_t		rates[3];	/* the last three sample rates */
	int		wheel;		/* the knock was made */
} mouse;

static long	model_ms;		/* the clock */

static void
kbc_push(uint8_t b, int aux)
{
	if (kbc.n < Q_MAX) {
		unsigned int i = (kbc.head + kbc.n) % Q_MAX;

		kbc.q[i] = b;
		kbc.aux[i] = aux;
		kbc.n++;
	}
}

static uint8_t
kbc_status(void)
{
	uint8_t s = 0;

	if (kbc.n != 0) {
		s |= 0x01;			/* OBF */
		if (kbc.aux[kbc.head])
			s |= 0x20;		/* AUX */
	}
	return s;	/* IBF never: a command is taken at once */
}

static uint8_t
kbc_data(void)
{
	uint8_t b;

	if (kbc.n == 0)
		return 0;
	b = kbc.q[kbc.head];
	kbc.head = (kbc.head + 1) % Q_MAX;
	kbc.n--;
	return b;
}

static void
mouse_command(uint8_t c)
{
	if (!mouse.answers)
		return;
	kbc_push(0xFA, 1);			/* ACK */
	if (mouse.rate_next) {
		mouse.rate_next = 0;
		mouse.rates[0] = mouse.rates[1];
		mouse.rates[1] = mouse.rates[2];
		mouse.rates[2] = c;
		if (mouse.rates[0] == 200 && mouse.rates[1] == 100 &&
		    mouse.rates[2] == 80)
			mouse.wheel = 1;
		return;
	}
	if (c == 0xF3)				/* SET_SAMPLE: a rate follows */
		mouse.rate_next = 1;
	else if (c == 0xF2)			/* GET_DEV_ID */
		kbc_push(mouse.wheel ? 0x03 : 0x00, 1);
}

kern_return_t
device_io_port_read(mach_port_t master_port, natural_t port, natural_t size,
		    natural_t *data)
{
	(void)master_port;
	(void)size;
	*data = port == PS2_STATUS ? kbc_status() : kbc_data();
	return KERN_SUCCESS;
}

kern_return_t
device_io_port_write(mach_port_t master_port, natural_t port, natural_t size,
		     natural_t data)
{
	(void)master_port;
	(void)size;
	if (port == PS2_CMD) {
		switch (data) {
		case 0xA8: kbc.aux_on = 1; break;
		case 0xA7: kbc.aux_on = 0; break;
		case 0x20: kbc_push(kbc.cfg, 0); break;
		case 0x60: case 0xD4: kbc.data_for = (uint8_t)data; break;
		default: break;
		}
	} else if (port == PS2_DATA) {
		if (kbc.data_for == 0x60)
			kbc.cfg = (uint8_t)data;
		else if (kbc.data_for == 0xD4)
			mouse_command((uint8_t)data);
		kbc.data_for = 0;
	}
	return KERN_SUCCESS;
}

kern_return_t
device_io_port_claim(mach_port_t master_port, natural_t port, natural_t count,
		     natural_t *console_released, natural_t *klog_from)
{
	(void)master_port; (void)port; (void)count;
	*console_released = 0;
	*klog_from = 0;
	return KERN_SUCCESS;
}

kern_return_t
device_io_port_unclaim(mach_port_t master_port, natural_t port)
{
	(void)master_port; (void)port;
	return KERN_SUCCESS;
}

int
getclock(int clock, struct timespec *ts)
{
	(void)clock;
	ts->tv_sec = model_ms / 1000;
	ts->tv_nsec = (model_ms % 1000) * 1000000;
	return 0;
}

/* ============================================================
 * char_server's core and Mach, as the module sees them.
 * ============================================================ */

static int	irq12;			/* IRQ 12 registered */
static int	holders;		/* the module's claims of the 8042 */

mach_port_t char_core_device_port(void) { return 1; }

int
char_core_irq_register(uint32_t irq, void (*handler)(void *), void *arg)
{
	(void)handler; (void)arg;
	if (irq == MOUSE_IRQ)
		irq12 = 1;
	return 0;
}

int
char_core_irq_unregister(uint32_t irq)
{
	if (irq == MOUSE_IRQ)
		irq12 = 0;
	return 0;
}

kern_return_t
char_core_io_claim(unsigned int port, unsigned int count, int *stood_back)
{
	(void)port; (void)count;
	*stood_back = 0;
	holders++;
	return KERN_SUCCESS;
}

void
char_core_io_unclaim(unsigned int port, unsigned int count)
{
	(void)port; (void)count;
	holders--;
}

#define	EV_MAX	512u

static char_mouse_event_t	ev[EV_MAX];
static unsigned int		ev_n;

mach_port_t mach_task_self(void) { return 1; }

kern_return_t
mach_port_deallocate(mach_port_t task, mach_port_t name)
{
	(void)task; (void)name;
	return KERN_SUCCESS;
}

mach_msg_return_t
mach_msg(mach_msg_header_t *msg, mach_msg_option_t option,
	 mach_msg_size_t send_size, mach_msg_size_t rcv_size,
	 mach_port_t rcv_name, mach_msg_timeout_t timeout, mach_port_t notify)
{
	(void)option; (void)send_size; (void)rcv_size; (void)rcv_name;
	(void)timeout; (void)notify;
	if (msg->msgh_id == CHAR_MOUSE_EVENT_MSGH_ID && ev_n < EV_MAX)
		ev[ev_n++] = ((char_mouse_event_msg_t *)msg)->event;
	return MACH_MSG_SUCCESS;
}

void mach_print(const char *s) { (void)s; }

/* ============================================================
 * The cases.
 * ============================================================ */

static unsigned int	cases, wrong;

static void
said(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void
said(int ok, const char *fmt, ...)
{
	va_list	ap;

	cases++;
	if (ok)
		return;
	wrong++;
	printf("ps2_mouse_model: ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf(" -- WRONG (#1042)\n");
}

/* A mouse attached afresh, its knock answered, a subscriber. */
static struct ps2_mouse_priv *
fresh(int answers)
{
	struct ps2_mouse_priv *p;

	memset(&kbc, 0, sizeof(kbc));
	memset(&mouse, 0, sizeof(mouse));
	memset(&ps2_mouse_singleton, 0, sizeof(ps2_mouse_singleton));
	kbc.cfg = 0x65;		/* IRQ 1, system, port 2's clock off, translation */
	mouse.answers = answers;
	irq12 = 0;
	holders = 0;
	ev_n = 0;
	model_ms = 1000;
	p = ps2_mouse_probe(NULL);
	return p;
}

/* The bytes of a packet of motion (dx, dy), dy counting down as the
 * module's events do. */
static unsigned int
packet(uint8_t *b, int dx, int dy)
{
	int y = -dy;

	b[0] = (uint8_t)(0x08 | (dx < 0 ? 0x10 : 0) | (y < 0 ? 0x20 : 0));
	b[1] = (uint8_t)(dx & 0xFF);
	b[2] = (uint8_t)(y & 0xFF);
	b[3] = 0;
	return 4;
}

/* Bytes into the controller, as the mouse sends them, the handler called
 * the way IRQ 12 calls it until the buffer is empty. */
static void
feed(struct ps2_mouse_priv *p, const uint8_t *b, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		kbc_push(b[i], 1);
	while (kbc.n != 0)
		ps2_mouse_irq_handler(p);
}

static int
event_is(unsigned int i, int dx, int dy)
{
	return i < ev_n && ev[i].dx == dx && ev[i].dy == dy &&
	       ev[i].wheel == 0 && ev[i].buttons == 0;
}

/* [1], [2]: a byte lost at place `hole' of packet 3 of 12. */
static void
case_lost_byte(int dx, int dy, int hole, int pause)
{
	struct ps2_mouse_priv *p = fresh(1);
	uint8_t b[4];
	unsigned int i, k, first_after, bad = 0, good = 0;
	int ok_after;

	if (ps2_mouse_attach(p) != 0) {
		said(0, "[%d] a mouse that answers did not attach", pause ? 1 : 2);
		return;
	}
	(void)ps2_mouse_subscribe(p, 77);
	for (i = 0; i < 12; i++) {
		packet(b, dx, dy);
		for (k = 0; k < 4; k++)
			if (!(i == 3 && (int)k == hole))
				feed(p, &b[k], 1);
		model_ms += 10;			/* 100 packets a second */
		if (i == 5 && pause)
			model_ms += 3000;	/* the mouse at rest, past PS2_STALE_MS */
	}
	/* The packets read as sent: 3 before the hole, and after it. */
	for (i = 0; i < ev_n; i++) {
		if (event_is(i, dx, dy))
			good++;
		else
			bad++;
	}
	if (pause) {
		/* After the pause, packets 6 to 11: the last six events. */
		first_after = ev_n >= 6 ? ev_n - 6 : 0;
		ok_after = ev_n >= 6;
		for (i = first_after; i < ev_n && ok_after; i++)
			ok_after = event_is(i, dx, dy);
		said(ok_after, "[1] (%d, %d), byte %d of a packet lost, then a "
		     "pause: %u events, %u as sent, %u otherwise, and the six "
		     "after the pause %s", dx, dy, hole, ev_n, good, bad,
		     /* not judged here (#839) */
		     ok_after ? "as sent" : "NOT as sent");
	} else {
		/* At most one otherwise, every one after it as sent, and
		 * no more than the hole's packet and one beside it lost. */
		unsigned int last_bad = 0;

		for (i = 0; i < ev_n; i++)
			if (!event_is(i, dx, dy))
				last_bad = i + 1;
		ok_after = bad <= 1 && good >= 10;
		said(ok_after, "[2] (%d, %d), byte %d of a packet lost, no "
		     "pause: %u events, %u as sent, %u otherwise (the last at "
		     "%u)", dx, dy, hole, ev_n, good, bad, last_bad);
	}
}

/* [3]: a motion read as itself. */
static void
case_motion(int dx, int dy)
{
	struct ps2_mouse_priv *p = fresh(1);
	uint8_t b[4];

	if (ps2_mouse_attach(p) != 0) {
		said(0, "[3] a mouse that answers did not attach");
		return;
	}
	(void)ps2_mouse_subscribe(p, 77);
	feed(p, b, packet(b, dx, dy));
	said(ev_n == 1 && ev[0].dx == dx && ev[0].dy == dy,
	     "[3] a motion of (%d, %d): %s (%d, %d)", dx, dy,
	     ev_n == 1 ? "read as" : "no event, or more than one, the first",
	     ev_n ? ev[0].dx : 0, ev_n ? ev[0].dy : 0);
}

/* [4]: a mouse that answers nothing, and a detach. */
static void
case_ports(void)
{
	struct ps2_mouse_priv *p = fresh(0);
	int rc = ps2_mouse_attach(p);

	said(rc != 0 && !kbc.aux_on && !(kbc.cfg & 0x02) && (kbc.cfg & 0x20) &&
	     !irq12 && holders == 0,
	     "[4] a mouse that answers nothing: the attach answered %d, port 2 "
	     "%s, IRQ 12 %s in the configuration byte 0x%02x, %d claim%s held",
	     rc, kbc.aux_on ? "ON" : "off", (kbc.cfg & 0x02) ? "ON" : "off",
	     kbc.cfg, holders, holders == 1 ? "" : "s");

	p = fresh(1);
	rc = ps2_mouse_attach(p);
	ps2_mouse_detach(p);
	said(rc == 0 && !kbc.aux_on && !(kbc.cfg & 0x02) && !irq12 &&
	     holders == 0,
	     "[4] a detach after an attach that answered %d: port 2 %s, IRQ 12 "
	     "%s in the configuration byte 0x%02x, %d claim%s held", rc,
	     kbc.aux_on ? "ON" : "off", (kbc.cfg & 0x02) ? "ON" : "off",
	     kbc.cfg, holders, holders == 1 ? "" : "s");
}

/* [5]: byte `late' of packet 3 of 12 read 3 s after the one before it. */
static void
case_slow_byte(int dx, int dy, int late)
{
	struct ps2_mouse_priv *p = fresh(1);
	uint8_t b[4];
	unsigned int i, k, good = 0;

	if (ps2_mouse_attach(p) != 0) {
		said(0, "[5] a mouse that answers did not attach");
		return;
	}
	(void)ps2_mouse_subscribe(p, 77);
	for (i = 0; i < 12; i++) {
		packet(b, dx, dy);
		for (k = 0; k < 4; k++) {
			if (i == 3 && (int)k == late)
				model_ms += 3000;	/* the handlers held up */
			feed(p, &b[k], 1);
		}
		model_ms += 10;
	}
	for (i = 0; i < ev_n; i++)
		if (event_is(i, dx, dy))
			good++;
	said(ev_n == 12 && good == 12, "[5] (%d, %d), byte %d of a packet 3 s late: %u "
	     "events, %u as sent", dx, dy, late, ev_n, good);
}

int
main(int argc, char **argv)
{
	static const int moves[][2] = {
		{ 4, 8 }, { 4, -8 }, { -3, 5 }, { 1, 1 },
	};
	static const int big[][2] = {
		{ 200, 0 }, { -200, 0 }, { 0, 200 }, { 0, -200 },
		{ 255, -255 }, { -256, 255 }, { 127, -128 }, { -1, 1 },
	};
	unsigned int i;
	int hole;

	model_says = argc > 1 && strcmp(argv[1], "-v") == 0;
	for (i = 0; i < sizeof(moves) / sizeof(moves[0]); i++)
		for (hole = 0; hole < 4; hole++)
			case_lost_byte(moves[i][0], moves[i][1], hole, 1);
	/* Without a pause, only where no byte but a first one can pass. */
	for (hole = 0; hole < 4; hole++)
		case_lost_byte(4, 8, hole, 0);
	for (i = 0; i < sizeof(big) / sizeof(big[0]); i++)
		case_motion(big[i][0], big[i][1]);
	case_ports();
	for (hole = 1; hole < 4; hole++)
		case_slow_byte(4, 8, hole);
	printf("ps2_mouse_model: %u of %u cases as they should be%s\n",
	       cases - wrong, cases, wrong ? " -- WRONG (#1042)" : "");
	return wrong ? 1 : 0;
}
