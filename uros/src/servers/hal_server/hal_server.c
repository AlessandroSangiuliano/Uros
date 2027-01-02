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
 * hal_server.c — HAL server entry point + discovery orchestrator.
 *
 * Boot sequence:
 *   1. bootstrap_ports + printf/panic init
 *   2. Allocate the service port, publish it as "hal" in name_server
 *   3. modload_init + modload_load_class("hal") — fetch discovery plug-ins
 *      from the bootstrap module pool (e.g., pci_scan.so)
 *   4. Run each discovery module's scan() into the registry
 *   5. Enter the MIG message loop
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/bootstrap.h>
#include <mach/mach_port.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <mach/notify.h>
#include <mach/urmach_identity.h>	/* a request's sender (#964) */
#include <sa_mach.h>
#include <servers/netname.h>
#include <stdio.h>
#include <string.h>
#include <mach/cap_types.h>	/* RESOURCE_PCI_DEVICE, CAP_OP_PCI_* (#511) */
#include <mach/cap_manifest.h>	/* CAP_MANIFEST_ANY_ID (#511) */
#include <device/device_types.h>	/* DEVICE_BDF_BUS (#511) */
#include <libcap.h>		/* cap_request (#511) */
#include "device_master.h"	/* MIG: device_claim (#511) */
#include "hal_server.h"
#include "hal_server_mig.h"
#include "modload.h"
#include "gpu_console.h"

/* ================================================================
 * Global state
 * ================================================================ */

mach_port_t	host_port;
mach_port_t	device_port;
mach_port_t	master_device;
mach_port_t	security_port;
mach_port_t	root_ledger_wired;
mach_port_t	root_ledger_paged;
mach_port_t	hal_service_port;

/* ================================================================
 * Discovery modules loaded from /mach_servers/modules/hal/
 * ================================================================ */

#define HAL_MAX_DISCOVERY_MODULES	4

static const struct hal_discovery_ops *discovery[HAL_MAX_DISCOVERY_MODULES + 1];
static int n_discovery;

/* ================================================================
 * Scratch buffer for per-module scan results
 * ================================================================ */

static struct hal_device_info scan_buf[HAL_MAX_DEVICES];

/*
 * How many discovery passes have finished.  The first is the boot scan, whose
 * devices dump_registry() lists; every later one is a rescan, and a device a
 * rescan finds is named where it is found (#597).
 */
static int discovery_runs;

/* ================================================================
 * Discovery pass — run every loaded module, merge into the registry
 * ================================================================ */

void
hal_run_discovery(void)
{
	int m;

	for (m = 0; m < n_discovery; m++) {
		const struct hal_discovery_ops *ops = discovery[m];
		int n, i;
		int new_devs = 0;
		int measured = 0;
		tvalspec_t t0, t1;
		int tk = hal_now(&t0);

		if (ops->init != NULL && ops->init(master_device) < 0) {
			printf("hal: module %s init failed\n", ops->name);
			continue;
		}

		n = ops->scan(scan_buf, HAL_MAX_DEVICES);
		if (n < 0) {
			printf("hal: module %s scan failed\n", ops->name);
			continue;
		}

		for (i = 0; i < n; i++) {
			int rc = hal_registry_add(&scan_buf[i]);
			/*
			 * The region count before the measurement, which drops
			 * a region that decodes nothing from scan_buf while the
			 * registry keeps it at size 0 (#585): the count the
			 * probe wrote to, and the count hal_list_devices shows.
			 */
			unsigned int regions = scan_buf[i].n_bars;

			if (rc != HAL_REGISTRY_ADD_NEW)
				continue;

			/*
			 * 🔴 THE ONE PLACE THE DEVICE IS WRITTEN TO, and it is
			 * downstream of the ONE place that decides a BDF is new
			 * (#427).  Measuring a region moves the device while
			 * the answer is read back, so a rescan that repeated it
			 * would disable a disk in use because a caller asked
			 * whether anything had been plugged in.
			 *
			 * ⚠️ Asked of the registry's copy afterwards rather than
			 * measured before the add: "is this device new" has to
			 * have exactly one answer, and a second site working it
			 * out for itself is a second site that can disagree.
			 */
			if (ops->measure != NULL
			    && ops->measure(&scan_buf[i]) == 0) {
				hal_registry_set_sizes(scan_buf[i].bus,
						       scan_buf[i].slot,
						       scan_buf[i].func,
						       scan_buf[i].bars,
						       scan_buf[i].n_bars);
				/*
				 * Counted only where there was something to
				 * probe: a device with no regions returns 0
				 * without writing a byte, and counting it
				 * made a rescan's phantom read "1 measured"
				 * although nothing had been touched (#597).
				 */
				if (regions > 0)
					measured++;
			}

			/*
			 * 🔴 A bus that did not change has no new device, so
			 * one found by a rescan -- a BDF the registry did not
			 * have, or a known BDF answering with another identity,
			 * which hal_registry_add() replaces and says so -- is
			 * either hardware that changed or a read that answered
			 * about something else.  i386's unserialised
			 * configuration access produced both at -smp 4 (#597),
			 * and the line that reported them gave only a count.
			 */
			if (discovery_runs > 0)
				printf("hal: a rescan put a new device in "
				       "the registry: %02u:%02u.%u "
				       "vendor/device 0x%08x class 0x%08x "
				       "irq %u, %u region(s)\n",
				       scan_buf[i].bus, scan_buf[i].slot,
				       scan_buf[i].func,
				       scan_buf[i].vendor_device,
				       scan_buf[i].class_rev, scan_buf[i].irq,
				       regions);

			/* #173: only fresh devices trigger hal_device_added
			 * — repeated rescans over a stable bus stay quiet. */
			hal_driver_reg_notify_match(&scan_buf[i]);

			/*
			 * #964: and which module of its pool drives it, said
			 * for every device the HAL finds, the boot's and a
			 * rescan's, once: here, where a device is new.
			 */
			hal_module_report(&scan_buf[i]);
			new_devs++;
		}

		/*
		 * 🔑 `measured' is here so that "a rescan does not touch the
		 * device" is a thing the LOG says rather than a thing the code
		 * is believed about (#427).  Every rescan after the first has
		 * to print zero, and there is nowhere else a reader could see
		 * that: a repeated probe restores what it wrote, so the sizes
		 * it produces the second time are identical to the first.  An
		 * effect that leaves no trace needs its cause counted.
		 */
		/*
		 * #1040: and how long it took, the HAL's one loop answering
		 * nothing else meanwhile: a rescan hal_bar asked for held it
		 * past notify_forge_test's 20 s in a loaded boot (#1039).
		 */
		if (tk == 0 && (tk = hal_now(&t1)) == 0)
			printf("hal: module %s scanned %d device(s) "
			       "(%d new, %d measured) in %lld ms (#1040)\n",
			       ops->name, n, new_devs, measured,
			       ((long long)t1.tv_sec - t0.tv_sec) * 1000 +
			       ((long long)t1.tv_nsec - t0.tv_nsec) / 1000000);
		else
			printf("hal: module %s scanned %d device(s) "
			       "(%d new, %d measured), the time not read: 0x%x "
			       "(#1040)\n", ops->name, n, new_devs, measured,
			       (unsigned)tk);
	}
	discovery_runs++;
}

void
hal_discovery_counts(unsigned int *scans, unsigned int *writes)
{
	int m;

	*scans = (unsigned int)discovery_runs;
	*writes = 0;
	for (m = 0; m < n_discovery; m++)
		if (discovery[m]->writes != NULL)
			*writes += discovery[m]->writes();
}

/* ================================================================
 * Debug dump of the populated registry
 * ================================================================ */

static void
dump_registry(void)
{
	static struct hal_device_info snapshot[HAL_MAX_DEVICES];
	int got, i;

	got = hal_registry_copy_all(snapshot, HAL_MAX_DEVICES);
	printf("hal: registry has %d device(s):\n", got);

	for (i = 0; i < got; i++) {
		unsigned int b;

		printf("hal:   %02u:%02u.%u  vendor=0x%08x  "
		       "class=0x%08x  irq=%u  regions=%u\n",
		       snapshot[i].bus, snapshot[i].slot, snapshot[i].func,
		       snapshot[i].vendor_device, snapshot[i].class_rev,
		       snapshot[i].irq, snapshot[i].n_bars);

		/*
		 * #427: and the regions themselves, which nothing printed
		 * before because nothing read them.  A line per region rather
		 * than six raw slot values: the two are different counts, and
		 * printing the slots was part of how "six slots are not six
		 * regions" stayed invisible.
		 */
		for (b = 0; b < snapshot[i].n_bars; b++) {
			const struct pci_bar_region *r = &snapshot[i].bars[b];

			/*
			 * ⚠️ Every flag the decode sets is printed.  The first
			 * version showed I/O and 64-bit and silently dropped
			 * prefetchable -- which the decode had computed and
			 * the record was carrying.  A field shown in part is
			 * how a reader concludes it is absent.
			 */
			printf("hal:       bar%u  %-5s %s base=0x%08x%08x "
			       "size=0x%08x%08x\n",
			       r->slot,
			       (r->flags & PCI_REGION_IO) ? "io"
			         : (r->flags & PCI_REGION_MEM_64) ? "mem64"
			         : "mem32",
			       (r->flags & PCI_REGION_PREFETCH) ? "pf" : "  ",
			       (unsigned int)(r->base >> 32),
			       (unsigned int)(r->base & 0xFFFFFFFFu),
			       (unsigned int)(r->size >> 32),
			       (unsigned int)(r->size & 0xFFFFFFFFu));
		}
	}
}

/* ================================================================
 * MIG demux
 * ================================================================ */

/* #964: the port the name server tells when "/" is mounted, while watched. */
static mach_port_t	disk_watch = MACH_PORT_NULL;

/* #964: the HAL's own port, for its restarts' timers and its reader. */
static mach_port_t	restart_port = MACH_PORT_NULL;

/*
 * #964: the task that sent the request being served, from the message's
 * trailer, which the HAL's receive asks for (URMACH_RCV_SENDER).  A routine
 * that takes a capability verifies it as this task's: a token is good only for
 * the task it was issued to (#747).
 */
uint64_t	hal_request_sender;

static boolean_t
hal_demux(mach_msg_header_t *in, mach_msg_header_t *out)
{
	hal_request_sender = urmach_msg_sender(in);

	/*
	 * #964: a restart's delay is over, or the disk's modules are read (#968).
	 * The HAL alone holds a send right to this port, for threads of its own, so
	 * what arrives on it is theirs.
	 */
	if (MACH_PORT_VALID(restart_port) &&
	    in->msgh_local_port == restart_port) {
		hal_modules_own_message(in);
		((mig_reply_error_t *)out)->RetCode = MIG_NO_REPLY;
		((mig_reply_error_t *)out)->Head.msgh_size =
			sizeof(mig_reply_error_t);
		return TRUE;
	}

	/*
	 * #964: "/" is mounted.  The HAL alone holds this port and gave the name
	 * server the one send-once right to it, so what arrives on it is the
	 * name server's, and comes once: the watch ends with it.  The message
	 * brings a right to the mount's port, which the HAL does not keep.
	 */
	if (MACH_PORT_VALID(disk_watch) && in->msgh_local_port == disk_watch) {
		if (in->msgh_id == NETNAME_NOTIFY_MOUNT_MSID)
			hal_modules_disk_served();
		else
			printf("hal: a message with id %d on the watch of "
			       "\"/\", which is no mount's notification "
			       "(#964)\n", (int)in->msgh_id);
		mach_msg_destroy(in);
		(void)mach_port_move_member(mach_task_self(), disk_watch,
					    MACH_PORT_NULL);
		(void)mach_port_mod_refs(mach_task_self(), disk_watch,
					 MACH_PORT_RIGHT_RECEIVE, -1);
		disk_watch = MACH_PORT_NULL;
		((mig_reply_error_t *)out)->RetCode = MIG_NO_REPLY;
		((mig_reply_error_t *)out)->Head.msgh_size =
			sizeof(mig_reply_error_t);
		return TRUE;
	}

	/*
	 * #981: a dead-name notification is the kernel's, sent through the
	 * send-once right hal_register_driver() made for it.  This port is the
	 * one the HAL checks in as "hal", which any task can look up, and a
	 * message from one of them with this id would make the HAL forget a live
	 * driver and drop a reference to whichever of its rights has the name in
	 * the body.  One the kernel did not send goes on to MIG, which refuses an
	 * id it does not know, to the sender's reply port.
	 */
	if (in->msgh_id == MACH_NOTIFY_DEAD_NAME &&
	    !urmach_notification_from_kernel(in))
		printf("hal: refused a message with a dead-name "
		       "notification's id, which the kernel did not send\n");
	else if (in->msgh_id == MACH_NOTIFY_DEAD_NAME) {
		const mach_dead_name_notification_t *n =
			(const mach_dead_name_notification_t *)in;
		/* #964: a chora's, or a subscribed driver's. */
		if (!hal_chora_dead(n->not_port))
			hal_driver_reg_handle_dead_name(n->not_port);
		((mig_reply_error_t *)out)->RetCode = MIG_NO_REPLY;
		((mig_reply_error_t *)out)->Head.msgh_size =
			sizeof(mig_reply_error_t);
		return TRUE;
	}

	if (hal_server(in, out))
		return TRUE;

	return FALSE;
}

/* ================================================================
 * Main entry point
 * ================================================================ */

int
main(int argc, char **argv)
{
	kern_return_t kr;
	mach_port_t sig = MACH_PORT_NULL;

	kr = bootstrap_ports(bootstrap_port,
			     &host_port, &device_port,
			     &root_ledger_wired, &root_ledger_paged,
			     &security_port);
	if (kr != KERN_SUCCESS)
		_exit(1);

	printf_init(device_port);
	panic_init(host_port);
	master_device = device_port;

	printf("\n=== HAL server ===\n");

	/* #964: the classes its line leaves to others, "--leave CODE"; #965: and those
	 * whose module is in another pool than theirs, "--pool CODE=NAME". */
	{
		int	i;

		for (i = 1; i < argc; i++) {
			if (strcmp(argv[i], "--pool") == 0 && i + 1 < argc) {
				i++;
				if (hal_modules_pool(argv[i]) != 0)
					printf("hal: --pool '%s' is no class and pool: "
					       "0x and two, four or six hex digits, =, "
					       "and a name (#965)\n", argv[i]);
				else
					printf("hal: class and pool %s, by its line "
					       "(#965)\n", argv[i]);
				continue;
			}
			if (strcmp(argv[i], "--leave") != 0 || i + 1 >= argc) {
				printf("hal: '%s' is no option of the HAL's "
				       "(#964)\n", argv[i]);
				continue;
			}
			i++;
			if (hal_modules_leave(argv[i]) != 0)
				printf("hal: --leave '%s' is no class: 0x and "
				       "two, four or six hex digits (#964)\n",
				       argv[i]);
			else
				printf("hal: class %s left to others by its "
				       "line (#964)\n", argv[i]);
		}
	}

	/*
	 * ── The bus is claimed before anything is scanned (#511) ──────────
	 *
	 * 🔴 CONFIGURATION SPACE USED TO ANSWER ANYONE holding the master
	 * device port, so a device was addressed by three integers -- a name
	 * and not a right.  A driver may read its own device's configuration
	 * space because it holds that device's claim; a scanner cannot, and
	 * must not have to, because the devices a scan is for are exactly the
	 * ones nobody has claimed yet.
	 *
	 * 🔑 So the BUS is what this task holds, granted by a manifest that
	 * names PCI devices with no instance.  It is asked for here, before
	 * the first module runs, because everything this server does after
	 * this line reads configuration space.
	 *
	 * ⚠️ A failure is reported and the server carries on.  What follows
	 * will fail loudly and specifically -- a scan that finds nothing says
	 * so -- and stopping here would replace a diagnosis with a silence.
	 */
	{
		struct uros_cap tok;
		kern_return_t   ckr;

		memset(&tok, 0, sizeof(tok));
		ckr = cap_request(RESOURCE_PCI_DEVICE, CAP_MANIFEST_ANY_ID,
				  CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP
				  | CAP_OP_PCI_IRQ, 0, &tok);
		if (ckr != KERN_SUCCESS)
			printf("hal: cap_server would not issue a capability "
			       "for the bus (kr=%d) — configuration space "
			       "will be refused\n", (int)ckr);
		else {
			ckr = device_claim(master_device, DEVICE_BDF_BUS,
					   (char *)&tok, sizeof(tok));
			if (ckr != KERN_SUCCESS)
				printf("hal: the kernel refused this server "
				       "the bus (kr=%d)\n", (int)ckr);
			else
				printf("hal: the bus is this server's — "
				       "configuration space may be scanned\n");
		}
	}

	/* Allocate the service port. */
	kr = mach_port_allocate(mach_task_self(),
		MACH_PORT_RIGHT_RECEIVE, &hal_service_port);
	if (kr != KERN_SUCCESS) {
		printf("hal: service port alloc failed\n");
		return 1;
	}
	kr = mach_port_insert_right(mach_task_self(),
		hal_service_port, hal_service_port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("hal: service port send-right failed\n");
		return 1;
	}

	/* Publish in name_server so driver servers can find us. */
	/* #744: signed with a port only this task holds -- mach_task_self()
	 * gave the name server a send right to this task's port. */
	kr = urmach_netname_signature(&sig);
	if (kr == KERN_SUCCESS)
		kr = netname_check_in(name_server_port, "hal",
				      sig, hal_service_port);
	if (kr != KERN_SUCCESS)
		printf("hal: netname_check_in(\"hal\") failed (kr=%d)\n", kr);
	else
		printf("hal: registered service \"hal\" in name_server\n");

	/* #199 prep: mirror printf to gpu_server's text plane.  No-op
	 * (and harmless) if gpu_server isn't up yet — kernel serial
	 * console keeps working regardless. */
	(void)gpu_console_init("hal");

	/* Load discovery plug-ins from the bootstrap module pool. */
	modload_init("hal");
	n_discovery = modload_load_class("hal", "_discovery_ops",
					 (void **)discovery,
					 HAL_MAX_DISCOVERY_MODULES);
	discovery[n_discovery] = NULL;

	if (n_discovery == 0) {
		printf("hal: no discovery modules loaded — registry will "
		       "be empty\n");
	}

	hal_run_discovery();
	dump_registry();

	/*
	 * #964: two ports of the HAL's own, received beside the service port in
	 * one set: its restarts' timers, and, while some device waits for the
	 * disk's pools, the name server's word that "/" is served.
	 */
	{
		mach_port_t	set = MACH_PORT_NULL, served = hal_service_port;

		restart_port = hal_modules_restart_port();
		disk_watch = hal_modules_disk_watch();
		kr = mach_port_allocate(mach_task_self(),
					MACH_PORT_RIGHT_PORT_SET, &set);
		if (kr == KERN_SUCCESS)
			kr = mach_port_move_member(mach_task_self(),
						   hal_service_port, set);
		if (kr == KERN_SUCCESS && MACH_PORT_VALID(restart_port))
			kr = mach_port_move_member(mach_task_self(),
						   restart_port, set);
		if (kr == KERN_SUCCESS && MACH_PORT_VALID(disk_watch))
			kr = mach_port_move_member(mach_task_self(),
						   disk_watch, set);
		if (kr == KERN_SUCCESS)
			served = set;
		else {
			/* The service port is received alone again. */
			(void)mach_port_move_member(mach_task_self(),
						    hal_service_port,
						    MACH_PORT_NULL);
			printf("hal: no port set (0x%x): no chora is started "
			       "again, and the disk's pools are not read "
			       "(#964)\n", kr);
		}

		printf("hal: init complete, entering message loop\n");

		/* #964: every request with its sender, for the capabilities. */
		mach_msg_server(hal_demux, 8192, served, URMACH_RCV_SENDER);
	}

	printf("hal: mach_msg_server exited unexpectedly\n");
	return 1;
}
