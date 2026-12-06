/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * bootstrap/log_forwarder.c — kernel printf → gpu_server bridge.
 *
 * The drain pthread (#200): once gpu_console is up, a worker pulls bytes
 * out of the kernel ring buffer (kern/klog.c) via host_get_log_shown, which
 * leaves out what was printed for the log only (#920, #1108), and feeds
 * them to gpu_console.  Without it, the only kernel printf that ever
 * reached the VGA console after #199 was anything bootstrap re-printed
 * itself; panic backtraces and pre-userspace boot output went to serial
 * only.  On x86-64 the ring has every task's line as well, bootstrap's
 * own included, and the drain is the one road to the log's surface; on
 * i386 a task's line takes libgpu_console's printf mirror (#1103).
 *
 * Cadence: 50 ms poll (design doc §11.3 rule 3 — bounded latency
 * from kernel printf to on-screen pixel without burning CPU on an
 * idle ring).  If the drainer ever falls more than 64 KiB behind,
 * the kernel snaps the cursor forward and we lose the gap silently
 * (drop-on-loss — never block printf for a slow viewer).
 */

#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/mach_klog.h>
#include <mach/host_info.h>
#include <mach/thread_switch.h>

#include "log_forwarder.h"
#include "gpu_console.h"

#define KLOG_DRAIN_INTERVAL_MS	50	/* 50 ms — design doc §11.3 rule 3 */

extern kern_return_t thread_switch(mach_port_t thread,
				   int option,
				   mach_msg_timeout_t option_time);

static pthread_t klog_drain_tid;
static int       klog_drain_started;

static void *
klog_drain_thread(void *arg)
{
	natural_t cursor = 0;
	mach_port_t host = mach_host_self();
	klog_data_t buf;

	(void)arg;

	for (;;) {
		mach_msg_type_number_t cnt;
		natural_t next;
		kern_return_t kr;

		/*
		 * #1103: on x86-64 this is the one road a line takes to the
		 * log's surface -- every task's line is in the ring there, and
		 * libgpu_console mirrors nothing (gpu_console_init()); on i386
		 * the ring holds the kernel's lines and the mirror the tasks'.
		 *
		 * And all the ring has, before the wait: one read a turn, 4096
		 * bytes, starting at the ring's beginning, left the surface
		 * seconds behind the boot -- on entry 74 it reached the lines
		 * gpu_test printed only after gpu_test had ended, and a line a
		 * mirror drew at once had scrolled off the screen above them.
		 */
		do {
			cnt = sizeof(buf);
			/* #1108: and without what was printed for the log only,
			 * which the console leaves off the screen too (#920) */
			kr = host_get_log_shown(host, cursor, buf, &cnt, &next);
			if (kr != KERN_SUCCESS || cnt == 0)
				break;
			gpu_console_puts(buf, (size_t)cnt);
			cursor = next;
		} while (cnt == sizeof(buf));
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
			      KLOG_DRAIN_INTERVAL_MS);
	}
	return NULL;
}

int
log_forwarder_init(void)
{
	int rc = gpu_console_init("bootstrap");
	if (rc < 0) {
		printf("log_forwarder: gpu_console_init failed — "
		       "on-screen logging disabled (serial still works)\n");
		return rc;
	}
	/* Sanity-check banner: it reaches the log's surface by the
	 * drain started below -- on i386 by the printf mirror as well,
	 * which is the road of bootstrap's own lines there (#1103). */
	printf("Uros 0.2.1 — userspace text path online.\n");

	/* #200: spawn the kernel ring drain.  Failure is non-fatal: the
	 * serial console keeps every line, and on i386 bootstrap's own
	 * printf still takes the mirror (#1103). */
	if (!klog_drain_started) {
		int err = pthread_create(&klog_drain_tid, NULL,
					 klog_drain_thread, NULL);
		if (err == 0) {
			klog_drain_started = 1;
			printf("log_forwarder: kernel klog drain started\n");
		} else {
			printf("log_forwarder: pthread_create failed (%d) — "
			       "kernel printf will not reach VGA\n", err);
		}
	}
	return 0;
}
