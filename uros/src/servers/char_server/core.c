/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * char_server/core.c — resource registry + module orchestration.
 *
 * Mirror gpu_server/core.c.  Single-threaded (mach_msg_server is the
 * only writer); modules' IRQ paths run on threads they spawn
 * themselves and only call back via mach_msg sends to subscribers.
 */

#include <mach.h>
#include <mach/cap_types.h>
#include <stdio.h>
#include <string.h>
#include <servers/netname.h>	/* netname_look_up, name_server_port (#365) */
#include <vt/vt_ipc.h>		/* vt_switch_msg_t, VT_SWITCH_MSGH_ID (#365) */
#include "char_server.h"
#include "device_master.h"	/* MIG: device_intr_{register,unregister} */

#include <mach/mach_traps.h>	/* the traps, declared once (#426) */

/* ============================================================
 * Device table
 * ============================================================ */

static struct char_device_entry devices[CHAR_MAX_DEVICES];
static unsigned int             n_devices;

static struct char_device_entry *
alloc_dev_slot(void)
{
	unsigned int i;
	for (i = 1; i < CHAR_MAX_DEVICES; i++) {	/* slot 0 = invalid */
		if (!devices[i].in_use) {
			memset(&devices[i], 0, sizeof(devices[i]));
			devices[i].in_use = 1;
			devices[i].id     = (char_dev_id_t)i;
			return &devices[i];
		}
	}
	return NULL;
}

struct char_device_entry *
char_core_dev_lookup(char_dev_id_t id)
{
	if (id == 0 || id >= CHAR_MAX_DEVICES)
		return NULL;
	if (!devices[id].in_use)
		return NULL;
	return &devices[id];
}

/*
 * Reverse lookup: find the device a module instance belongs to.  Module
 * ops only ever receive their own priv pointer, but the line discipline
 * (#397) needs the device entry to reach its controlling-terminal owner.
 */
struct char_device_entry *
char_core_dev_by_priv(void *priv)
{
	char_dev_id_t i;

	if (priv == NULL)
		return NULL;
	for (i = 1; i < CHAR_MAX_DEVICES; i++)
		if (devices[i].in_use && devices[i].priv == priv)
			return &devices[i];
	return NULL;
}

unsigned int
char_core_dev_count(void)
{
	return n_devices;
}

int
char_core_dev_copy_all(struct char_device_info *out, unsigned int max)
{
	unsigned int i, n = 0;
	for (i = 1; i < CHAR_MAX_DEVICES && n < max; i++) {
		if (devices[i].in_use)
			out[n++] = devices[i].info;
	}
	return (int)n;
}

/* ============================================================
 * Discovery
 * ============================================================ */

void
char_core_run_discovery(const char_module_ops_t * const *modules,
			unsigned int n_modules,
			mach_port_t hal_port)
{
	unsigned int m;

	(void)hal_port;	/* future modules (usb_hid_kbd) will probe via HAL */

	if (modules == NULL || n_modules == 0) {
		printf("char_server: no back-end modules loaded — discovery "
		       "skipped\n");
		return;
	}

	for (m = 0; m < n_modules; m++) {
		const char_module_ops_t *ops = modules[m];

		if (ops == NULL)
			continue;
		if (ops->abi_version != CHAR_MODULE_ABI_VERSION) {
			printf("char_server: rejecting module \"%s\" — ABI "
			       "%u != %u\n",
			       ops->name ? ops->name : "(unnamed)",
			       (unsigned)ops->abi_version,
			       (unsigned)CHAR_MODULE_ABI_VERSION);
			continue;
		}
		if (ops->probe == NULL)
			continue;

		/*
		 * Probe repeatedly: a module may expose more than one device.
		 * The console TTY hands out one instance per virtual terminal
		 * (#365).  Single-instance modules (ps2, uart, ...) return NULL
		 * on the second probe — their attach flips an "attached" guard —
		 * so the loop ends after one device for them.
		 */
		for (;;) {
			void *priv;
			struct char_device_entry *dev;

			priv = ops->probe(NULL);
			if (priv == NULL)
				break;		/* no (more) instances */

			dev = alloc_dev_slot();
			if (dev == NULL) {
				printf("char_server: device table full, dropping "
				       "\"%s\"\n", ops->name);
				if (ops->detach)
					ops->detach(priv);
				break;
			}

			dev->module = ops;
			dev->priv   = priv;
			dev->info.id    = dev->id;
			dev->info.class = ops->device_class;
			dev->info.flags = 0;
			strncpy(dev->info.module_name, ops->name,
				CHAR_DEV_NAME_LEN - 1);
			dev->info.module_name[CHAR_DEV_NAME_LEN - 1] = '\0';

			if (ops->attach != NULL && ops->attach(priv) < 0) {
				printf("char_server: module \"%s\" attach "
				       "failed\n", ops->name);
				dev->in_use = 0;
				break;
			}

			n_devices++;
			printf("char_server: device %u attached "
			       "(module=\"%s\", class=%u)\n",
			       (unsigned)dev->id, ops->name,
			       (unsigned)dev->info.class);
		}
	}
}

/* ============================================================
 * Capability check.  Empty tokens rejected — every char_server entry
 * point is cap-gated, no early-boot exception path (cap_server is
 * always up before any client could plausibly want to talk to us:
 * char_server boots after cap_server in bootstrap.conf).
 * ============================================================ */

int
char_core_cap_check_at(const char *token, unsigned int token_count,
		       uint64_t op, uint64_t resource_id, uint32_t *epoch)
{
	struct uros_cap cap;
	kern_return_t kr;

	if (token == NULL || token_count != sizeof(struct uros_cap))
		return -1;

	memcpy(&cap, token, sizeof(cap));
	/*
	 * #895: the epoch BEFORE the check, as block_device_server reads it
	 * for a handle (#744): a revocation between the two leaves it behind
	 * the kernel's, and the next delivery asks again.
	 */
	if (epoch != NULL)
		*epoch = (uint32_t)urmach_cap_epoch();
	kr = urmach_cap_verify(&cap, char_request_sender,	/* #747 */
			       RESOURCE_SERIAL, (uint32_t)op,
			       resource_id);	/* #599: typed */
	if (kr != KERN_SUCCESS) {
		printf("char_server: cap_verify FAIL "
		       "(op=0x%llx res=0x%llx kr=%d)\n",
		       (unsigned long long)op,
		       (unsigned long long)resource_id, (int)kr);
		return -1;
	}
	return 0;
}

int
char_core_cap_check(const char *token, unsigned int token_count,
		    uint64_t op, uint64_t resource_id)
{
	return char_core_cap_check_at(token, token_count, op, resource_id,
				      NULL);
}

/* ============================================================
 * 🔴 A SUBSCRIPTION ENDS WITH ITS CAPABILITY (#895).
 *
 * kbd_subscribe, tty_subscribe and mouse_subscribe checked the caller's
 * token once, at the call, and handed the module the port, which it kept:
 * a task whose capability was revoked went on receiving every key, every
 * move or every wake-up of the device for as long as its port lived.  The
 * notice that was to end it did nothing, and a notice is not a thing to rely
 * on anyway (#744): cap_server sends it without waiting, and it can be
 * missed.  The kernel knows: every revocation moves its epoch.
 *
 * So each subscription is recorded here with the token it was granted on,
 * who presented it (#747), what it was checked for and the epoch read before
 * that check, and before char_server handles any message -- every one of its
 * sends to a subscriber is made while handling one, on the dispatch thread,
 * which is the only thread that touches this table -- the epoch is asked
 * again.  When it moved, each token is asked again, and one that no longer
 * verifies has its subscription ended: the module drops the port, unless
 * another live subscription of the same port to the same plane holds it,
 * and the core lets go of its own right.  cap_server's notice is the fast
 * path to the same end, and does not decide it: it has the tokens asked.
 *
 * tty_subscribe_member (#583) carries no token and is not recorded: a
 * member of the tty's session is what it was granted on.
 * ============================================================ */

#define CHAR_MAX_SUBS	32u
#define SUBS_TIMED	64u	/* the epoch's cost, said over this many */

struct char_sub {
	int		in_use;
	int		own_ref;	/* the core holds a send right of its own */
	uint32_t	plane;		/* CHAR_SUB_KBD, _TTY or _MOUSE */
	char_dev_id_t	dev_id;
	mach_port_t	port;		/* the subscriber's port */
	struct uros_cap	cap;		/* the token it was granted on */
	uint64_t	presenter;	/* who presented it (#747) */
	uint64_t	op;		/* what it was checked for */
	uint32_t	epoch;		/* urmach_cap_epoch() before that check */
};

static struct char_sub	subs[CHAR_MAX_SUBS];
static unsigned int	n_subs;
static uint32_t		subs_epoch;	/* every one verified at this epoch */
static int		subs_epoch_valid;
static uint64_t		subs_cycles;	/* the epoch trap's, summed */
static unsigned int	subs_timed;

static const char *
sub_plane_name(uint32_t plane)
{
	return plane == CHAR_SUB_KBD ? "keyboard"
	     : plane == CHAR_SUB_TTY ? "tty" : "mouse";
}

static uint64_t
sub_tsc(void)
{
	uint32_t lo, hi;

	/* EDX:EAX, both, on either target (block_device.c's #537 lesson). */
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

int
char_core_sub_slot(void)
{
	unsigned int i;

	for (i = 0; i < CHAR_MAX_SUBS; i++)
		if (!subs[i].in_use)
			return (int)i;
	return -1;
}

void
char_core_sub_record(int slot, uint32_t plane, char_dev_id_t dev_id,
		     mach_port_t port, const char *token, uint64_t op,
		     uint32_t epoch)
{
	struct char_sub *s = &subs[slot];

	memset(s, 0, sizeof(*s));
	s->in_use = 1;
	s->plane = plane;
	s->dev_id = dev_id;
	s->port = port;
	memcpy(&s->cap, token, sizeof(s->cap));
	s->presenter = char_request_sender;
	s->op = op;
	s->epoch = epoch;
	/*
	 * A right of the core's own keeps the name from being given to
	 * another port while the record holds it, whatever the module does
	 * with its right: a module lets a dead subscriber's go by itself.
	 */
	s->own_ref = mach_port_mod_refs(mach_task_self(), port,
					MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS;
	n_subs++;
	subs_epoch_valid = 0;
}

/* End subscription `s', whose token answered `why' when asked `how'. */
static void
sub_end(struct char_sub *s, kern_return_t why, const char *how)
{
	struct char_device_entry *dev = char_core_dev_lookup(s->dev_id);
	int (*drop)(void *, mach_port_t) = NULL;
	unsigned int i;
	int shared = 0, dropped = -1;

	for (i = 0; i < CHAR_MAX_SUBS; i++)
		if (&subs[i] != s && subs[i].in_use &&
		    subs[i].dev_id == s->dev_id &&
		    subs[i].plane == s->plane && subs[i].port == s->port)
			shared = 1;
	if (!shared && dev != NULL && dev->module != NULL) {
		drop = s->plane == CHAR_SUB_KBD ? dev->module->kbd_unsubscribe
		     : s->plane == CHAR_SUB_TTY ? dev->module->tty_unsubscribe
		     : dev->module->mouse_unsubscribe;
		if (drop != NULL)
			dropped = drop(dev->priv, s->port);
	}
	printf("char_server: the %s subscription of port 0x%x to device %u "
	       "ended %s, its capability %s (kr=%d)%s (#895)\n",
	       sub_plane_name(s->plane), (unsigned)s->port,
	       (unsigned)s->dev_id, how,
	       why == CAP_ERR_EXPIRED ? "past its deadline" : "revoked",
	       (int)why,
	       shared ? "; another subscription keeps the port"
	       : drop == NULL ? " -- WRONG: the module cannot drop it"
	       : dropped != 0 ? "; the module had let the port go" : "");
	if (s->own_ref)
		(void)mach_port_deallocate(mach_task_self(), s->port);
	memset(s, 0, sizeof(*s));
	n_subs--;
}

/* Ask subscription `s''s token again; end it when it no longer verifies. */
static void
sub_ask(struct char_sub *s, uint32_t now, const char *how)
{
	kern_return_t kr;

	kr = urmach_cap_verify(&s->cap, s->presenter, RESOURCE_SERIAL,
			       (uint32_t)s->op, (uint64_t)s->dev_id);
	if (kr != KERN_SUCCESS)
		sub_end(s, kr, how);
	else
		s->epoch = now;
}

void
char_core_subs_check(void)
{
	uint64_t t0 = 0;
	uint32_t now;
	unsigned int i;

	if (n_subs == 0)
		return;
	if (subs_timed < SUBS_TIMED)
		t0 = sub_tsc();
	now = (uint32_t)urmach_cap_epoch();
	if (subs_timed < SUBS_TIMED) {
		subs_cycles += sub_tsc() - t0;
		if (++subs_timed == SUBS_TIMED)
			printf("char_server: with subscriptions to keep, each "
			       "message asks the kernel's capability epoch "
			       "first: %llu cycles on average over the first "
			       "%u (#895)\n",
			       (unsigned long long)(subs_cycles / SUBS_TIMED),
			       SUBS_TIMED);
	}
	if (subs_epoch_valid && now == subs_epoch)
		return;
	for (i = 0; i < CHAR_MAX_SUBS; i++)
		if (subs[i].in_use && subs[i].epoch != now)
			sub_ask(&subs[i], now, "at a message, the epoch moved");
	subs_epoch = now;
	subs_epoch_valid = 1;
}

void
char_core_subs_notice(uint64_t cap_id)
{
	uint32_t now = (uint32_t)urmach_cap_epoch();
	unsigned int i;

	/* Asked, not believed: the tokens say whether they still verify. */
	for (i = 0; i < CHAR_MAX_SUBS; i++)
		if (subs[i].in_use && subs[i].cap.cap_id == cap_id)
			sub_ask(&subs[i], now, "on cap_server's notice");
}

/* ============================================================
 * Init
 * ============================================================ */

int
char_core_init(void)
{
	memset(devices, 0, sizeof(devices));
	n_devices = 0;
	return 0;
}

/* ============================================================
 * IRQ table — wires module handlers to char_server's port set.
 *
 * Same convention block_device_server uses: an IRQ notification
 * arrives as a Mach message with msgh_id >= IRQ_NOTIFY_MSGH_BASE.
 * We allocate one receive port per registered IRQ, drop it into the
 * shared port_set, and on dispatch route by msgh_local_port.
 *
 * Single-threaded: install + dispatch both run on char_server's main
 * thread, no locking needed.
 * ============================================================ */

#define IRQ_NOTIFY_MSGH_BASE	3000	/* matches kernel's irq notif id */
#define CHAR_MAX_IRQ		16

struct char_irq_slot {
	int		in_use;
	uint32_t	irq;
	mach_port_t	port;
	void		(*handler)(void *);
	void		*arg;
};

static struct char_irq_slot	irq_slots[CHAR_MAX_IRQ];
static unsigned int		n_irq_slots;
static mach_port_t		irq_master_device;
static mach_port_t		irq_port_set;
static int			irq_initialised;

int
char_core_irq_init(mach_port_t master_device, mach_port_t port_set)
{
	if (irq_initialised)
		return 0;
	irq_master_device = master_device;
	irq_port_set      = port_set;
	memset(irq_slots, 0, sizeof(irq_slots));
	n_irq_slots = 0;
	irq_initialised = 1;
	return 0;
}

/*
 * Write bytes straight at the tty, with no capability and no job control
 * (#497).
 *
 * 🔑 THIS IS THE KERNEL'S OWN OUTPUT AND NOT A CLIENT'S.  Once uart.so claims
 * COM1 the kernel stops writing the chip, so every line it prints -- and every
 * printf from every other task, which reaches the wire through the kernel's
 * console device -- would arrive only in the klog ring and on a framebuffer.
 * On a headless box that is a machine that has gone quiet.  The forwarder in
 * main.c drains that ring and hands the bytes here, so they leave through the
 * one writer the chip now has.
 *
 * ⚠️ It bypasses the cap check and the job-control check, and both are correct
 * to bypass.  A capability answers "may this CLIENT use the terminal"; these
 * bytes have no client, they are the kernel's.  Job control answers "is this
 * process group in the foreground"; a panic is not in anybody's foreground.
 * Bypassing them here is safe precisely because this entry point is not
 * reachable from outside the server: it is not in char_server.defs.
 *
 * Returns the number of bytes handed to the module, or -1 if no tty is
 * attached.
 */
/*
 * Whether the serial wire is this server's ALONE, which is a fact the kernel
 * states in the reply to device_io_port_claim and the driver hands here (#497).
 *
 * Two things hang on it and neither may be decided by the target the binary
 * was built for: whether the klog forwarder runs at all -- on a wire the
 * kernel still writes, forwarding its lines sends each one twice and adds a
 * writer to the collision -- and how the driver paces its output.  Zero until
 * a driver says otherwise, which is the safe answer: a sharer that behaves
 * like an owner is #544; an owner that behaves like a sharer merely keeps its
 * lines tight.
 */
static int		wire_owned;
static unsigned int	wire_klog_from;

void
char_core_set_wire_owned(int owned, unsigned int klog_from)
{
	wire_owned = owned ? 1 : 0;
	wire_klog_from = klog_from;
}

int
char_core_wire_owned(void)
{
	return wire_owned;
}

unsigned int
char_core_wire_klog_from(void)
{
	return wire_klog_from;
}

/* Is there a tty at all?  Asked by name rather than inferred from a
 * zero-length write's return value (#504's lesson about call sites that are
 * clever instead of plain). */
int
char_core_has_tty(void)
{
	char_dev_id_t i;

	/*
	 * 🔥 FROM 1, AND OVER THE TABLE RATHER THAN THE COUNT.  alloc_dev_slot()
	 * starts at 1 because slot 0 is the invalid id, so `i < n_devices' walks
	 * the one slot that is never used and finds nothing -- which is how the
	 * first version of this said "no tty" on a machine that had just
	 * attached one, and silenced the forwarder that says the kernel is
	 * still speaking.  char_core_dev_by_priv() above has always had it
	 * right; this is the shape of copying a loop bound instead of reading
	 * one.
	 */
	for (i = 1; i < CHAR_MAX_DEVICES; i++) {
		if (devices[i].in_use
		    && devices[i].info.class == CHAR_CLASS_TTY
		    && devices[i].module->tty_write != NULL)
			return 1;
	}
	return 0;
}

int
char_core_tty_write_raw(const char *buf, size_t len)
{
	char_dev_id_t i;

	/* From 1 and over the table: see char_core_has_tty() above. */
	for (i = 1; i < CHAR_MAX_DEVICES; i++) {
		if (!devices[i].in_use)
			continue;
		if (devices[i].info.class != CHAR_CLASS_TTY)
			continue;
		if (devices[i].module->tty_write == NULL)
			continue;
		/* #1032: a write the module took only part of is refused, as
		 * before; the forwarder counts what such a write held (#762). */
		if (devices[i].module->tty_write(devices[i].priv, buf, len)
		    != len)
			return -1;
		return (int)len;
	}
	return -1;
}

/*
 * The device master port, for a module whose hardware it cannot reach with
 * an instruction of its own (#497).
 *
 * 🔑 An x86 I/O port is not memory.  A module that drives a PCI device maps
 * its BAR and reads it with ordinary loads -- ahci.so does exactly that --
 * but `in' and `out' are privileged, and on x86-64 this server runs in ring 3
 * with no I/O permission bitmap and no `iopl' device to ask for one.  So the
 * instruction is the kernel's to execute, and this is the port it is asked
 * through: device_io_port_read/write, the same pair virtio_blk.so has used
 * since it crossed.
 *
 * ⚠️ It is named after what it IS and not after who wants it.  `irq_master_device'
 * below is the same port under a name that describes one of its uses, and a
 * second module reaching for it would have had to know that.
 *
 * ⚠️ NOT a global exported to modules, deliberately.  A module cannot include
 * the server's own char_server.h to pick one up: MIG generates a client-stub
 * header of that exact name into the build directory and it comes FIRST on the
 * include path, so the include resolves to the wrong file and the declaration
 * is simply absent (#565/#481).  A function declared in char_module_abi.h --
 * the header modules already include -- cannot be shadowed that way.
 */
mach_port_t
char_core_device_port(void)
{
	return irq_master_device;
}

/*
 * #1057: a legacy port range that more than one module reaches -- the 8042's
 * 0x60 and 0x64, which ps2.so and ps2_mouse.so both need -- claimed for this
 * task once, and given back when the last of them lets it go.
 *
 * The kernel keeps a task's claim of a range as one entry: a second claim by
 * the same task is answered as the first, and one unclaim ends it
 * (device_master.c).  Two modules claiming the range each, the first to let
 * it go would take it from the other; and ps2_mouse.so claimed nothing, and
 * reached the ports only behind ps2.so's claim, as long as ps2.so was loaded
 * and attached first.  A range is shared when it is asked for again exactly.
 *
 * Touched by the discovery loop alone, which attaches and detaches every
 * module in turn (char_core_run_discovery()), so it takes no lock.
 */
#define	CHAR_IO_SHARED_MAX	4u

static struct {
	unsigned int	port, count, holders;
} io_shared[CHAR_IO_SHARED_MAX];

kern_return_t
char_core_io_claim(unsigned int port, unsigned int count, int *stood_back)
{
	natural_t	released = 0, klog_from = 0;
	unsigned int	i, free_slot = CHAR_IO_SHARED_MAX;
	kern_return_t	kr;

	*stood_back = 0;
	for (i = 0; i < CHAR_IO_SHARED_MAX; i++) {
		if (io_shared[i].holders == 0) {
			if (free_slot == CHAR_IO_SHARED_MAX)
				free_slot = i;
			continue;
		}
		if (io_shared[i].port == port && io_shared[i].count == count) {
			io_shared[i].holders++;
			return KERN_SUCCESS;
		}
	}
	if (free_slot == CHAR_IO_SHARED_MAX)
		return KERN_RESOURCE_SHORTAGE;
	kr = device_io_port_claim(irq_master_device, port, count, &released,
				  &klog_from);
	if (kr != KERN_SUCCESS)
		return kr;
	io_shared[free_slot].port = port;
	io_shared[free_slot].count = count;
	io_shared[free_slot].holders = 1;
	*stood_back = released != 0;
	return KERN_SUCCESS;
}

void
char_core_io_unclaim(unsigned int port, unsigned int count)
{
	unsigned int	i;

	for (i = 0; i < CHAR_IO_SHARED_MAX; i++) {
		if (io_shared[i].holders == 0 || io_shared[i].port != port ||
		    io_shared[i].count != count)
			continue;
		if (--io_shared[i].holders == 0)
			(void)device_io_port_unclaim(irq_master_device, port);
		return;
	}
}

/*
 * #382: forward a console break (Ctrl+D spotted by uart.so / ps2.so) to
 * the kernel debugger.  The RPC blocks this dispatch thread for the whole
 * DDB session — intended: nothing char_server-side should move while the
 * operator pokes around.  Returns 0 when the kernel took the break
 * (byte consumed), -1 when the -K flag isn't armed (deliver the byte as
 * ordinary input).
 */
int
char_core_ddb_break(void)
{
	if (!irq_initialised || irq_master_device == MACH_PORT_NULL)
		return -1;
	if (device_ddb_break(irq_master_device) != KERN_SUCCESS)
		return -1;
	return 0;
}

int
char_core_irq_register(uint32_t irq, void (*handler)(void *), void *arg)
{
	struct char_irq_slot *slot = NULL;
	mach_port_t port = MACH_PORT_NULL;
	kern_return_t kr;
	unsigned int i;

	if (!irq_initialised || handler == NULL)
		return -1;

	for (i = 0; i < CHAR_MAX_IRQ; i++) {
		if (irq_slots[i].in_use && irq_slots[i].irq == irq) {
			printf("char_server: IRQ %u already registered\n", irq);
			return -1;
		}
		if (slot == NULL && !irq_slots[i].in_use)
			slot = &irq_slots[i];
	}
	if (slot == NULL)
		return -1;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &port);
	if (kr != KERN_SUCCESS) {
		printf("char_server: IRQ %u port alloc failed (kr=%d)\n",
		       irq, kr);
		return -1;
	}
	kr = mach_port_insert_right(mach_task_self(), port, port,
				    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		(void)mach_port_destroy(mach_task_self(), port);
		return -1;
	}
	(void)mach_port_move_member(mach_task_self(), port, irq_port_set);

	kr = device_intr_register(irq_master_device, irq, port,
				  MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("char_server: device_intr_register(%u) failed "
		       "(kr=%d)\n", irq, kr);
		(void)mach_port_destroy(mach_task_self(), port);
		return -1;
	}

	slot->in_use  = 1;
	slot->irq     = irq;
	slot->port    = port;
	slot->handler = handler;
	slot->arg     = arg;
	n_irq_slots++;

	printf("char_server: IRQ %u registered (port=0x%x)\n",
	       irq, (unsigned)port);
	return 0;
}

int
char_core_irq_unregister(uint32_t irq)
{
	unsigned int i;

	for (i = 0; i < CHAR_MAX_IRQ; i++) {
		if (!irq_slots[i].in_use || irq_slots[i].irq != irq)
			continue;
		(void)device_intr_unregister(irq_master_device, irq);
		(void)mach_port_destroy(mach_task_self(), irq_slots[i].port);
		memset(&irq_slots[i], 0, sizeof(irq_slots[i]));
		n_irq_slots--;
		return 0;
	}
	return -1;
}

/*
 * #1034: the notification the kernel sends for `irq', sent by this server to
 * itself, so that char_core_dispatch_irq() calls the handler again once the
 * messages queued before it are served.  A queue too full to take it holds
 * notifications for this line already, so the handler runs again either way.
 */
int
char_core_irq_again(uint32_t irq)
{
	mach_msg_header_t	msg;
	mach_msg_return_t	mr;
	unsigned int		i;

	for (i = 0; i < CHAR_MAX_IRQ; i++) {
		if (!irq_slots[i].in_use || irq_slots[i].irq != irq)
			continue;
		memset(&msg, 0, sizeof(msg));
		msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		msg.msgh_size = sizeof(msg);
		msg.msgh_remote_port = irq_slots[i].port;
		msg.msgh_id = (mach_msg_id_t)(IRQ_NOTIFY_MSGH_BASE + irq);
		mr = mach_msg(&msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
			      sizeof(msg), 0, MACH_PORT_NULL, 0,
			      MACH_PORT_NULL);
		return (mr == MACH_MSG_SUCCESS || mr == MACH_SEND_TIMED_OUT)
			? 0 : -1;
	}
	return -1;
}

boolean_t
char_core_dispatch_irq(mach_msg_header_t *in)
{
	unsigned int i;

	/* IRQ notifications carry msgh_id == IRQ_NOTIFY_MSGH_BASE + irq.
	 * Kernel uses irq in 0..15, so anything outside this narrow range
	 * is a MIG RPC (char_server.defs starts at 4100) and must fall
	 * through to the regular demux. */
	if (in->msgh_id < IRQ_NOTIFY_MSGH_BASE ||
	    in->msgh_id >= IRQ_NOTIFY_MSGH_BASE + 16)
		return FALSE;

	for (i = 0; i < CHAR_MAX_IRQ; i++) {
		if (!irq_slots[i].in_use)
			continue;
		if (irq_slots[i].port != in->msgh_local_port)
			continue;
		(*irq_slots[i].handler)(irq_slots[i].arg);
		/*
		 * Re-unmask the line at the PIC after the module-side
		 * handler has cleared the device status (#222).  No-op for
		 * edge-triggered lines (PS/2, COM) but uniform across
		 * trigger modes.
		 */
		(void)device_intr_enable(irq_master_device, irq_slots[i].irq);
		return TRUE;
	}
	/* Stray IRQ notification (slot torn down between the kernel
	 * sending it and us draining it).  Swallow silently. */
	return TRUE;
}

/* ============================================================
 * Keyboard → console loopback (#363).
 *
 * The on-screen console is a CHAR_CLASS_TTY module that lives in this
 * very process, so it cannot be an ordinary external keyboard
 * subscriber.  Instead core allocates one receive port, drops it on
 * the shared port set, and hands a send right to every keyboard
 * module through its kbd_subscribe op.  ps2.so then fans each key
 * event to that port exactly as it would to a remote client; the
 * events arrive on our own port set, char_demux spots msgh_id
 * CHAR_KBD_EVENT_MSGH_ID and calls the sink the console registered.
 *
 * Human typing is low-frequency, so the kernel round-trip per
 * keystroke is free; the win is that ps2.so stays entirely unaware it
 * is talking to an in-process consumer.
 * ============================================================ */

static void		(*kbd_sink)(void *arg, const char_kbd_event_t *ev);
static void		*kbd_sink_arg;
static mach_port_t	kbd_loopback_port;

void
char_core_register_kbd_sink(void (*fn)(void *, const char_kbd_event_t *),
			    void *arg)
{
	kbd_sink     = fn;
	kbd_sink_arg = arg;
}

boolean_t
char_core_dispatch_kbd_event(mach_msg_header_t *in)
{
	const char_kbd_event_msg_t *msg;

	if (in->msgh_id != CHAR_KBD_EVENT_MSGH_ID)
		return FALSE;

	/* Route to the console sink if one registered; drop otherwise
	 * (no console module loaded → nobody to hand the event to). */
	if (kbd_sink != NULL) {
		msg = (const char_kbd_event_msg_t *)in;
		kbd_sink(kbd_sink_arg, &msg->event);
	}
	return TRUE;
}

/*
 * Drop the controlling-tty binding for a session that has exited (#365).
 * A ctty is bound at tty_acquire_ctty and, until now, never cleared: a
 * respawned shell trying to re-claim the same VT hit the bound-tty cap
 * gate (KERN_PROTECTION_FAILURE).  proc_server tells us the session is
 * gone (see char_core_dispatch_ctty_release), and we free every device it
 * owned so the VT is claimable again.
 */
void
char_core_release_ctty(int sid)
{
	unsigned int i;

	if (sid == 0)
		return;
	for (i = 1; i < CHAR_MAX_DEVICES; i++) {
		if (devices[i].in_use && devices[i].ctty_sid == sid) {
			devices[i].ctty_sid = 0;
			printf("char_server: ctty released for sid=%d "
			       "(dev %u free)\n", sid, i);
		}
	}
}

boolean_t
char_core_dispatch_ctty_release(mach_msg_header_t *in)
{
	const char_ctty_release_msg_t *msg;

	if (in->msgh_id != CHAR_CTTY_RELEASE_MSGH_ID)
		return FALSE;

	msg = (const char_ctty_release_msg_t *)in;
	char_core_release_ctty(msg->sid);
	return TRUE;
}

/*
 * Tell the virtual_terminal_server the on-screen VT changed, so it can
 * start a shell there lazily if none runs yet (#365 phase 3).  The console
 * module calls this from its key sink on Ctrl+Alt+Fn.  The server port is
 * looked up once and cached; a send failure (server restarted) drops the
 * cache so the next switch re-resolves.  One-way, best-effort — on a
 * headless / no-console build the lookup just fails and switches are moot.
 */
static mach_port_t vt_server_port = MACH_PORT_NULL;

void
char_core_notify_vt_switch(uint32_t surface)
{
	vt_switch_msg_t   m;
	kern_return_t     kr;

	if (vt_server_port == MACH_PORT_NULL) {
		char host[80] = "";
		char serv[80] = VT_SERVICE_NAME;

		kr = netname_look_up(name_server_port, host, serv,
				     &vt_server_port);
		if (kr != NETNAME_SUCCESS) {
			vt_server_port = MACH_PORT_NULL;
			return;
		}
	}

	memset(&m, 0, sizeof m);
	m.head.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.head.msgh_size        = sizeof m;
	m.head.msgh_remote_port = vt_server_port;
	m.head.msgh_id          = VT_SWITCH_MSGH_ID;
	m.surface               = (int32_t)surface;

	kr = mach_msg(&m.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m,
		      0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS && kr != MACH_SEND_TIMED_OUT) {
		(void)mach_port_deallocate(mach_task_self(), vt_server_port);
		vt_server_port = MACH_PORT_NULL;
	}
}

int
char_core_kbd_loopback_wire(void)
{
	kern_return_t kr;
	mach_port_t   send;
	unsigned int  i, wired = 0;

	if (!irq_initialised)		/* port set lives in the IRQ block */
		return -1;
	if (kbd_sink == NULL)		/* no console attached → nothing to do */
		return 0;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &kbd_loopback_port);
	if (kr != KERN_SUCCESS) {
		printf("char_server: kbd loopback port alloc failed (kr=%d)\n",
		       (int)kr);
		return -1;
	}
	kr = mach_port_insert_right(mach_task_self(), kbd_loopback_port,
				    kbd_loopback_port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		(void)mach_port_destroy(mach_task_self(), kbd_loopback_port);
		kbd_loopback_port = MACH_PORT_NULL;
		return -1;
	}
	(void)mach_port_move_member(mach_task_self(), kbd_loopback_port,
				    irq_port_set);
	send = kbd_loopback_port;

	for (i = 1; i < CHAR_MAX_DEVICES; i++) {
		struct char_device_entry *dev = &devices[i];

		if (!dev->in_use || dev->module == NULL)
			continue;
		if (dev->info.class != CHAR_CLASS_KEYBOARD)
			continue;
		if (dev->module->kbd_subscribe == NULL)
			continue;
		if (dev->module->kbd_subscribe(dev->priv, send) == 0)
			wired++;
	}

	printf("char_server: keyboard->console loopback wired "
	       "(%u keyboard%s)\n", wired, wired == 1 ? "" : "s");
	return (wired > 0) ? 0 : -1;
}
