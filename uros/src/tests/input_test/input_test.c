/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What the 8042's two modules deliver, counted (#1057, #1042).
 *
 * input_test subscribes to char_server's keyboard and mouse -- ps2.so's
 * and ps2_mouse.so's -- on one port of its own, and counts what comes:
 * the presses and releases of the key `a', every other key, and the
 * mouse's events with the motion they add up to.  The Esc key ends it --
 * or, with no keyboard attached, five seconds of quiet after the first
 * event -- and its last line says the counts.  A device that is not there
 * is said on the line that says it has subscribed, and not asked.
 *
 * ── Who judges ──
 *
 * Not this program.  What was typed and how far the mouse was moved is
 * known to whoever did it: scripts/ps2-input-x86_64.py, through qemu's
 * monitor.  The one thing both halves must agree on is the motion of
 * one move, and it lives in one place: this program's arguments, from
 * its line in bootstrap.conf, which the line saying it has subscribed
 * repeats and the script reads before it moves anything.
 *
 * What this program can say alone, it says: an event whose motion is
 * not a whole number of moves.  qemu adds up the moves the guest has
 * not taken yet into one packet (hw/input/ps2.c, mouse_dx +=), so an
 * event may carry two or three, but never part of one, and never
 * against them -- unless a byte of a packet went somewhere else (#1042).
 *
 * ⚠️ An event dropped on the way is not seen here.  The modules send
 * with a timeout of 0, and an event that finds this port's queue full is
 * gone; the queue is raised to MACH_PORT_QLIMIT_MAX for that reason, and
 * the script paces what it sends.
 *
 * ── A subscription outlives no revocation (#895) ──
 *
 * The key `r' revokes the keyboard's capability, `m' the mouse's and `t' the
 * tty's -- uart.so's, whose wake-ups a byte on the serial line brings: the
 * capability each subscription was granted on, which cap_server revokes at
 * its owner's asking.  None of the three keys is counted.  The other planes
 * stay subscribed, and are what says this program was listening: everything
 * sent to them after the revocation must come, and nothing sent to the
 * revoked one.
 * What char_server had sent before the revocation took effect is drained
 * once the revocation has answered and DRAIN_WAIT_MS have passed, and counted
 * with what came before it.  After a revocation the silence that ends the
 * count is QUIET_REVOKED_MS, longer than the script's second round takes, so
 * a keyboard that can send no Esc does not end it early.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/port.h>
#include <mach/thread_switch.h>

#include <stdio.h>
#include <string.h>

#include <servers/netname.h>
#include <servers/netname_defs.h>

#include <mach/cap_types.h>
#include "libcap.h"

#include "char_server.h"		/* MIG: char_* client stubs */
#include <char/char_types.h>
#include <char/char_module_abi.h>	/* the two fan-out messages */

extern mach_port_t	name_server_port;

/* Scancode set 1, as ps2.so hands it on: without the release bit. */
#define	SC_ESC		0x01u
#define	SC_A		0x1Eu
#define	SC_R		0x13u		/* revokes the keyboard's capability */
#define	SC_M		0x32u		/* revokes the mouse's capability */
#define	SC_T		0x14u		/* revokes the tty's capability */

/* #895: after a revocation, the wait before the drain and the silence. */
#define	DRAIN_WAIT_MS	200u
#define	QUIET_REVOKED_MS 10000u

/*
 * How long a silence ends the count: before the first event, and after one
 * when there is no keyboard to send Esc with (#1057's widen takes it away).
 */
#define	QUIET_MS	30000u
#define	QUIET_AFTER_MS	5000u

/* Off-line events said one by one, the first of them. */
#define	OFF_SAID	8u

/*
 * A decimal argument, or `dflt' when it is not one.  No atoi(): sa_mach's
 * <stdlib.h> declares it and no library this links defines it.
 */
static int
number(const char *s, int dflt)
{
	int	v = 0, neg = 0;

	if (s == NULL || *s == '\0')
		return dflt;
	if (*s == '-') {
		neg = 1;
		s++;
	}
	if (*s == '\0')
		return dflt;
	for (; *s != '\0'; s++) {
		if (*s < '0' || *s > '9' || v > 100000)
			return dflt;
		v = v * 10 + (*s - '0');
	}
	return neg ? -v : v;
}

static mach_port_t
wait_for_service(const char *name)
{
	mach_port_t	port = MACH_PORT_NULL;
	unsigned int	tries;

	for (tries = 0; tries < 200u; tries++) {
		if (netname_look_up(name_server_port, "", (char *)name,
				    &port) == KERN_SUCCESS)
			return port;
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 50);
	}
	return MACH_PORT_NULL;
}

/*
 * The ids of the first keyboard and the first mouse char_server attached, and
 * of uart.so's tty (#895): 1, 2 and 4 in what it answers.
 */
static int
find_devices(mach_port_t char_port, chr_u32_t *kbd, chr_u32_t *mouse,
	     chr_u32_t *tty)
{
	struct char_device_info	*list;
	vm_offset_t		devices = 0;
	mach_msg_type_number_t	devices_count = 0;
	chr_u32_t		n_devices = 0;
	kern_return_t		kr;
	unsigned int		i;
	int			found = 0;

	kr = char_query_devices(char_port, &devices, &devices_count,
				&n_devices);
	if (kr != KERN_SUCCESS) {
		printf("input_test: query_devices failed (kr=%d)\n", (int)kr);
		return -1;
	}
	list = (struct char_device_info *)devices;
	for (i = 0; i < (unsigned int)n_devices; i++) {
		if (!(found & 1) && list[i].class == CHAR_CLASS_KEYBOARD) {
			*kbd = (chr_u32_t)list[i].id;
			found |= 1;
		}
		if (!(found & 2) && list[i].class == CHAR_CLASS_MOUSE) {
			*mouse = (chr_u32_t)list[i].id;
			found |= 2;
		}
		if (!(found & 4) && list[i].class == CHAR_CLASS_TTY &&
		    strcmp(list[i].module_name, "uart") == 0) {
			*tty = (chr_u32_t)list[i].id;
			found |= 4;
		}
	}
	(void)vm_deallocate(mach_task_self(), devices,
			    (vm_size_t)devices_count);
	return found;
}

/* A capability for one device, or a line that says why there is none. */
static int
capability(chr_u32_t dev, uint64_t op, const char *what,
	   struct uros_cap *tok)
{
	kern_return_t	kr;

	memset(tok, 0, sizeof(*tok));
	kr = cap_request(RESOURCE_SERIAL, (uint64_t)dev, op, 0, tok);
	if (kr != KERN_SUCCESS) {
		printf("input_test: WRONG -- cap_request(RESOURCE_SERIAL, "
		       "dev=%u, %s) refused (kr=%d)\n", (unsigned)dev, what,
		       (int)kr);
		return -1;
	}
	return 0;
}

/* One port to receive both planes on, its queue as long as it can be. */
static mach_port_t
event_port(void)
{
	mach_port_t		port = MACH_PORT_NULL;
	mach_port_limits_t	l;
	kern_return_t		kr;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&port);
	if (kr != KERN_SUCCESS) {
		printf("input_test: WRONG -- no port for the events "
		       "(kr=%d)\n", (int)kr);
		return MACH_PORT_NULL;
	}
	/* The subscribe stubs copy a send right of ours to each module. */
	kr = mach_port_insert_right(mach_task_self(), port, port,
				    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("input_test: WRONG -- no send right to hand on "
		       "(kr=%d)\n", (int)kr);
		(void)mach_port_destroy(mach_task_self(), port);
		return MACH_PORT_NULL;
	}
	l.mpl_qlimit = MACH_PORT_QLIMIT_MAX;
	kr = mach_port_set_attributes(mach_task_self(), port,
				      MACH_PORT_LIMITS_INFO,
				      (mach_port_info_t)&l,
				      MACH_PORT_LIMITS_INFO_COUNT);
	if (kr != KERN_SUCCESS)
		printf("input_test: the queue stays at its default length, "
		       "the limit of %u refused (kr=%d)\n",
		       (unsigned)MACH_PORT_QLIMIT_MAX, (int)kr);
	return port;
}

/* What came, counted. */
struct counts {
	unsigned int	a_pressed, a_released, other_keys;
	unsigned int	mouse_events, off_line, other_msgs;
	int		dx, dy, wheel;
	unsigned int	buttons;
	unsigned int	tty_wakeups;	/* #895 */
};

/*
 * Whether an event's motion is a whole number of moves of (mx, my): qemu
 * may give several moves in one packet, never part of one.
 */
static int
whole_moves(const char_mouse_event_t *ev, int mx, int my)
{
	int	k;

	if (mx <= 0 || ev->dx <= 0 || ev->dx % mx != 0)
		return 0;
	k = ev->dx / mx;
	return ev->dy == k * my && ev->wheel == 0 && ev->buttons == 0;
}

/* What an event arrives in, of either plane. */
union event_msg {
	mach_msg_header_t	head;
	char_kbd_event_msg_t	k;
	char_mouse_event_msg_t	m;
	char			room[512];
};

#define	EV_COUNTED	0
#define	EV_ESC		1		/* Esc pressed: the count ends */
#define	EV_REVOKE_KBD	2		/* `r' pressed (#895) */
#define	EV_REVOKE_MOUSE	3		/* `m' pressed (#895) */
#define	EV_REVOKE_TTY	4		/* `t' pressed (#895) */

/* One message into `c', or what it asks for; `r', `m', `t' counted nowhere. */
static int
count_event(const union event_msg *msg, struct counts *c, int mx, int my)
{
	if (msg->head.msgh_id == CHAR_KBD_EVENT_MSGH_ID) {
		const char_kbd_event_t *ev = &msg->k.event;

		if (ev->scancode == SC_R || ev->scancode == SC_M ||
		    ev->scancode == SC_T) {
			if (!ev->pressed)
				return EV_COUNTED;
			return ev->scancode == SC_R ? EV_REVOKE_KBD
			     : ev->scancode == SC_M ? EV_REVOKE_MOUSE
						    : EV_REVOKE_TTY;
		}
		if (ev->scancode == SC_ESC && ev->pressed)
			return EV_ESC;
		if (ev->scancode == SC_A && ev->pressed)
			c->a_pressed++;
		else if (ev->scancode == SC_A)
			c->a_released++;
		else
			c->other_keys++;
	} else if (msg->head.msgh_id == CHAR_MOUSE_EVENT_MSGH_ID) {
		const char_mouse_event_t *ev = &msg->m.event;

		c->mouse_events++;
		c->dx += ev->dx;
		c->dy += ev->dy;
		c->wheel += ev->wheel;
		c->buttons |= ev->buttons;
		if (!whole_moves(ev, mx, my) && c->off_line++ < OFF_SAID)
			printf("input_test: mouse event %u moved (%d, %d), "
			       "wheel %d, buttons 0x%x -- not a whole number "
			       "of moves of (%d, %d)\n", c->mouse_events,
			       (int)ev->dx, (int)ev->dy, (int)ev->wheel,
			       (unsigned)ev->buttons, mx, my);
	} else if (msg->head.msgh_id == CHAR_TTY_NOTIFY_ID) {
		c->tty_wakeups++;
	} else {
		c->other_msgs++;
	}
	return EV_COUNTED;
}

/*
 * #895: revoke the capability `tok' was granted, give char_server
 * DRAIN_WAIT_MS to finish what it had begun sending, and count into `c' what
 * is in the queue then: sent before the revocation reached char_server.
 */
static void
revoke_plane(const char *what, const struct uros_cap *tok, mach_port_t port,
	     struct counts *c, int mx, int my)
{
	union event_msg	msg;
	kern_return_t	kr;
	unsigned int	drained = 0;

	kr = cap_revoke(tok->cap_id);
	thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, DRAIN_WAIT_MS);
	while (mach_msg(&msg.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			sizeof(msg), port, 0, MACH_PORT_NULL) ==
	       MACH_MSG_SUCCESS) {
		(void)count_event(&msg, c, mx, my);
		drained++;
	}
	/* ⚠️ The script reads this line before its second round. */
	printf("input_test: revoked the %s's capability (kr=%d); %u events "
	       "that came before it drained (#895)\n", what, (int)kr,
	       drained);
}

int
main(int argc, char **argv)
{
	mach_port_t		char_port, port;
	struct uros_cap		ktok, mtok, ttok;
	chr_u32_t		kbd = 0, mouse = 0, tty = 0;
	kern_return_t		kr;
	struct counts		c, after, *now = &c;
	const char		*revoked = NULL;
	int			mx, my, found, ended = 0;
	unsigned int		events = 0, quiet;
	union event_msg		msg;

	printf("input_test: started (#1057)\n");
	mx = number(argc > 2 ? argv[1] : NULL, 4);
	my = number(argc > 2 ? argv[2] : NULL, 8);

	if (name_server_port == MACH_PORT_NULL) {
		printf("input_test: WRONG -- no name server port, so "
		       "char_server cannot be reached from here\n");
		return 1;
	}
	char_port = wait_for_service("char");
	if (char_port == MACH_PORT_NULL) {
		printf("input_test: WRONG -- \"char\" never appeared in the "
		       "name server\n");
		return 1;
	}
	if (wait_for_service("cap_server") == MACH_PORT_NULL) {
		printf("input_test: WRONG -- cap_server never appeared\n");
		return 1;
	}
	found = find_devices(char_port, &kbd, &mouse, &tty);
	if (found < 0) {
		printf("input_test: WRONG -- char_server gave no list of its "
		       "devices\n");
		return 1;
	}
	/* What is there is asked; what is not is said so on the next line. */
	if ((found & 3) == 0) {
		printf("input_test: WRONG -- char_server attached no keyboard "
		       "and no mouse\n");
		return 1;
	}
	if (((found & 1) &&
	     capability(kbd, CHAR_CAP_KBD_READ, "KBD_READ", &ktok) < 0) ||
	    ((found & 2) &&
	     capability(mouse, CHAR_CAP_MOUSE_READ, "MOUSE_READ", &mtok) < 0) ||
	    ((found & 4) &&
	     capability(tty, CHAR_CAP_TTY_RW, "TTY_RW", &ttok) < 0))
		return 1;
	port = event_port();
	if (port == MACH_PORT_NULL)
		return 1;

	kr = KERN_SUCCESS;
	if (found & 1)
		kr = char_kbd_subscribe(char_port, (const char *)&ktok,
					(mach_msg_type_number_t)sizeof(ktok),
					kbd, port);
	if (kr != KERN_SUCCESS) {
		printf("input_test: WRONG -- kbd_subscribe(dev=%u) refused "
		       "(kr=%d)\n", (unsigned)kbd, (int)kr);
		return 1;
	}
	if (found & 2)
		kr = char_mouse_subscribe(char_port, (const char *)&mtok,
					  (mach_msg_type_number_t)sizeof(mtok),
					  mouse, port);
	if (kr != KERN_SUCCESS) {
		printf("input_test: WRONG -- mouse_subscribe(dev=%u) refused "
		       "(kr=%d)\n", (unsigned)mouse, (int)kr);
		return 1;
	}
	if (found & 4)
		kr = char_tty_subscribe(char_port, (const char *)&ttok,
					(mach_msg_type_number_t)sizeof(ttok),
					tty, port);
	if (kr != KERN_SUCCESS) {
		printf("input_test: WRONG -- tty_subscribe(dev=%u) refused "
		       "(kr=%d)\n", (unsigned)tty, (int)kr);
		return 1;
	}
	/* The modules hold their own copies now. */
	(void)mach_port_deallocate(mach_task_self(), port);

	/* ⚠️ The script reads the devices and the move from this line. */
	if ((found & 3) == 3)
		printf("input_test: subscribed to the keyboard (device %u) and "
		       "the mouse (device %u); one move is (%d, %d) (#1057)\n",
		       (unsigned)kbd, (unsigned)mouse, mx, my);
	else if ((found & 3) == 1)
		printf("input_test: subscribed to the keyboard (device %u) and "
		       "the mouse (none); one move is (%d, %d) (#1057)\n",
		       (unsigned)kbd, mx, my);
	else
		printf("input_test: subscribed to the keyboard (none) and the "
		       "mouse (device %u); one move is (%d, %d) (#1057)\n",
		       (unsigned)mouse, mx, my);
	/* ⚠️ The script reads this line for --revoke tty (#895). */
	if (found & 4)
		printf("input_test: subscribed to the tty of uart.so (device %u) "
		       "as well (#895)\n", (unsigned)tty);

	memset(&c, 0, sizeof(c));
	memset(&after, 0, sizeof(after));
	while (!ended) {
		mach_msg_return_t	mr;

		quiet = revoked ? QUIET_REVOKED_MS
				: events ? QUIET_AFTER_MS : QUIET_MS;
		mr = mach_msg(&msg.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			      sizeof(msg), port, quiet, MACH_PORT_NULL);
		if (mr == MACH_RCV_TIMED_OUT) {
			if (events)
				printf("input_test: the input went quiet for "
				       "%u s\n", quiet / 1000u);
			else
				printf("input_test: nothing came for %u s\n",
				       quiet / 1000u);
			break;
		}
		events++;
		if (mr != MACH_MSG_SUCCESS) {
			printf("input_test: the receive failed (0x%x)\n",
			       (unsigned)mr);
			break;
		}
		switch (count_event(&msg, now, mx, my)) {
		case EV_ESC:
			ended = 1;
			break;
		case EV_REVOKE_KBD:
			if (revoked == NULL && (found & 1)) {
				revoke_plane("keyboard", &ktok, port, now, mx,
					     my);
				revoked = "keyboard";
				now = &after;
			}
			break;
		case EV_REVOKE_MOUSE:
			if (revoked == NULL && (found & 2)) {
				revoke_plane("mouse", &mtok, port, now, mx, my);
				revoked = "mouse";
				now = &after;
			}
			break;
		case EV_REVOKE_TTY:
			if (revoked == NULL && (found & 4)) {
				revoke_plane("tty", &ttok, port, now, mx, my);
				revoked = "tty";
				now = &after;
			}
			break;
		default:
			break;
		}
	}

	/* ⚠️ The script reads this line: keep its shape. */
	printf("input_test: a pressed %u and released %u, %u other key "
	       "events; the mouse %u events moving (%d, %d), wheel %d, "
	       "buttons 0x%x, %u of them not a whole number of moves; %u "
	       "other messages%s (#1057)\n",
	       c.a_pressed, c.a_released, c.other_keys, c.mouse_events, c.dx,
	       c.dy, c.wheel, c.buttons, c.off_line, c.other_msgs,
	       ended ? "" : "; no Esc came");
	/* #895: what came after the revocation, on every plane. */
	if (revoked != NULL)
		printf("input_test: after the %s's revocation, a pressed %u "
		       "and released %u, %u other key events; the mouse %u "
		       "events moving (%d, %d), %u of them not a whole number "
		       "of moves; the tty woke it %u times before and %u after "
		       "(#895)\n", revoked, after.a_pressed, after.a_released,
		       after.other_keys, after.mouse_events, after.dx,
		       after.dy, after.off_line, c.tty_wakeups,
		       after.tty_wakeups);
	return 0;
}
