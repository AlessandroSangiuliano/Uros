/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * char_server/modules/ps2_mouse.c — PS/2 mouse back-end (#215).
 *
 * Owns port 2 (auxiliary) of the 8042 PS/2 controller and IRQ 12.
 * Talks to the same 0x60/0x64 register pair as ps2.so (keyboard,
 * #206) — they coexist by demultiplexing on the AUX status bit
 * (KBD_STAT_AUX, 0x20): each IRQ handler only reads bytes that
 * belong to it.
 *
 * Activates the IntelliMouse 4-byte protocol via the standard
 * "magic knock" (set sample rate 200, 100, 80) and checks the
 * device ID with command 0xF2.  Falls back to 3-byte packets if
 * the host doesn't acknowledge the IntelliMouse extension —
 * preserves compatibility with the most stripped-down emulators.
 *
 * Fan-out: one inline Mach msg per packet to every subscriber,
 * same pattern as ps2.so.  Subscribers receive char_mouse_event_t
 * with state-on-every-packet semantics; button-press / release
 * edges are derived client-side by diffing against the previous
 * packet.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/timers.h>	/* #1042: getclock(), a partial packet's age */

#include <char/char_module_abi.h>
#include <char/char_types.h>

#include "device_master.h"	/* device_io_port_read/write (#1057) */

/* ============================================================
 * 8042 controller registers and commands (mirror ps2.c)
 * ============================================================ */

#define PS2_DATA	0x60
#define PS2_STATUS	0x64	/* read */
#define PS2_CMD		0x64	/* write */

#define PS2_STAT_OBF	0x01
#define PS2_STAT_IBF	0x02
#define PS2_STAT_AUX	0x20

#define PS2_CMD_READ_CFG	0x20
#define PS2_CMD_WRITE_CFG	0x60
#define PS2_CMD_ENABLE_AUX	0xA8
#define PS2_CMD_DISABLE_AUX	0xA7	/* #1042: port 2 off again */
#define PS2_CMD_WRITE_AUX	0xD4	/* next data byte → port 2 (mouse) */

/* Mouse-side commands (sent via WRITE_AUX prefix). */
#define MOUSE_CMD_SET_SAMPLE	0xF3
#define MOUSE_CMD_ENABLE_REPORT	0xF4
#define MOUSE_CMD_GET_DEV_ID	0xF2
#define MOUSE_CMD_SET_DEFAULTS	0xF6
#define MOUSE_ACK		0xFA

#define MOUSE_IRQ		12u

/*
 * #1042: a packet's first byte -- bit 3 set, both overflow bits clear.
 * Bit 3 alone is not enough: qemu's `mouse_move 4 8' is 28 04 F8 00, and
 * its dy byte, 0xF8, has bit 3 set too.  FreeBSD's sys/sys/mouse.h has
 * the same pair, MOUSE_PS2_SYNCMASK and MOUSE_PS2_SYNC.
 */
#define PS2_SYNC_MASK		0xC8
#define PS2_SYNC		0x08

/*
 * #1042: how long the rest of a packet may be waited for.  Linux's psmouse
 * waits HZ/2 before "throwing N bytes away", from an interrupt handler.
 * Here the handler is a message on char_server's one dispatch thread,
 * behind every other device's: under TCG on 01/12 the read of the bytes
 * after a packet's first took 0 ms in the median and 6 at most, in 300,
 * and one fourth byte came more than 500 ms after the other three and was
 * thrown away with them.  A mouse at rest for 2 s still ends a misread.
 */
#define PS2_STALE_MS		2000u

/* ============================================================
 * Reaching the controller (#1057).
 *
 * Through the kernel, as ps2.c does and uart.so has since #599: an
 * `in' of the module's own is a general protection on x86-64, where
 * ring 3 has no I/O privilege, and it ended char_server.  A refusal is
 * said once, and read as ps2.c reads one: a status with nothing waiting,
 * 0x00 -- 0xFF said a byte was waiting, and after ps2.so gave the ports
 * back this handler made packets of 0xFF -- and data of 0xFF.
 * ============================================================ */

static unsigned int	mouse_rpc_refusals;

static void
mouse_rpc_refused(const char *what, uint16_t port, kern_return_t kr)
{
	if (mouse_rpc_refusals++ == 0)
		printf("ps2_mouse: %s of 0x%x refused by the kernel (kr=%d) -- "
		       "the 8042 reads as absent from here on (#1057)\n",
		       what, (unsigned)port, (int)kr);
}

static uint8_t
mouse_in(uint16_t port)
{
	natural_t	v = 0xFFu;
	kern_return_t	kr;

	kr = device_io_port_read(char_core_device_port(), (natural_t)port,
				 1, &v);
	if (kr != KERN_SUCCESS) {
		mouse_rpc_refused("read", port, kr);
		return port == PS2_STATUS ? 0x00u : 0xFFu;
	}
	return (uint8_t)v;
}

static void
mouse_out(uint16_t port, uint8_t v)
{
	kern_return_t	kr;

	kr = device_io_port_write(char_core_device_port(), (natural_t)port,
				  1, (natural_t)v);
	if (kr != KERN_SUCCESS)
		mouse_rpc_refused("write", port, kr);
}

/* ============================================================
 * Controller helpers — bounded waits and ack handling.
 * ============================================================ */

static int
wait_input_empty(void)
{
	unsigned int spins;
	for (spins = 0; spins < 100000u; spins++)
		if ((mouse_in(PS2_STATUS) & PS2_STAT_IBF) == 0)
			return 0;
	return -1;
}

static int
wait_output_full(void)
{
	unsigned int spins;
	for (spins = 0; spins < 100000u; spins++)
		if (mouse_in(PS2_STATUS) & PS2_STAT_OBF)
			return 0;
	return -1;
}

static int
ctrl_send_cmd(uint8_t cmd)
{
	if (wait_input_empty() < 0)
		return -1;
	mouse_out(PS2_CMD, cmd);
	return 0;
}

static int
ctrl_send_data(uint8_t data)
{
	if (wait_input_empty() < 0)
		return -1;
	mouse_out(PS2_DATA, data);
	return 0;
}

/* Send one byte to the mouse (port 2) and consume its ACK. */
static int
mouse_write_byte(uint8_t b)
{
	uint8_t resp;
	if (ctrl_send_cmd(PS2_CMD_WRITE_AUX) < 0)
		return -1;
	if (ctrl_send_data(b) < 0)
		return -1;
	if (wait_output_full() < 0)
		return -1;
	resp = mouse_in(PS2_DATA);
	return (resp == MOUSE_ACK) ? 0 : -1;
}

/* Send a mouse command + arg, returning -1 on any ACK failure. */
static int
mouse_set_sample_rate(uint8_t rate)
{
	if (mouse_write_byte(MOUSE_CMD_SET_SAMPLE) < 0)
		return -1;
	return mouse_write_byte(rate);
}

/* ============================================================
 * Per-instance state.  Single mouse instance for legacy PS/2.
 * ============================================================ */

#define MOUSE_MAX_SUBSCRIBERS	8

struct ps2_mouse_priv {
	int		attached;
	int		intellimouse;	/* 1 = 4-byte packets, 0 = 3-byte */
	unsigned int	packet_size;	/* 3 or 4 */
	uint8_t		buf[4];
	unsigned int	buf_n;		/* bytes accumulated in `buf` */
	unsigned int	resyncs;	/* #1042: bytes dropped to realign */
	unsigned int	stale;		/* #1042: partial packets dropped */
	uint32_t	last_ms;	/* #1042: when the last byte was read */
	int		last_clocked;	/* #1042: and whether the clock said */
	mach_port_t	subscribers[MOUSE_MAX_SUBSCRIBERS];
	unsigned int	n_subscribers;
};

static struct ps2_mouse_priv ps2_mouse_singleton;

/* ============================================================
 * Event fan-out — one inline Mach msg per subscriber per packet.
 *
 * msgh_id 4300 sits outside the existing ranges (gpu 4000,
 * char_server RPCs 4100, ps2 keyboard 4200, IRQ notifications
 * >= 3000) so subscribers can route by id alone.  The id and the
 * layout are char_module_abi.h's, where a subscriber reads them
 * (#1057).
 * ============================================================ */

static void
ps2_mouse_fanout(struct ps2_mouse_priv *p, const char_mouse_event_t *ev)
{
	char_mouse_event_msg_t msg;
	unsigned int i;
	mach_msg_return_t mr;

	memset(&msg, 0, sizeof(msg));
	msg.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	msg.head.msgh_size = sizeof(msg);
	msg.head.msgh_id   = CHAR_MOUSE_EVENT_MSGH_ID;
	msg.event = *ev;

	for (i = 0; i < p->n_subscribers; i++) {
		if (p->subscribers[i] == MACH_PORT_NULL)
			continue;
		msg.head.msgh_remote_port = p->subscribers[i];
		mr = mach_msg(&msg.head,
			      MACH_SEND_MSG | MACH_SEND_TIMEOUT,
			      sizeof(msg), 0,
			      MACH_PORT_NULL, 0, MACH_PORT_NULL);
		if (mr != MACH_MSG_SUCCESS && mr != MACH_SEND_TIMED_OUT) {
			(void)mach_port_deallocate(mach_task_self(),
						   p->subscribers[i]);
			p->subscribers[i] = MACH_PORT_NULL;
		}
	}
}

/* ============================================================
 * Packet decoding.
 *
 * Byte 0:  Y_OVF | X_OVF | Y_SIGN | X_SIGN | 1 | MIDDLE | RIGHT | LEFT
 * Byte 1:  X delta, its low 8 bits; the 9th, the sign, is byte 0's X_SIGN
 * Byte 2:  Y delta, its low 8 bits; the 9th, the sign, is byte 0's Y_SIGN
 * Byte 3:  Z delta (IntelliMouse only — 8-bit signed wheel)
 * ============================================================ */

/*
 * #1042: a motion of 9 bits, -256 to 255.  It was read as the low byte's
 * int8_t, the sign in byte 0 ignored as "redundant": +200 is 0xC8 with the
 * sign clear, and read -56.  qemu clamps to +-127 (ps2_mouse_send_packet()),
 * so only a fast hand on hardware ever showed it.
 */
static int32_t
motion(uint8_t low, int negative)
{
	return (int32_t)low - (negative ? 256 : 0);
}

static void
ps2_mouse_handle_packet(struct ps2_mouse_priv *p)
{
	char_mouse_event_t ev;
	uint8_t b0 = p->buf[0];

	/* #1042: b0 can start a packet, or the handler would not have
	 * collected the bytes behind it. */
	memset(&ev, 0, sizeof(ev));
	ev.dx = motion(p->buf[1], b0 & 0x10);
	ev.dy = motion(p->buf[2], b0 & 0x20);
	/* PS/2 reports +Y = up; flip to match screen convention. */
	ev.dy = -ev.dy;

	if (b0 & 0x01) ev.buttons |= CHAR_MOUSE_BTN_LEFT;
	if (b0 & 0x02) ev.buttons |= CHAR_MOUSE_BTN_RIGHT;
	if (b0 & 0x04) ev.buttons |= CHAR_MOUSE_BTN_MIDDLE;

	if (p->intellimouse) {
		/* Sign-extend the lower 4 bits — Logitech and Microsoft
		 * IntelliMouse Explorer pack button 4/5 in the upper
		 * nibble of byte 3, but standard IntelliMouse leaves
		 * those zero.  Use the 4-bit signed form to be robust. */
		int8_t z = (int8_t)(p->buf[3] & 0x0F);
		if (z & 0x08) z |= (int8_t)0xF0;
		ev.wheel = (int32_t)z;
	}

#ifdef PS2_MOUSE_DEBUG_TRACE
	printf("ps2_mouse: dx=%+d dy=%+d btn=0x%x wheel=%+d\n",
	       (int)ev.dx, (int)ev.dy, (unsigned)ev.buttons, (int)ev.wheel);
#endif

	ps2_mouse_fanout(p, &ev);
}

/*
 * #1042: milliseconds by the clock, kept in 32 bits that wrap, which a
 * difference of two of them survives; -1 when the clock is refused.  A long
 * of seconds times 1000 would overflow on i386 once the clock counts past
 * 24 days.
 */
static int
mouse_ms(uint32_t *ms)
{
	struct timespec t;

	if (getclock(TIMEOFDAY, &t) != 0)
		return -1;
	*ms = (uint32_t)t.tv_sec * 1000u + (uint32_t)(t.tv_nsec / 1000000);
	return 0;
}

/* ============================================================
 * IRQ handler — drains AUX bytes from the 8042 OBF queue.
 *
 * IRQ 12 only fires when port 2 has data, but the FIFO is shared
 * with the keyboard side: it is theoretically possible to see a
 * KBD byte here if a keystroke landed simultaneously.  Demux on
 * the STAT_AUX bit, leave KBD bytes alone so ps2.so's IRQ 1
 * handler can pick them up on its own pass.
 * ============================================================ */

static void
ps2_mouse_irq_handler(void *arg)
{
	struct ps2_mouse_priv *p = arg;
	unsigned int budget;

	for (budget = 0; budget < 32u; budget++) {
		uint8_t status = mouse_in(PS2_STATUS);
		uint8_t b;
		uint32_t now = 0;
		int clocked;

		if ((status & PS2_STAT_OBF) == 0)
			break;
		if ((status & PS2_STAT_AUX) == 0)
			break;	/* leave KBD byte for ps2.so */

		b = mouse_in(PS2_DATA);
#ifdef PS2_MOUSE_DEBUG_TRACE
		printf("ps2_mouse: rx 0x%02x\n", (unsigned)b);
#endif

		/*
		 * #1042: a packet left partial for PS2_STALE_MS is dropped,
		 * as Linux's psmouse drops one.  The bytes of a packet come
		 * together, and a reader that lost one and took a later
		 * packet's for the rest leaves a packet partial at the
		 * mouse's next pause, so the first byte after the pause
		 * starts a packet again.  The first byte's test below cannot
		 * do it alone: a dy of +8 is 0x08, which passes it.
		 *
		 * And only when the byte that comes after the wait can start
		 * a packet itself.  A byte that cannot was only slow, and
		 * completes the packet waiting for it: under TCG on 01/12 a
		 * fourth byte, a wheel of 0x00, came 2 s after the other
		 * three, char_server's handlers held up, and the three were
		 * thrown away and then the fourth.  A slow byte that could
		 * start a packet -- a dy of +8 again -- still costs one.
		 */
		clocked = mouse_ms(&now) == 0;
		if (p->buf_n > 0 && clocked && p->last_clocked &&
		    (uint32_t)(now - p->last_ms) > PS2_STALE_MS &&
		    (b & PS2_SYNC_MASK) == PS2_SYNC) {
			if (p->stale++ == 0)
				printf("ps2_mouse: a packet's first %u bytes "
				       "waited past %u ms for the rest; dropped "
				       "(#1042)\n", p->buf_n, PS2_STALE_MS);
			p->buf_n = 0;
		}
		p->last_ms = now;
		p->last_clocked = clocked;

		/*
		 * #1042: a packet starts on a byte that can be its first.
		 * Any other byte where a packet should start belongs to a
		 * packet whose start was lost, and is dropped alone, so the
		 * next first byte starts the next packet; dropping the four
		 * bytes collected kept every later packet a byte late.
		 */
		if (p->buf_n == 0 && (b & PS2_SYNC_MASK) != PS2_SYNC) {
			if (p->resyncs++ == 0)
				printf("ps2_mouse: 0x%02x cannot start a packet; "
				       "dropped, and the bytes after it until "
				       "one can (#1042)\n", (unsigned)b);
			continue;
		}
		if (p->buf_n < p->packet_size)
			p->buf[p->buf_n++] = b;

		if (p->buf_n >= p->packet_size) {
			ps2_mouse_handle_packet(p);
			p->buf_n = 0;
		}
	}
}

/* ============================================================
 * Probe + attach.
 * ============================================================ */

static void *
ps2_mouse_probe(const struct hal_device_info *dev)
{
	(void)dev;
	if (ps2_mouse_singleton.attached)
		return NULL;
	/* No reliable detection without poking the controller; defer
	 * the real "does this 8042 have a mouse?" check to attach,
	 * which can return -1 if the device IDs come back wrong. */
	return &ps2_mouse_singleton;
}

static int
mouse_try_intellimouse_knock(void)
{
	uint8_t id;

	/* Sample-rate sequence 200, 100, 80 — universally recognised
	 * by IntelliMouse-compatible firmware as the "switch to 4-byte
	 * mode" knock.  Each step ACKed individually. */
	if (mouse_set_sample_rate(200) < 0) return -1;
	if (mouse_set_sample_rate(100) < 0) return -1;
	if (mouse_set_sample_rate(80)  < 0) return -1;

	/* Ask the device for its ID.  0x03 = IntelliMouse (wheel),
	 * 0x04 = IntelliMouse Explorer (5-button + wheel),
	 * 0x00 = standard 2/3-button PS/2 mouse. */
	if (mouse_write_byte(MOUSE_CMD_GET_DEV_ID) < 0)
		return -1;
	if (wait_output_full() < 0)
		return -1;
	id = mouse_in(PS2_DATA);
	return (id == 0x03 || id == 0x04) ? 1 : 0;
}

/*
 * #1057: the 8042's two ports, claimed by this module as well, through the
 * core, which shares them with ps2.so.  Without a claim of its own the mouse
 * reached them only behind ps2.so's, while ps2.so was loaded and attached
 * first; and the kernel answers a task's second claim of a range as its
 * first, so the first module to let it go would have taken it from the
 * other.
 */
static kern_return_t
mouse_claim(void)
{
	int stood_back;
	kern_return_t kr;

	kr = char_core_io_claim(PS2_DATA, 1u, &stood_back);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = char_core_io_claim(PS2_STATUS, 1u, &stood_back);
	if (kr != KERN_SUCCESS)
		char_core_io_unclaim(PS2_DATA, 1u);
	return kr;
}

static void
mouse_unclaim(void)
{
	char_core_io_unclaim(PS2_STATUS, 1u);
	char_core_io_unclaim(PS2_DATA, 1u);
}

/*
 * #1042: port 2 off again, and IRQ 12 with it -- for an attach that fails
 * after mouse_attach_steps() has turned them on, and for a detach.  ps2.so
 * leaves the mouse's bytes in the controller's one output buffer for this
 * module to read; a port left on with nobody reading it would hold the
 * keyboard's bytes behind its own.  Done while the ports are still claimed.
 */
static void
mouse_port_off(void)
{
	uint8_t cfg;

	(void)ctrl_send_cmd(PS2_CMD_DISABLE_AUX);
	if (ctrl_send_cmd(PS2_CMD_READ_CFG) < 0 || wait_output_full() < 0)
		return;
	cfg = mouse_in(PS2_DATA);
	cfg &= ~0x02;	/* IRQ 12 off */
	cfg |=  0x20;	/* port 2's clock off */
	if (ctrl_send_cmd(PS2_CMD_WRITE_CFG) == 0)
		(void)ctrl_send_data(cfg);
}

static int mouse_attach_steps(struct ps2_mouse_priv *p);

static int
ps2_mouse_attach(void *priv)
{
	struct ps2_mouse_priv *p = priv;
	kern_return_t kr;

	kr = mouse_claim();
	if (kr != KERN_SUCCESS) {
		printf("ps2_mouse: the 8042 (0x%x, 0x%x) refused (kr=%d); not "
		       "attaching (#1057)\n", PS2_DATA, PS2_STATUS, (int)kr);
		return -1;
	}
	/* core.c calls no detach for an attach that failed. */
	if (mouse_attach_steps(p) < 0) {
		mouse_port_off();
		mouse_unclaim();
		return -1;
	}
	return 0;
}

static int
mouse_attach_steps(struct ps2_mouse_priv *p)
{
	uint8_t cfg;
	int wheel;

	/* Enable auxiliary device on the controller. */
	if (ctrl_send_cmd(PS2_CMD_ENABLE_AUX) < 0) {
		printf("ps2_mouse: enable_aux command failed\n");
		return -1;
	}

	/* Read controller config, enable IRQ 12 (bit 1) + clear aux
	 * clock-disable (bit 5), write back. */
	if (ctrl_send_cmd(PS2_CMD_READ_CFG) < 0 || wait_output_full() < 0) {
		printf("ps2_mouse: read cfg failed\n");
		return -1;
	}
	cfg = mouse_in(PS2_DATA);
	cfg |=  0x02;	/* enable IRQ 12 */
	cfg &= ~0x20;	/* clear aux clock disable */
	if (ctrl_send_cmd(PS2_CMD_WRITE_CFG) < 0 ||
	    ctrl_send_data(cfg) < 0) {
		printf("ps2_mouse: write cfg failed\n");
		return -1;
	}

	/* Restore defaults on the mouse side before the magic knock —
	 * gets rid of any stale sample-rate / scaling from BIOS. */
	(void)mouse_write_byte(MOUSE_CMD_SET_DEFAULTS);

	/* Try IntelliMouse 4-byte mode.  Fall back to 3-byte on
	 * failure (e.g. emulators that respond to F2 with 0x00). */
	wheel = mouse_try_intellimouse_knock();
	if (wheel < 0) {
		printf("ps2_mouse: knock sequence failed, no mouse?\n");
		return -1;
	}
	p->intellimouse = wheel ? 1 : 0;
	p->packet_size  = wheel ? 4u : 3u;

	/* Final sample rate at a sane value (60 Hz default = reasonable
	 * compromise between latency and bus pressure). */
	(void)mouse_set_sample_rate(60);

	/* Enable data reporting. */
	if (mouse_write_byte(MOUSE_CMD_ENABLE_REPORT) < 0) {
		printf("ps2_mouse: enable report failed\n");
		return -1;
	}

	if (char_core_irq_register(MOUSE_IRQ, ps2_mouse_irq_handler, p) < 0) {
		printf("ps2_mouse: IRQ %u register failed\n", MOUSE_IRQ);
		return -1;
	}

	p->attached = 1;
	printf("ps2_mouse: mouse attached (IRQ %u, %s)\n",
	       MOUSE_IRQ,
	       p->intellimouse ? "IntelliMouse 4-byte + wheel"
				: "standard 3-byte");
	return 0;
}

static void
ps2_mouse_detach(void *priv)
{
	struct ps2_mouse_priv *p = priv;
	unsigned int i;

	/*
	 * #1057: the claim is given back only by an instance that attached.
	 * core.c also calls this for one that was probed and never attached,
	 * which holds none, and giving one back there would end ps2.so's.
	 */
	if (p->attached) {
		mouse_port_off();	/* #1042 */
		mouse_unclaim();
	}
	(void)char_core_irq_unregister(MOUSE_IRQ);

	for (i = 0; i < p->n_subscribers; i++) {
		if (p->subscribers[i] != MACH_PORT_NULL)
			(void)mach_port_deallocate(mach_task_self(),
						   p->subscribers[i]);
	}
	p->n_subscribers = 0;
	p->attached = 0;
}

static int
ps2_mouse_subscribe(void *priv, mach_port_t notify_port)
{
	struct ps2_mouse_priv *p = priv;
	unsigned int i, slot = MOUSE_MAX_SUBSCRIBERS;

	/* #895: freed slots taken again and no port twice, as ps2.so's. */
	for (i = 0; i < p->n_subscribers; i++) {
		if (p->subscribers[i] == notify_port) {
			/* the same port again: the right it brought is one too many */
			(void)mach_port_deallocate(mach_task_self(), notify_port);
			return 0;
		}
		if (p->subscribers[i] == MACH_PORT_NULL &&
		    slot == MOUSE_MAX_SUBSCRIBERS)
			slot = i;
	}
	if (slot == MOUSE_MAX_SUBSCRIBERS) {
		if (p->n_subscribers >= MOUSE_MAX_SUBSCRIBERS)
			return -1;
		slot = p->n_subscribers++;
	}
	p->subscribers[slot] = notify_port;
	printf("ps2_mouse: subscriber added (port=0x%x, total=%u)\n",
	       (unsigned)notify_port, p->n_subscribers);
	return 0;
}

/* #895: char_server's core ends a subscription whose capability is gone. */
static int
ps2_mouse_unsubscribe(void *priv, mach_port_t notify_port)
{
	struct ps2_mouse_priv *p = priv;
	unsigned int i;

	for (i = 0; i < p->n_subscribers; i++) {
		if (p->subscribers[i] == notify_port) {
			(void)mach_port_deallocate(mach_task_self(), notify_port);
			p->subscribers[i] = MACH_PORT_NULL;
			return 0;
		}
	}
	return -1;
}

/* ============================================================
 * Module ops
 * ============================================================ */

const char_module_ops_t ps2_mouse_module_ops = {
	.name            = "ps2_mouse",
	.abi_version     = CHAR_MODULE_ABI_VERSION,
	.priority        = 0,
	.device_class    = CHAR_CLASS_MOUSE,
	.probe           = ps2_mouse_probe,
	.attach          = ps2_mouse_attach,
	.detach          = ps2_mouse_detach,
	.kbd_subscribe   = NULL,
	.tty_read        = NULL,
	.tty_write       = NULL,
	.tty_set_attr    = NULL,
	.tty_subscribe   = NULL,
	.mouse_subscribe = ps2_mouse_subscribe,
	.kbd_unsubscribe = NULL,
	.tty_unsubscribe = NULL,
	.mouse_unsubscribe = ps2_mouse_unsubscribe,
};
