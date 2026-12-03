/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * char_module_abi.h — Back-end module ABI for char_server.
 *
 * A back-end module is a userspace shared object loaded into the
 * char_server process via libdl from /mach_servers/modules/char/.
 * Each module exports `<basename>_module_ops` of type
 * `char_module_ops_t` — same convention block_device_server / hal_server
 * / gpu_server use.
 *
 * Bumping CHAR_MODULE_ABI_VERSION is a hard ABI break.  Adding new
 * function-pointer fields is done by appending to char_module_ops_t
 * and bumping the version; old modules with the smaller layout are
 * rejected by the loader.
 */

#ifndef _CHAR_CHAR_MODULE_ABI_H_
#define _CHAR_CHAR_MODULE_ABI_H_

#include <stdint.h>
#include <stddef.h>
#include <mach.h>
#include <mach/message.h>
#include <char/char_types.h>

#define CHAR_MODULE_ABI_VERSION		5u	/* a subscription can end (#895) */

/* ============================================================
 * Forward decls — module instance state is opaque to char_server
 * core; the module returns a void * from probe and core hands it
 * back unchanged to every other op.
 * ============================================================ */

struct hal_device_info;		/* hal_server.h, optional probe hint */

/* ============================================================
 * Core → module entry points.  Function-pointer fields the module
 * does not implement may be NULL; char_server core treats a NULL
 * op as "KERN_FAILURE for this resource class" — same fallback
 * convention as gpu_module_ops_t.
 * ============================================================ */

typedef struct char_module_ops {
	/* Identification ------------------------------------------------ */
	const char	*name;		/* "ps2", "uart", ... */
	uint32_t	abi_version;	/* must == CHAR_MODULE_ABI_VERSION */
	uint32_t	priority;	/* higher = tried first */
	uint32_t	device_class;	/* CHAR_CLASS_* — affects cap_check */

	/* Probe — HAL hint may be NULL when the module claims a fixed
	 * legacy resource (ps2 unconditionally, uart by scratch-register
	 * test).  Return non-NULL on claim, NULL on skip. */
	void *		(*probe)(const struct hal_device_info *dev);

	/* Lifecycle ----------------------------------------------------- */
	int		(*attach)(void *priv);
	void		(*detach)(void *priv);

	/* Keyboard subscribe (CHAR_CLASS_KEYBOARD modules only).
	 * `notify_port` is a SEND right the module retains; every key
	 * event is sent to it as one Mach msg carrying char_kbd_event_t
	 * inline.  Send failures (full buffer, dead receiver) drop the
	 * event for that subscriber only, never block the IRQ thread. */
	int		(*kbd_subscribe)(void *priv, mach_port_t notify_port);

	/* TTY ops (CHAR_CLASS_TTY modules only).
	 *
	 * tty_read is non-blocking — returns out_len=0 if the RX ring is
	 * empty.  Clients that want to wait for data subscribe a notify
	 * port via tty_subscribe; the module sends a wake-up message
	 * (msgh_id = CHAR_TTY_NOTIFY_ID, no payload) when data arrives.
	 * After the wake-up the client calls tty_read to drain.  Coarse
	 * but matches the single-threaded server loop and avoids parking
	 * MIG reply ports across the IRQ. */
	int		(*tty_read)(void *priv, char *buf, size_t max,
				    size_t *out_len);
	/* #1032: how many of `len' bytes the module took, in order from the
	 * first: `len' when it took them all, fewer when it dropped the rest
	 * -- uart.so drops them once its transmit ring has stayed full through
	 * its wait (#551).  The bytes taken go out; the rest never will. */
	size_t		(*tty_write)(void *priv, const char *buf, size_t len);
	int		(*tty_set_attr)(void *priv, uint32_t baud,
					uint32_t data_bits, uint32_t parity,
					uint32_t stop_bits);
	int		(*tty_subscribe)(void *priv, mach_port_t notify_port);

	/* Mouse subscribe (CHAR_CLASS_MOUSE modules only).  Same
	 * convention as kbd_subscribe: SEND right retained by module,
	 * one Mach msg per packet carrying char_mouse_event_t inline.
	 * Subscribers diff `buttons` against the previous packet to
	 * derive press/release edges — the hardware reports state on
	 * every packet, not events. */
	int		(*mouse_subscribe)(void *priv, mach_port_t notify_port);

	/* Unsubscribe (#895), one for each subscribe above: the module lets
	 * go of its right to `notify_port' and sends it nothing more.  0 when
	 * it held the port, -1 when it did not -- it may have let a dead one
	 * go itself.  char_server's core calls these when the capability a
	 * subscription was granted on no longer verifies, and only from the
	 * dispatch thread, which is the one that sends. */
	int		(*kbd_unsubscribe)(void *priv, mach_port_t notify_port);
	int		(*tty_unsubscribe)(void *priv, mach_port_t notify_port);
	int		(*mouse_unsubscribe)(void *priv, mach_port_t notify_port);
} char_module_ops_t;

/* msgh_id used for the data-available wake-up sent by a TTY module
 * to subscribers registered via tty_subscribe.  Distinct from
 * char_kbd_event_t messages so a client subscribed to both planes
 * can disambiguate. */
#define CHAR_TTY_NOTIFY_ID		3201u

/*
 * msgh_id a CHAR_CLASS_KEYBOARD module stamps on every fan-out message
 * carrying one char_kbd_event_t inline (see kbd_subscribe).  Chosen
 * outside the gpu_server (4000) / char_server (4100) MIG subsystems and
 * clear of the IRQ-notification range (>= 3000, < 3016), so a subscriber
 * demux can route it with a single id compare.  In-process subscribers
 * (the console TTY, #363) match on the same id as external ones.
 */
#define CHAR_KBD_EVENT_MSGH_ID		4200

/*
 * Wire format of a keyboard fan-out message.  Producer (ps2.so) and
 * every subscriber — including the in-process console (#363), which
 * receives these via a loopback send right on char_server's own port
 * set — share this one layout so the two ends never drift.
 */
typedef struct char_kbd_event_msg {
	mach_msg_header_t	head;
	NDR_record_t		ndr;
	char_kbd_event_t	event;
} char_kbd_event_msg_t;

/*
 * The mouse's fan-out message, its id and its layout, for the keyboard's
 * reason above: ps2_mouse.so (#215) sends it to every subscriber of
 * mouse_subscribe.  Both were private to ps2_mouse.c, so a subscriber
 * outside it had to declare them again; the first is input_test (#1057).
 */
#define CHAR_MOUSE_EVENT_MSGH_ID	4300

typedef struct char_mouse_event_msg {
	mach_msg_header_t	head;
	NDR_record_t		ndr;
	char_mouse_event_t	event;
} char_mouse_event_msg_t;

/*
 * msgh_id proc_server stamps on the one-way message it sends to a
 * controlling-tty port when the owning session leader exits (#365).  A
 * ctty outlives the shell in char_server's device table until it learns
 * the session is gone; proc_server holds the send right to that tty port
 * (handed over at tty_acquire_ctty) so it is the natural notifier.  On
 * receipt char_server drops the now-stale ctty binding, freeing the VT for
 * a fresh shell.  Same numbering rationale as CHAR_KBD_EVENT_MSGH_ID.
 */
#define CHAR_CTTY_RELEASE_MSGH_ID	4201

typedef struct char_ctty_release_msg {
	mach_msg_header_t	head;
	NDR_record_t		ndr;
	int32_t			sid;	/* session whose ctty was released */
} char_ctty_release_msg_t;

#define CHAR_MODULE_ENTRY_SUFFIX	"_module_ops"

/* ============================================================
 * Module → core callbacks.
 *
 * char_server core exports these symbols via --export-dynamic;
 * modules dlopen'd into the same process call them directly.
 * Same wiring trick block_device_server modules use to reach
 * device_master MIG stubs.
 *
 * A module's IRQ handler runs on char_server's main dispatch
 * thread (the one inside mach_msg_server) when an IRQ
 * notification arrives on the registered port.  Keep it short:
 * read a few bytes, build an event, fan out, return.
 * ============================================================ */

/*
 * Register an IRQ handler.  Core allocates a Mach port, adds it
 * to the main port_set, calls device_intr_register on the kernel
 * master_device.  When the IRQ notification arrives on that port,
 * the demux invokes `handler(arg)`.  Returns 0 on success.
 *
 * Only one handler per IRQ line.
 */
extern int char_core_irq_register(uint32_t irq,
				  void (*handler)(void *arg),
				  void *arg);

/*
 * Unregister the handler installed by char_core_irq_register.
 * Safe to call from detach().
 */
extern int char_core_irq_unregister(uint32_t irq);

/*
 * #1034: call the handler of `irq' again, after what is already queued for
 * the dispatch thread -- for a handler that stops with its device still
 * asking, because it has done its share for one call.  On an edge line a
 * device that still asks gives no edge, so a handler that simply returned
 * would not be called again.  Returns 0 when the call is queued, or one is
 * already, -1 when `irq' has no handler.
 */
extern int char_core_irq_again(uint32_t irq);

/*
 * The device master port (#497).
 *
 * For a module that cannot reach its hardware with an instruction of its own.
 * A PCI module maps its BAR and uses ordinary loads and stores; an x86 I/O
 * port is not memory and `in'/`out' are privileged, so on a target where this
 * server holds no I/O permission the kernel executes them on the module's
 * behalf -- device_io_port_read/write, taking this port.
 *
 * Returns MACH_PORT_NULL before char_core_irq_init() has run, which is before
 * any module is loaded.
 */
extern mach_port_t char_core_device_port(void);

/*
 * #1057: claim a legacy port range that another module may reach too, and
 * give it back.  The first claim of a range asks the kernel, and *stood_back
 * says whether the kernel's own reader of it let it go (#599); a claim of the
 * same range again counts one more holder, and the kernel's claim ends with
 * the last unclaim.  The 8042's two modules share 0x60 and 0x64 this way.
 */
extern kern_return_t char_core_io_claim(unsigned int port, unsigned int count,
					int *stood_back);
extern void char_core_io_unclaim(unsigned int port, unsigned int count);

/*
 * A tty module tells core what the kernel answered when it claimed its
 * port (#497): 1 if the kernel's console stepped back and the wire is this
 * server's alone, 0 if the kernel still writes it.  Core starts the klog
 * forwarder only on 1.
 */
extern void char_core_set_wire_owned(int owned, unsigned int klog_from);

/*
 * #382: report a console break (Ctrl+D) to the kernel debugger.  The
 * kernel accepts only when the -K boot flag armed the break; returns 0
 * when DDB was entered (byte consumed — do NOT deliver it as input),
 * -1 when not armed (deliver the byte normally).
 */
extern int char_core_ddb_break(void);

/*
 * Register a keyboard-event sink (#363).  The console TTY module calls
 * this from attach() so that in-process keyboard fan-out — ps2.so
 * sending CHAR_KBD_EVENT_MSGH_ID messages to the loopback port core
 * opens in char_core_kbd_loopback_wire() — is delivered straight to
 * `fn(arg, event)` from char_server's demux.  Only one sink; the last
 * registration wins.  A module that is not the console never calls
 * this.
 */
extern void char_core_register_kbd_sink(
	void (*fn)(void *arg, const char_kbd_event_t *ev), void *arg);

/*
 * Line discipline, signal-generating part (#397).  A TTY module calls
 * this for each byte arriving on its input path, passing its own priv.
 * Returns 1 when the byte was an interrupt/suspend character (^C / ^Z):
 * the signal has been delivered to the foreground process group and the
 * byte must NOT be enqueued.  Returns 0 to enqueue it normally.
 */
extern int char_tty_input_isig(void *priv, uint8_t byte);

/*
 * Notify the virtual_terminal_server that the on-screen VT changed to
 * `surface` (#365 phase 3).  The console TTY module calls this from its key
 * sink on Ctrl+Alt+Fn so the server can start a shell there lazily if none
 * runs yet.  Best-effort and cheap: the server port is resolved once and
 * cached inside core.
 */
extern void char_core_notify_vt_switch(uint32_t surface);

#endif /* _CHAR_CHAR_MODULE_ABI_H_ */
