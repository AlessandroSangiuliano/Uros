/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * log_forwarder.h — bootstrap → gpu_server text path (#198).
 *
 * After every `bootstrap.conf` server has come up, bootstrap calls
 * log_forwarder_init(), which brings libgpu_console up and starts the
 * drain thread: it pulls the kernel's log ring (kern/klog.c) through
 * host_get_log and hands it to gpu_server's log surface, fire-and-forget,
 * so that nothing waits on the paint (design doc §11.3 rule 2).  On
 * x86-64 the ring has every task's line as well, and the drain is the one
 * road to that surface (#1103).
 */

#ifndef _BOOTSTRAP_LOG_FORWARDER_H_
#define _BOOTSTRAP_LOG_FORWARDER_H_

#include <stddef.h>

/*
 * Bring up the forwarder.  Returns 0 on success, negative on failure;
 * callers should treat failure as non-fatal (the kernel console is
 * still working and bootstrap can finish without on-screen logs).
 */
int  log_forwarder_init(void);

#endif /* _BOOTSTRAP_LOG_FORWARDER_H_ */
