/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * netname_wait() -- wait for a name to be checked in with the name server, on
 * the check-in itself and not on a count of tries or a deadline (#696); and
 * netname_wait_for(), the same wait with a limit (#1153).
 */

#ifndef _SERVERS_NETNAME_WAIT_H_
#define _SERVERS_NETNAME_WAIT_H_

#include <mach/kern_return.h>
#include <mach/port.h>

/*
 * Wait until `name' is checked in with the name server `server', and put a
 * send right to the port it names in *port.  It returns at once when the name
 * is already there.  On a failure *port is MACH_PORT_NULL, and the answer is
 * the call's that failed, or MIG_BAD_ID for a notification that was not one.
 *
 * ⚠️ A name never checked in is waited for as long as the caller lives.
 */
extern kern_return_t netname_wait(mach_port_t server, const char *name,
				  mach_port_t *port);

/*
 * #964: the same for a mount: wait until one is checked in at exactly
 * `prefix', and put a send right to its port in *port.  At once when there is
 * one.  The HAL waits for "/" so.
 *
 * ⚠️ A prefix never mounted is waited for as long as the caller lives.
 */
extern kern_return_t netname_wait_mount(mach_port_t server, const char *prefix,
					mach_port_t *port);

/*
 * #1153: the same two waits, at most `limit_ms' milliseconds long, for a
 * caller that has something to say or to do when nobody checks in.  0 asks
 * without waiting: the name server tells a watcher of what it already has
 * before it answers the request, so the notification is there to be taken.
 *
 * MACH_RCV_TIMED_OUT, and *port MACH_PORT_NULL, when the check-in did not come
 * in that time; any other error is the request's.  The name server then takes
 * the watcher off its list, with a line on the console (#1157), and a later
 * check-in tells nobody.  So these are for a wait, or for one question: a
 * program that asks again and again looks the name up.
 */
extern kern_return_t netname_wait_for(mach_port_t server, const char *name,
				      unsigned int limit_ms,
				      mach_port_t *port);
extern kern_return_t netname_wait_mount_for(mach_port_t server,
					    const char *prefix,
					    unsigned int limit_ms,
					    mach_port_t *port);

#endif	/* _SERVERS_NETNAME_WAIT_H_ */
