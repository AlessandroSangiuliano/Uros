/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * gpu_server/main.c — Task entry point and MIG dispatch loop.
 *
 * Boot sequence:
 *   1. bootstrap_ports  — fetch host_port, device_port, ledgers, security_port
 *   2. printf_init      — open the kernel console for our own diagnostics
 *      (this is the *bootstrap* console; once gpu_server is up the kernel
 *      VGA console will be retired in #199)
 *   3. allocate the service port + a SEND right
 *   4. publish "gpu" in name_server so clients can find us
 *   5. core init + module discovery (static-list in 0.1.0; libdl in #162)
 *   6. enter mach_msg_server with the MIG demux
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/bootstrap.h>
#include <mach/mach_port.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <mach/notify.h>
#include <mach/thread_switch.h>	/* the bounded HAL wait (#511) */
#include <sa_mach.h>
#include <servers/netname.h>
#include <servers/netname_wait.h>	/* the HAL's check-in, on x86-64 (#1108) */
#include <device/device.h>
#include <stdio.h>
#include <string.h>
#include "gpu_server.h"
#include <mach/urmach_identity.h>	/* #747 */
#include "modload.h"
#include "libcap.h"
#include "cap_revoke_server.h"

/* ================================================================
 * Global ports
 * ================================================================ */

mach_port_t	gpu_host_port;
mach_port_t	gpu_device_port;
mach_port_t	gpu_security_port;
mach_port_t	gpu_root_ledger_wired;
mach_port_t	gpu_root_ledger_paged;
mach_port_t	gpu_service_port;
mach_port_t	gpu_notify_port;	/* #970: drivers' deaths, said by the kernel */
static mach_port_t gpu_port_set;
static mach_port_t gpu_cap_revoke_port;
#if !defined(__x86_64__)
static mach_port_t gpu_iopl_port;	/* #201: port-I/O privilege for VGA CRTC */
#endif

/* ================================================================
 * cap_revoke_notify — server-side handler invoked when cap_server
 * fans out a revocation event we subscribed to (#183).
 *
 * In 0.1.0 gpu_server holds no per-client state we need to tear
 * down: gpu_device_open is a no-op handshake and bo_alloc /
 * context_create still return KERN_FAILURE.  We log the event so
 * the wiring is observable; once those ops become real (post-0.2)
 * this is where bo handles / context rings get released by cap_id.
 * ================================================================ */

kern_return_t
cap_revoke_notify(mach_port_t notify_port, uint64_t cap_id)
{
	unsigned int freed;

	(void)notify_port;

	/* #202: walk the per-cap handle table and tear down every row
	 * the revoked cap had open.  When bo_alloc / context_create
	 * become real (post-0.2) the row carries those resources too
	 * and they get released here. */
	freed = gpu_core_handle_revoke(cap_id);
	/* #204: and the handles opened with it, their tokens asked again. */
	gpu_port_handle_notice(cap_id);
	/* #990: said only when it released something.  cap_server tells
	 * every subscriber of every revocation, and a line for each id this
	 * server holds nothing of is a line for nothing. */
	if (freed > 0)
		printf("gpu_server: cap_revoke_notify cap=%llu (%u handle%s "
		       "released)\n",
		       (unsigned long long)cap_id, freed, freed == 1 ? "" : "s");
	return KERN_SUCCESS;
}

/* ================================================================
 * MIG demux
 *
 * Plain pass-through to the generated dispatcher.  When #197 wires
 * up cap_subscribe_revoke, the dead-name notification handler from
 * hal_server gets ported here too.
 * ================================================================ */

uint64_t gpu_request_sender;

static boolean_t
gpu_demux(mach_msg_header_t *in, mach_msg_header_t *out)
{
	/* #747: who sent it, for a token it may carry. */
	gpu_request_sender = urmach_msg_sender(in);

	/*
	 * #970: a display driver's port died -- a module asked the kernel for
	 * the dead-name notification on gpu_notify_port -- and the worker is to
	 * make the display the module's again.  Only the kernel's (#981); the
	 * notification's own reference to the dead name is given back here, the
	 * module's when it lets the session go.
	 */
	if (in->msgh_id == MACH_NOTIFY_DEAD_NAME &&
	    MACH_PORT_VALID(gpu_notify_port) &&
	    in->msgh_local_port == gpu_notify_port) {
		if (urmach_notification_from_kernel(in)) {
			const mach_dead_name_notification_t *n =
				(const mach_dead_name_notification_t *)in;

			(void)mach_port_deallocate(mach_task_self(),
						   n->not_port);
			gpu_text_render_refresh();
		}
		((mig_reply_error_t *)out)->RetCode = MIG_NO_REPLY;
		((mig_reply_error_t *)out)->Head.msgh_size =
			sizeof(mig_reply_error_t);
		return TRUE;
	}

	/* #204: a handle's last send right gone, the handle with it. */
	if (gpu_port_handle_no_senders(in, out))
		return TRUE;

	if (gpu_server_server(in, out))
		return TRUE;

	if (cap_revoke_server(in, out))
		return TRUE;

	return FALSE;
}

/* #204: a handle's port, served with the rest (handle.c). */
kern_return_t
gpu_port_set_add(mach_port_t port)
{
	return mach_port_move_member(mach_task_self(), port, gpu_port_set);
}

/* ================================================================
 * Service-port bring-up
 * ================================================================ */

static int
publish_service_port(void)
{
	kern_return_t kr;
	mach_port_t sig = MACH_PORT_NULL;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_PORT_SET, &gpu_port_set);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: port set alloc failed (kr=%d)\n", kr);
		return -1;
	}

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &gpu_service_port);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: service port alloc failed (kr=%d)\n", kr);
		return -1;
	}
	(void)mach_port_move_member(mach_task_self(),
				    gpu_service_port, gpu_port_set);

	/*
	 * #970: where the kernel says a display driver's port died, for a
	 * module that asks it to (modules/display.c).  In the set, and in no
	 * name server: only the kernel's send-once rights reach it.
	 */
	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &gpu_notify_port);
	if (kr == KERN_SUCCESS)
		kr = mach_port_move_member(mach_task_self(),
					   gpu_notify_port, gpu_port_set);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: no port for drivers' deaths (kr=%d): a "
		       "driver started again is not drawn on again\n", kr);
		gpu_notify_port = MACH_PORT_NULL;
	}

	kr = mach_port_insert_right(mach_task_self(),
		gpu_service_port, gpu_service_port,
		MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: service port send-right failed (kr=%d)\n", kr);
		return -1;
	}

	/* Bump the message queue to MACH_PORT_QLIMIT_MAX (16) — every task
	 * that links libgpu_console mirrors its printf onto this port via
	 * a fire-and-forget simpleroutine, and the 5-slot default fills up
	 * under bench bursts (~30 tasks, all printf'ing).  When the queue
	 * is full the sender blocks on mach_msg(MACH_MSG_TIMEOUT_NONE) and
	 * the bench output appears to "stop" mid-run.  Pair with the
	 * libgpu_console drop-on-full path so the mirror degrades rather
	 * than stalls the caller. */
	{
		mach_port_limits_t lim;
		lim.mpl_qlimit = MACH_PORT_QLIMIT_MAX;
		(void)mach_port_set_attributes(mach_task_self(),
					       gpu_service_port,
					       MACH_PORT_LIMITS_INFO,
					       (mach_port_info_t)&lim,
					       MACH_PORT_LIMITS_INFO_COUNT);
	}

	/* #744: signed with a port only this task holds -- mach_task_self()
	 * gave the name server a send right to this task's port. */
	kr = urmach_netname_signature(&sig);
	if (kr == KERN_SUCCESS)
		kr = netname_check_in(name_server_port, "gpu",
				      sig, gpu_service_port);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: netname_check_in(\"gpu\") failed (kr=%d)\n",
		       kr);
		/* Non-fatal: stand-alone tests still want the dispatch loop. */
	} else {
		printf("gpu_server: registered service \"gpu\" in name_server\n");
	}
	return 0;
}

/* ================================================================
 * cap_server back-channel subscription (#183 / #197)
 *
 * Allocate a notify port, drop it in the main port set so
 * cap_revoke_notify messages flow through gpu_demux alongside
 * gpu_server.defs RPCs, then ask cap_server to fire on it.
 * ================================================================ */

static void
subscribe_to_cap_revoke(void)
{
	kern_return_t kr;
	mach_port_t   send;

	kr = mach_port_allocate(mach_task_self(),
		MACH_PORT_RIGHT_RECEIVE, &gpu_cap_revoke_port);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: cap_revoke port alloc failed (kr=%d)\n",
		       kr);
		return;
	}
	(void)mach_port_move_member(mach_task_self(),
				    gpu_cap_revoke_port, gpu_port_set);

	kr = mach_port_insert_right(mach_task_self(),
		gpu_cap_revoke_port, gpu_cap_revoke_port,
		MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: cap_revoke send-right failed (kr=%d)\n",
		       kr);
		return;
	}
	send = gpu_cap_revoke_port;

	kr = cap_subscribe_revoke(send);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: cap_subscribe_revoke failed (kr=%d) — "
		       "revocation back-channel disabled\n", (int)kr);
		return;
	}
	printf("gpu_server: subscribed to cap_revoke_notify (port=0x%x)\n",
	       (unsigned)gpu_cap_revoke_port);
}

#if defined(__x86_64__)
/* ================================================================
 * The HAL handle for discovery, on x86-64 (#1108)
 *
 * 🔴 ON THE HAL'S CHECK-IN, NOT ON A COUNT (#696).  i386's bounded wait
 * below was this one too: two hundred depressed yields, which last as
 * long as a yield costs -- and under KVM at four and six processors, with
 * the HAL starting on another one, a yield costs nothing.  In the merge
 * test of #1108's union (06/12, run 47682576913) they ran out before the
 * HAL checked in, in 8 boots: gpu_server named no display, bootfb took
 * the screen from the console, and nothing drew on it again.
 * netname_wait() ends on the check-in and on nothing else.
 *
 * 🔑 THE NAME IS COMING.  netname_wait() waits as long as its caller
 * lives, and the bound's reason -- a boot without the HAL must not hang
 * here -- holds of no x86-64 bundle: each list that holds gpu_server
 * starts the HAL before it (servers/bootstrap/CMakeLists.txt).  And the
 * HAL checks its name in before it discovers anything: what it is asked
 * before its discovery is over is answered after, the HAL entering its
 * message loop only then.
 *
 * Said when the HAL was not there yet, as block_device_server says its
 * own wait (#460): a boot shows whether the wait was asked
 * (1108-widen-gpu-server-before-the-hal makes sure it is).
 * ================================================================ */

static mach_port_t
wait_for_hal(void)
{
	mach_port_t	hal_port = MACH_PORT_NULL;
	kern_return_t	kr;

	if (netname_look_up(name_server_port, "", "hal", &hal_port) ==
	    KERN_SUCCESS)
		return hal_port;
	printf("gpu_server: the HAL has not checked in yet, so its check-in "
	       "is waited for (#1108)\n");
	kr = netname_wait(name_server_port, "hal", &hal_port);
	if (kr != KERN_SUCCESS) {
		printf("gpu_server: the HAL's check-in could not be waited for "
		       "(0x%x), so no display device can be named\n", kr);
		return MACH_PORT_NULL;
	}
	return hal_port;
}
#else
/* ================================================================
 * The HAL handle for discovery
 *
 * 🔴 THIS WAS ONE LOOKUP AND NO WAIT, and the comment that stood here
 * said why: "the only display is legacy VGA which the vga module probes
 * without HAL".  Once the kernel began asking whose device a physical
 * range is (#511), the vga module needs the HAL to tell it which device
 * it is driving -- and a single lookup loses to the HAL's own startup.
 * Measured, not guessed: gpu_server printed "HAL not available", the HAL
 * registered its name three lines later, and the module failed to attach
 * for want of a device the machine had.
 *
 * 🔑 A BOUNDED WAIT AND NOT A LOOP, for the reason bootstrap's
 * provisioning wait gives: a boot where the HAL genuinely is not there
 * must reach the same place it reached before rather than hanging.  The
 * count is yields, not seconds -- what is being waited for is a task
 * getting to run, and how long that takes is the scheduler's business.
 * ================================================================ */

#define GPU_HAL_WAIT_TRIES	200

static mach_port_t
lookup_hal_optional(void)
{
	mach_port_t hal_port = MACH_PORT_NULL;
	int tries;

	for (tries = 0; tries < GPU_HAL_WAIT_TRIES; tries++) {
		if (netname_look_up(name_server_port, "", "hal", &hal_port)
		    == KERN_SUCCESS)
			return hal_port;

		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1);
	}
	return MACH_PORT_NULL;
}
#endif

/* ================================================================
 * Main entry point
 * ================================================================ */

int
main(int argc, char **argv)
{
	kern_return_t kr;
	mach_port_t   hal_port;

	(void)argc;
	(void)argv;

	kr = bootstrap_ports(bootstrap_port,
			     &gpu_host_port, &gpu_device_port,
			     &gpu_root_ledger_wired, &gpu_root_ledger_paged,
			     &gpu_security_port);
	if (kr != KERN_SUCCESS)
		_exit(1);

	printf_init(gpu_device_port);
	panic_init(gpu_host_port);

	printf("\n=== gpu_server (skeleton, #194) ===\n");

	if (publish_service_port() < 0)
		return 1;

	if (gpu_core_init() < 0) {
		printf("gpu_server: core init failed\n");
		return 1;
	}

#if defined(__x86_64__)
	/*
	 * #970: on x86-64 the display is reached through the module of chora
	 * that drives it (modules/display.c, display.defs), and nothing of the
	 * GPU's is mapped here: no port I/O, and nothing loaded from the gpu
	 * pool, which is chora's -- bootfb.so exports chora's table, not this
	 * one.
	 */
	{
		const gpu_module_ops_t *modules[2] = { &display_module_ops, NULL };

		hal_port = wait_for_hal();
		gpu_core_run_discovery(modules, 1, hal_port);
	}
#else
	/* #201: grant port-I/O privilege so the VGA module can program the
	 * CRTC cursor location registers (0x3D4/0x3D5) via outb.  Same
	 * pattern as char_server: holding the send right returned by
	 * device_open("iopl") is enough — the kernel's #GP emulator checks
	 * this task as a privileged port-I/O caller. */
	{
		security_token_t tok = { { 0, 0 } };
		kern_return_t kr2;

		kr2 = device_open(gpu_device_port, MACH_PORT_NULL, 0, tok,
				  "iopl", &gpu_iopl_port);
		if (kr2 != KERN_SUCCESS)
			printf("gpu_server: device_open(\"iopl\") failed "
			       "(kr=%d) — VGA cursor sync disabled\n",
			       (int)kr2);
	}

	/* Load back-end modules from /mach_servers/modules/gpu/ via
	 * libmodload.  Same machinery block_device_server (#161) and
	 * hal_server use: each .so exports `<basename>_module_ops` of
	 * type `gpu_module_ops_t` and is dlopen'd into our address
	 * space, with host-side symbols (`gpu_device_port`,
	 * `device_mmio_map`, `printf`, ...) resolved via the
	 * `--export-dynamic` symtab. */
	{
		const gpu_module_ops_t *modules[GPU_MAX_MODULES + 1];
		int n_modules;

		modload_init("gpu");
		n_modules = modload_load_class("gpu", "_module_ops",
					       (void **)modules,
					       GPU_MAX_MODULES);
		modules[n_modules] = NULL;

		hal_port = lookup_hal_optional();
		if (hal_port == MACH_PORT_NULL)
			printf("gpu_server: HAL not available "
			       "(legacy-VGA-only mode)\n");
		else
			printf("gpu_server: HAL port=0x%x\n",
			       (unsigned int)hal_port);

		gpu_core_run_discovery(modules, (unsigned int)n_modules,
				       hal_port);
	}

#endif

	/* Start the text rendering worker.  Must come AFTER discovery
	 * so the worker sees an attached module on its first dequeue;
	 * before mach_msg_server so any startup chatter from
	 * bootstrap_completed routes through the queue. */
	if (gpu_text_render_init() < 0)
		printf("gpu_server: text_render init failed — text path "
		       "will run inline on the dispatch thread\n");

	subscribe_to_cap_revoke();

	bootstrap_completed(bootstrap_port, mach_task_self());
	printf("gpu_server: init complete, entering message loop\n");

	mach_msg_server(gpu_demux, 8192, gpu_port_set,
			URMACH_RCV_SENDER);	/* #747: who asks */

	printf("gpu_server: mach_msg_server exited unexpectedly\n");
	return 1;
}
