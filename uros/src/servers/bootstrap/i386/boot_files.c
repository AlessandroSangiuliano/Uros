/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * boot_files.c -- what the bundle does not hold, on i386: read off the boot disk, by the
 * kernel's driver at first and by block_device_server once it serves that disk.  It was in
 * bootstrap.c, for both machines; x86-64 has another answer (x86_64/boot_files.c, #968).
 */

#include "bootstrap.h"

#include <string.h>

#include <mach.h>
#include <mach/message.h>
#include <mach/cap_types.h>
#include <mach/cap_name_hash.h>
#include <device/device.h>
#include <device/device_types.h>
#include <libcap.h>
#include <servers/netname.h>
#include <servers/netname_defs.h>

#include "file_system.h"

/* ================================================================
 * Stage-2 boot path (Issue #185)
 *
 * Once block_device_server has been launched and has published its
 * partition aliases via netname, bootstrap can stop using the in-kernel
 * IDE driver to load the remaining server binaries.  Instead it acquires
 * a capability-authenticated handle on the boot partition through BDS
 * and reads files through that handle for the rest of the boot.
 *
 * Stage 1 (== !stage2_active) keeps using `bootstrap_master_device_port`
 * + the in-kernel IDE driver: same as before this issue.  Stage 2 uses
 * `bds_boot_handle` + `open_file_on_port`.
 * ================================================================ */
static boolean_t   stage2_active = FALSE;
static mach_port_t bds_boot_handle = MACH_PORT_NULL;

/*
 * BOOT_DEV_NAME — driver-agnostic netname of the partition that holds
 * /mach_servers/.  BDS publishes this alongside the driver-specific name
 * (ahci0a / virtio_blk0a), see Issue #184.
 */
#define BOOT_DEV_NAME	"disk0a"

/*
 * How often stage 2 looks up from waiting to ask whether the server that would
 * publish the partition is still alive.  A POLLING PERIOD, not a deadline: the
 * wait ends on a fact and never on elapsed time.  See bootstrap_enter_stage2();
 * cap_server_checked_in() waits for cap_server's slot on the same terms (#412),
 * and since #744 with no period at all: it is woken.
 */
#define STAGE2_POLL_MS	250

/*
 * Strip the leading "/dev/<dev>/" component from a stage-1 path so it
 * can be passed to open_file_on_port(), which expects a path relative
 * to the device root.  Returns NULL if `path` doesn't start with
 * "/dev/<something>/" — caller falls back to stage 1 in that case.
 */
static const char *
strip_dev_prefix(const char *path)
{
	const char *p;

	if (strncmp(path, "/dev/", 5) != 0)
		return NULL;
	p = path + 5;
	while (*p && *p != '/')
		p++;
	if (*p != '/')
		return NULL;
	return p + 1;
}

/*
 * bootstrap_enter_stage2 — block until BDS publishes the boot partition,
 * then acquire a long-lived capability-authenticated handle on it and
 * switch boot_open_file() over to the BDS path.  Called once, right
 * after the server whose symtab_name matches "block_device_server" is
 * started.
 *
 * BDS is still booting at this point and will issue
 * do_bootstrap_get_module RPCs to load its driver modules from the boot
 * filesystem; cap_server is also still answering its first cap_request.
 * Those RPCs are served by bootstrap_service_thread in parallel — the
 * main thread is free to block on synchronous RPCs here.
 *
 * The notify port stays OUTSIDE bootstrap_set so the service thread
 * doesn't race us for the netname notification message.
 */
static void
bootstrap_enter_stage2(struct server *bds)
{
	struct uros_cap	tok;
	char		tok_blob[CAP_TOKEN_MAX];
	security_token_t null_sec = { { 0, 0 } };
	mach_port_t	authed = MACH_PORT_NULL;
	mach_port_t	notify_port = MACH_PORT_NULL;
	mach_port_t	disk_port = MACH_PORT_NULL;
	mach_port_t	ns_port;
	kern_return_t	kr;
	netname_notify_msg_t nmsg;

	if (stage2_active)
		return;

	ns_port = bootstrap_name_server_port();

	/*
	 * libcap's cap_server_port() looks up cap_server via the libmach
	 * global `name_server_port`, which mach_init_ports never populates
	 * for bootstrap (no TASK_BOOTSTRAP_PORT to inherit from).  Wire it
	 * to our own name_server slot so cap_request() and friends reach
	 * cap_server through netname_look_up().
	 */
	if (name_server_port == MACH_PORT_NULL)
		name_server_port = ns_port;

	kr = mach_port_allocate(bootstrap_self,
				MACH_PORT_RIGHT_RECEIVE, &notify_port);
	if (kr != KERN_SUCCESS) {
		printf("%s: stage-2: notify port alloc failed (%d)\n",
		       program_name, kr);
		return;
	}

	BOOTSTRAP_IO_LOCK();
	printf("%s: stage-2: waiting for '%s' to appear via BDS\n",
	       program_name, BOOT_DEV_NAME);
	BOOTSTRAP_IO_UNLOCK();

	kr = netname_notify(ns_port, (char *)BOOT_DEV_NAME, notify_port);
	if (kr != KERN_SUCCESS) {
		printf("%s: stage-2: netname_notify('%s') failed (%d)\n",
		       program_name, BOOT_DEV_NAME, kr);
		(void)mach_port_destroy(bootstrap_self, notify_port);
		return;
	}

	/*
	 * 🔴 WAIT FOR THE PARTITION OR FOR THE SERVER TO DIE — never for a
	 * number of seconds (#520).
	 *
	 * This used to be one MACH_MSG_TIMEOUT_NONE receive.  On i386 that is
	 * harmless: there is always a disk, so the notification always comes.
	 * On x86-64 a boot with no disk is ordinary, the block device server
	 * exits when it finds no partitions, and bootstrap waited here for
	 * ever -- stopping the server loop where it stood.
	 *
	 * 🔑 And the answer is NOT a timeout.  How long the probe takes is a
	 * function of the accelerator and the clock, so a deadline would make
	 * the boot's behaviour depend on CPU speed -- the thing #425 took out
	 * of the harness for the same reason.  What ends the wait is a FACT:
	 * either the partition is published, or the only task that could
	 * publish it is gone.
	 *
	 * The interval below is a polling period and not a verdict.  A live
	 * server that has not published yet is making progress and is waited
	 * for however long it takes.
	 */
	for (;;) {
		kr = mach_msg(&nmsg.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
			      0, sizeof(nmsg), notify_port,
			      STAGE2_POLL_MS, MACH_PORT_NULL);
		if (kr == KERN_SUCCESS)
			break;

		if (kr != MACH_RCV_TIMED_OUT) {
			printf("%s: stage-2: notification recv failed (%d)\n",
			       program_name, kr);
			(void)mach_port_destroy(bootstrap_self, notify_port);
			return;
		}

		if (bds != NULL && (bds->flags & SERVER_DIED_F)) {
			printf("%s: stage-2: block_device_server exited "
			       "without publishing '%s' — there is no disk, "
			       "and on this target there is no third back end "
			       "to fall through to\n",
			       program_name, BOOT_DEV_NAME);
			(void)mach_port_destroy(bootstrap_self, notify_port);
			return;
		}
	}
	disk_port = nmsg.service.name;
	(void)mach_port_destroy(bootstrap_self, notify_port);

	/*
	 * ── The root provisions itself, and there is no paradox in it (#511) ──
	 *
	 * 🔴 THE ONE TASK LEFT ON THE PERMISSIVE PATH WAS THIS ONE.  Everything
	 * bootstrap starts gets a per-task cap port stamped from a manifest in
	 * the bundle; bootstrap shipped no manifest, so libcap fell back to the
	 * well-known cap_server -- which is reachable by any task that looks the
	 * name up, and is therefore authority held by NAME and not by RIGHT.
	 * That is the same sentence #511 makes about the master device port.
	 *
	 * 🔑 Provisioning the root is the same operation with the same argument
	 * shape: cap_provision_task takes the task's port, and this task has
	 * one.  It only has to be done before the answer is needed.
	 *
	 * ⚠️ AND THAT IS WHY IT IS HERE, immediately above the only cap_request
	 * bootstrap makes.  libcap caches whichever server port it resolves on
	 * first use, so provisioning after the request would leave the
	 * well-known port cached for the rest of the boot and make bootstrap.cmf
	 * a policy nobody reads -- worse than no policy, because it looks like
	 * one.
	 *
	 * ⚠️ Best-effort, like the child path.  A boot where cap_server never
	 * came up must still be able to say so through the existing failure
	 * message below rather than stopping here.
	 */
	bootstrap_provision_self();

	kr = cap_request(RESOURCE_BLK_DEVICE,
			 cap_name_hash(BOOT_DEV_NAME),
			 CAP_OP_BLK_READ | CAP_OP_BLK_WRITE,
			 0 /* never expires */,
			 &tok);
	if (kr != KERN_SUCCESS) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: stage-2: cap_request failed (%d) — staying on "
		       "kernel-IDE path\n", program_name, kr);
		BOOTSTRAP_IO_UNLOCK();
		return;
	}
	memcpy(tok_blob, &tok, sizeof(tok));

	kr = device_open_cap(disk_port, MACH_PORT_NULL,
			     D_READ | D_WRITE, null_sec,
			     (char *)BOOT_DEV_NAME,
			     tok_blob, (mach_msg_type_number_t)sizeof(tok),
			     &authed);
	if (kr != KERN_SUCCESS) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: stage-2: device_open_cap failed (%d) — staying on "
		       "kernel-IDE path\n", program_name, kr);
		BOOTSTRAP_IO_UNLOCK();
		return;
	}

	bds_boot_handle = authed;
	stage2_active = TRUE;

	BOOTSTRAP_IO_LOCK();
	printf("%s: stage-2: '%s' acquired (cap=%llu, handle=0x%x) — "
	       "subsequent loads via BDS\n",
	       program_name, BOOT_DEV_NAME,
	       (unsigned long long)tok.cap_id, (unsigned)bds_boot_handle);
	BOOTSTRAP_IO_UNLOCK();
}

/* The bundle has not got it: a path of bootstrap.conf's. */
int
boot_disk_open(const char *path, struct file *fp)
{
	if (stage2_active && bds_boot_handle != MACH_PORT_NULL) {
		const char *rel = strip_dev_prefix(path);
		if (rel != NULL)
			return open_file_on_port(bds_boot_handle, rel, fp);
	}
	return open_file(bootstrap_master_device_port, path, fp);
}

/* And without waiting for anybody, for the thread that answers the servers: by the
 * kernel's driver alone, since who asks may be the one that would serve the disk. */
int
boot_disk_open_now(const char *path, struct file *fp)
{
	return open_file(bootstrap_master_device_port, path, fp);
}

/*
 * Issue #185: once block_device_server has been launched, stop
 * reading further server binaries via the in-kernel IDE driver.
 * bootstrap_enter_stage2() blocks until BDS publishes the boot
 * partition under the stable netname, then mints a long-lived
 * cap-authenticated handle that boot_disk_open() will use for
 * every subsequent load.
 *
 * ⚠️ And only if anything is still to be loaded (#520).  Stage 2
 * exists to serve the servers that come AFTER the block device
 * server; when it is last there is nothing to open through the
 * handle, and entering would be blocking for a capability nobody
 * will use.
 */
void
boot_server_started(struct server *sp, int last)
{
	if (stage2_active || strcmp(sp->symtab_name, "block_device_server") != 0)
		return;
	if (!last)
		bootstrap_enter_stage2(sp);
	else
		printf("%s: stage-2 not entered: nothing follows "
		       "block_device_server, so no load needs the disk\n",
		       program_name);
}

/* What is told of a disk is asked for and waited for on a port of its own, above. */
int
boot_files_demux(mach_msg_header_t *in, mach_msg_header_t *out)
{
	(void)in;
	(void)out;
	return 0;
}
