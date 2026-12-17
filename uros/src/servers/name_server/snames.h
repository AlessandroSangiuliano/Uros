/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * name_server/snames.h -- what netname.c and nprocs.c share (#747).
 */

#ifndef _SNAMES_H_
#define _SNAMES_H_

#include <stdint.h>

/*
 * Who sent the request being served, by the identity the kernel stamped in
 * its trailer: the presenter of a mount's capability (nprocs.c).  Set by
 * snames_demux() around each request; one message loop, one request at a
 * time.
 */
extern uint64_t snames_request_sender;

/*
 * #1157: the port the dead-name requests on its watchers' rights go to, apart
 * from its notification port: a watcher told cancels its request, and the
 * port-deleted notice that brings is one this port expects and the other
 * does not (#995).
 */
#include <mach/port.h>
extern mach_port_t watcher_port;

/* #995: the notifications the name server does not ask for, made as it starts. */
#ifndef NDEBUG
extern void ns_notify_selftest(void);	/* #1037: a development build's */
extern void ns_watcher_selftest(void);	/* #1157: and its watchers' */
#endif

#endif	/* _SNAMES_H_ */
