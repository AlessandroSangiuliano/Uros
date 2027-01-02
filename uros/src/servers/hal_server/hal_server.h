/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * hal_server.h — Hardware Abstraction Layer server
 *
 * The HAL is a discovery + resource-policy orchestrator.  It enumerates
 * hardware (PCI bus today, ACPI tomorrow), maintains an authoritative
 * device registry and matches devices to driver servers via a class-mask
 * subscription mechanism.  It does NOT touch hardware registers nor sit
 * in any data path — driver servers talk to kernel device_master RPCs
 * directly once HAL hands them a BDF.
 *
 * This header defines the runtime-loadable discovery module interface
 * (hal_discovery_ops) and the in-memory registry structures shared
 * between hal_server.c, hal_registry.c and hal_mig.c.
 */

#ifndef _HAL_SERVER_H_
#define _HAL_SERVER_H_

#include <mach.h>
#include <mach/mach_types.h>
#include <stdint.h>
#include <pci_bar.h>		/* #427: struct pci_bar_region */

/* ================================================================
 * Limits
 * ================================================================ */

#define HAL_MAX_DEVICES		128
#define HAL_MAX_DRIVER_REGS	16
#define HAL_MAX_BARS		6

/* ================================================================
 * Which devices have drivers (#513)
 *
 * #427 removed a four-value `status' field because nothing could change it:
 * every scan wrote UNBOUND, hal_registry_set_status() was called by no code,
 * and its one consumer discarded it explicitly -- `(void)status;'.  🔑 A field
 * two RPCs report and nothing can change is worse than a field that is not
 * there, because a reader believes it.
 *
 * 🔴 SO THESE THREE VALUES EXIST ONLY BECAUSE EACH ONE IS WRITTEN BY SOMEBODY.
 * A driver reports the outcome of its probe through hal_report_probe(), which
 * is the RPC that did not exist and is why the old field could not work.  There
 * is deliberately no PROBING state: nothing would set it, and a fourth value
 * nobody writes would put back exactly what was removed.
 *
 * ⚠️ And BOUND is not taken on the driver's word.  Claiming a device is a
 * transaction with the KERNEL -- device_claim() in <device/device_master.defs>
 * -- so the HAL asks the kernel whether the device is really held before it
 * records that it is.  A registry that believed its clients would be a second
 * claim table able to disagree with the real one, which is the same failure
 * moved one server along.
 * ================================================================ */

#include <hal_state.h>		/* HAL_DEV_* -- shared with the drivers */
#include <mach/clock_types.h>	/* tvalspec_t, for hal_now() (#1040) */

/* ================================================================
 * Device record
 *
 * This is the on-the-wire layout returned by hal_list_devices (OOL
 * buffer holds an array of these back-to-back).  Keep it POD and
 * fixed-size so the client can iterate without MIG typing help.
 *
 * ⚠️ Untyped means producer and consumer must come from the same build --
 * true before #427 and still true after it.  It is written down because the
 * regions below carry 64-bit members, which change this struct's alignment
 * and padding as well as its size: the half a reader does not see.
 * ================================================================ */

struct hal_device_info {
	uint32_t	bus;
	uint32_t	slot;
	uint32_t	func;
	uint32_t	vendor_device;		/* PCI 0x00 */
	uint32_t	class_rev;		/* PCI 0x08 */
	uint32_t	irq;			/* PCI 0x3C interrupt line */

	/*
	 * The device's regions, decoded (#427).
	 *
	 * 🔑 REGIONS, and a count, where this was `uint32_t bars[6]' -- the six
	 * raw slot values, filled on every scan and read by nothing.  Six slots
	 * are not six regions: a 64-bit memory BAR occupies two of them, so how
	 * many there are is not known until pci_bars_decode() has walked them,
	 * and n_bars is what makes that answer sayable at all.
	 *
	 * ⚠️ The old field could not have been corrected in place.  A decoded
	 * BAR is a 64-bit base plus a size plus the space type, and none of the
	 * three fits in a uint32_t -- fixing the loop while keeping the type
	 * would have written a truncated address more carefully, with every
	 * guard still green.
	 *
	 * `size' is filled in by the measurement, which happens once: see
	 * pci_bar.h for why a size is probed rather than read, and
	 * hal_registry_add() for why a rescan no longer touches this record at
	 * all -- a refresh from a fresh scan would put zeros back over every
	 * size the HAL had measured.
	 */
	uint32_t		n_bars;
	struct pci_bar_region	bars[HAL_MAX_BARS];

	/*
	 * 🔴 WHICH DRIVER BOUND THIS DEVICE IS NOT IN HERE, and #513 put it
	 * here first and moved it out.  This record is what a SCAN produces --
	 * what the bus says about a device -- and hal_registry_add() refreshes
	 * it wholesale every time a rescan sees the same BDF.  A field the scan
	 * cannot produce, kept in the record the scan overwrites, survives only
	 * because somebody remembered to copy it across; and that is the defect
	 * #427 described in the field it removed, rebuilt with a guard in front
	 * of it.
	 *
	 * 🔑 Kept beside the registry instead, where the refresh cannot reach
	 * it: impossible rather than remembered.  hal_get_device_state() is how
	 * it is read, and it is a separate routine for a second reason -- this
	 * one changes while a machine runs and everything above it does not.
	 */
};

/* ================================================================
 * Driver subscription
 *
 * A driver server that wants to be notified about a class of devices
 * calls hal_register_driver(class_mask, class_match, port).  A match
 * occurs when (dev.class_rev & class_mask) == class_match.
 * ================================================================ */

struct hal_driver_reg {
	uint32_t	class_mask;
	uint32_t	class_match;
	mach_port_t	driver_port;
	int		in_use;
};

/* ================================================================
 * Discovery module interface
 *
 * Modules live under /mach_servers/modules/hal/<name>.so.  Each
 * module exports a symbol <name>_discovery_ops of this type; the
 * loader (libmodload) strips ".so" and appends the suffix.
 *
 * init()    — one-time setup; the module stashes master_device if it
 *             needs kernel PCI config RPCs.
 * scan()    — fills up to max entries in out[] and returns how many
 *             devices were discovered (>=0) or -1 on fatal error.
 * measure() — fill in the sizes of one device's regions.  Optional.
 * writes()  — how many writes measure() has made since the start.  A
 *             module with a measure() has it.
 * ================================================================ */

struct hal_discovery_ops {
	const char	*name;
	int  (*init)(mach_port_t master_device);
	int  (*scan)(struct hal_device_info *out, unsigned int max);

	/*
	 * 🔴 SEPARATE FROM scan() BECAUSE IT WRITES, and that is the only
	 * reason.  A region's size is not a field anywhere in configuration
	 * space: it is found by writing all ones into the BAR, reading back
	 * which bits the device refused, and putting the address back -- so
	 * measuring a device moves it, briefly, and has to be done with its
	 * decoding switched off.
	 *
	 * ⚠️ Which is why the orchestrator calls it only for a BDF the registry
	 * had never seen.  hal_rescan is a public RPC that runs on every boot;
	 * folding this into scan() would mean disabling a disk that is in use
	 * because somebody asked whether anything new had appeared.
	 *
	 * NULL for a back-end whose regions carry their own extent -- nothing
	 * is skipped silently, the size simply stays 0, which is what it means.
	 */
	int  (*measure)(struct hal_device_info *dev);

	/*
	 * #1125: a measurement puts back what it wrote, so what it leaves is
	 * the same whether it was made once or at every scan.  The writes are
	 * counted where they are made, and a scan that made one can be told.
	 */
	unsigned int  (*writes)(void);
};

/* ================================================================
 * Registry API (hal_registry.c)
 * ================================================================ */

/*
 * hal_registry_add return codes.  Distinguishing NEW from EXISTING
 * lets the discovery loop fire hal_device_added only for newly
 * discovered devices, so #173 hal_rescan stays idempotent on a
 * stable bus.
 */
#define HAL_REGISTRY_ADD_ERROR		(-1)
#define HAL_REGISTRY_ADD_EXISTING	0
#define HAL_REGISTRY_ADD_NEW		1

int  hal_registry_add(const struct hal_device_info *dev);

/*
 * Record the sizes a measurement produced, for a device already in the
 * registry.  Only the sizes: see the definition for why the rest of the
 * measured record is not copied, and why the match is by slot.
 */
int  hal_registry_set_sizes(unsigned int bus, unsigned int slot,
			    unsigned int func,
			    const struct pci_bar_region *measured,
			    unsigned int n);
/*
 * #173: trigger a fresh discovery pass on demand.  Reuses the same
 * machinery as the initial boot scan; only devices whose BDF was not
 * already in the registry generate hal_device_added notifications.
 * Safe to call repeatedly — the registry de-duplicates by BDF.
 */
void hal_run_discovery(void);

/*
 * #1125: the discovery passes that have ended since the HAL started, and the
 * writes that its modules made in the devices to measure them.
 */
void hal_discovery_counts(unsigned int *scans, unsigned int *writes);
/* #964's clock, the capability clock: 0, or the kern_return_t that failed. */
int hal_now(tvalspec_t *t);
int  hal_registry_count(void);
const struct hal_device_info *hal_registry_get(unsigned int bus,
					       unsigned int slot,
					       unsigned int func);
/*
 * Copy the full registry into a caller-supplied buffer.  Returns the
 * number of entries copied.
 */
int  hal_registry_copy_all(struct hal_device_info *out, unsigned int max);

/* ================================================================
 * Which device has which driver (#513)
 * ================================================================ */

/*
 * Record the outcome a driver reported.  `driver_port' is remembered next to
 * the device -- not in the record above -- so a driver that dies can have its
 * devices released without asking anybody.
 */
int  hal_registry_set_driver_state(unsigned int bus, unsigned int slot,
				   unsigned int func, uint32_t state,
				   mach_port_t driver_port);

/* HAL_DEV_* for one device, or -1 if there is no such device. */
int  hal_registry_driver_state(unsigned int bus, unsigned int slot,
			       unsigned int func, uint32_t *state);

/*
 * #533: 1 if the device is recorded BOUND by this driver port, 0 if not --
 * held by another driver, or by none -- and -1 if there is no such device.
 */
int  hal_registry_held_by(unsigned int bus, unsigned int slot,
			  unsigned int func, mach_port_t driver_port);

/*
 * Release every device bound by this driver port and answer how many.  Called
 * when the kernel says the port is dead.
 */
int  hal_registry_release_driver(mach_port_t driver_port);

/* Whether any driver is bound to this device -- for the rescan guard. */
int  hal_registry_is_bound(unsigned int bus, unsigned int slot,
			   unsigned int func);

/* ================================================================
 * Driver subscription API (hal_driver_reg.c)
 * ================================================================ */

int  hal_driver_reg_add(uint32_t class_mask, uint32_t class_match,
			mach_port_t driver_port);
/*
 * For each registered driver whose mask matches dev, send a
 * hal_device_added() notification on driver_port.
 */
void hal_driver_reg_notify_match(const struct hal_device_info *dev);
/*
 * Replay the full registry to one subscription (called once at register
 * time so new subscribers see devices that were already discovered).
 */
void hal_driver_reg_replay(int reg_slot);
/*
 * Release every subscription slot pointing at dead_port (invoked by
 * the demux when the kernel delivers a MACH_NOTIFY_DEAD_NAME).
 */
void hal_driver_reg_handle_dead_name(mach_port_t dead_port);
/*
 * Whether this port is one a driver registered with (#513).  A probe report
 * from a port the HAL never subscribed is refused.
 */
int  hal_driver_reg_known(mach_port_t port);

/* ================================================================
 * Which module drives a device (hal_modules.c, #964)
 *
 * The module of the device's pool that says it drives the device, read from
 * the module's file and never loaded: chora_drives.h.
 * ================================================================ */

enum hal_module_verdict {
	HAL_MODULE_NONE,	/* no module of its pool declares it */
	HAL_MODULE_ONE,		/* `module', of `pool' */
	HAL_MODULE_TIE,		/* `module' and `rival' declare it alike */
	HAL_MODULE_UNREAD,	/* its pool could not be read */
};

struct hal_module_choice {
	int		verdict;	/* enum hal_module_verdict */
	int		disk;		/* from the disk's pool, not the bundle's */
	const char	*pool;
	const char	*module;	/* ONE, TIE */
	const char	*rival;		/* TIE */
};

/*
 * The choice for one device from the bundle's pool of its class, or from the
 * disk's when `disk' (#964), and its verdict.  The names live as long as the
 * HAL.
 */
int  hal_module_for(const struct hal_device_info *dev,
		    struct hal_module_choice *c, int disk);

/*
 * The choice, said on one line: the HAL says what it decided for each device.
 * A device no module of the bundle declares, and whose class is not left to
 * others, waits for the disk's pools (#964).
 */
void hal_module_report(const struct hal_device_info *dev);

/*
 * #964: the port the name server tells when "/" is mounted, asked for when
 * some device waits for the disk's pools; MACH_PORT_NULL otherwise.  Its one
 * message makes the HAL call hal_modules_disk_served().
 */
mach_port_t hal_modules_disk_watch(void);

/* #964: "/" is served: the waiting devices are decided from the disk's pools. */
void hal_modules_disk_served(void);

/*
 * "--leave CODE": a class the HAL's line leaves to others (hal_modules.c).
 * 0, or -1 when CODE is no class: 0x and two, four or six hex digits.
 */
int  hal_modules_leave(const char *arg);

/* #965: and the pool that a class's module is looked for in, "0x01=probe"; as above. */
int  hal_modules_pool(const char *arg);

/*
 * A death notice for `name': 1 when it was a chora's, its slot given back and
 * said; 0 when it is no chora's, for the drivers' subscriptions to look at.
 */
int  hal_chora_dead(mach_port_t name);

/* The task of the chora the HAL started for a device, or MACH_PORT_NULL. */
mach_port_t hal_chora_task(unsigned int bus, unsigned int slot,
			   unsigned int func);

/*
 * #964: the state of the driver the HAL started for a device, which
 * get_driver_state() answers, and how many times it was started.  A chora
 * that dies is started again after a delay, HAL_CHORA_BACKOFF_MS doubled with
 * each death that comes within HAL_CHORA_STEADY_S of its start; after
 * HAL_CHORA_STARTS_MAX such starts in a row the HAL gives up, and says so.
 * A death the HAL asked for is no crash: a stopped driver stays ended, and an
 * updated one is started at its end with its new module, once.
 */
#define HAL_DRIVER_NONE		0	/* the HAL started no driver for it */
#define HAL_DRIVER_RUNNING	1	/* its chora runs */
#define HAL_DRIVER_RESTARTING	2	/* it died, and is started again soon */
#define HAL_DRIVER_GAVE_UP	3	/* it died soon after each of its last starts */
#define HAL_DRIVER_STOPPED	4	/* stopped on request, started only on request */
#define HAL_DRIVER_UPDATING	5	/* ended on request, started again at its end */

#define HAL_CHORA_STARTS_MAX	5
#define HAL_CHORA_STEADY_S	10
#define HAL_CHORA_BACKOFF_MS	100

/* HAL_DRIVER_* for a device, with its starts in *starts. */
int  hal_chora_state(unsigned int bus, unsigned int slot, unsigned int func,
		     int *starts);

/*
 * #964: the driver of a device, stopped, started again, or given a new module,
 * on request -- stop_driver(), start_driver() and update_driver() in hal.defs,
 * once hal_mig.c has checked the capability.  KERN_INVALID_ARGUMENT for a
 * device the HAL started no driver for.  hal_driver_update() keeps `data' when
 * it answers KERN_SUCCESS, and leaves it to the caller otherwise.
 */
kern_return_t hal_driver_stop(unsigned int bus, unsigned int slot,
			      unsigned int func);
kern_return_t hal_driver_start(unsigned int bus, unsigned int slot,
			       unsigned int func);
kern_return_t hal_driver_update(unsigned int bus, unsigned int slot,
				unsigned int func, const char *name,
				vm_offset_t data, mach_msg_type_number_t len);

/*
 * #964: the HAL's own port for its restarts: a timer's message on it says a
 * chora's delay is over.  The HAL alone holds a send right to it, so a message
 * on it is one of the HAL's timers.  hal_modules_restart_due() takes it.
 */
mach_port_t hal_modules_restart_port(void);
void hal_modules_restart_due(const mach_msg_header_t *in);

/* ================================================================
 * Global state (defined in hal_server.c)
 * ================================================================ */

extern mach_port_t	host_port;
extern mach_port_t	device_port;
extern mach_port_t	master_device;
extern mach_port_t	security_port;
extern mach_port_t	root_ledger_wired;
extern mach_port_t	root_ledger_paged;
extern mach_port_t	hal_service_port;

/* #964: the task that sent the request being served, by its identity (#747). */
extern uint64_t		hal_request_sender;

#endif /* _HAL_SERVER_H_ */
