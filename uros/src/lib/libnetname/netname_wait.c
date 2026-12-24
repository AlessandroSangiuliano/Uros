/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * netname_wait() -- wait for a name to be checked in, on the check-in itself
 * (#696), and netname_wait_for(), with a limit (#1153).
 */

#include <mach.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <servers/netname.h>
#include <servers/netname_wait.h>

/*
 * 🔴 ON A FACT, NOT ON A COUNT (#696).  The HAL's name was waited for six
 * ways, and four of them were a count of yields, a deadline or a single look:
 * a count lasts as long as a yield costs, which the accelerator, the host and
 * the kernel decide, and under KVM at four processors irq_claim_test's two
 * hundred yields ran out before the HAL checked in in 19 of 60 boots on
 * 19/11, so its arms past [6] did not run.  The name server sends a
 * notification when a name is checked in, at once when it already is, so a
 * wait on that notification ends on the check-in and on nothing else.
 *
 * ⚠️ On nothing else: a name that is never checked in is waited for as long as
 * the caller lives.  Whether one is coming is known to whoever starts what the
 * bundle holds, not to the name server, and #696 is to say it.
 *
 * 🔑 WITH A LIMIT, STILL ON THE FACT (#1153).  A caller that must say something
 * when nobody checks in waited by hand: for "/" alone hello_server, xfile_test
 * and chora_test did, each in its own way, two of them looking it up every
 * 100 ms.  netname_wait_for() is this wait with a timed receive: the check-in
 * ends it, or the limit does.
 */

/*
 * The wait itself, for a name and for a mount (#964): a receive right only the
 * name server is given a right to, once, by `ask', and the one message on it,
 * which must be the notification `id' with a port.  `timed' is
 * MACH_RCV_TIMEOUT for a wait of at most `limit_ms', or 0 for one without a
 * limit.
 *
 * A limit that runs out needs nothing undone by hand.  The receive right goes
 * as it does after a notification: one that came in between goes with it, and
 * the right it carried; and the name server, whose right to it is then dead,
 * takes the watcher off its list (#1157).
 */
static kern_return_t
wait_on(mach_port_t server, const char *key,
	kern_return_t (*ask)(mach_port_t, const char *, mach_port_t),
	mach_msg_id_t id, mach_msg_option_t timed, mach_msg_timeout_t limit_ms,
	mach_port_t *port)
{
	netname_notify_msg_t	m;
	mach_port_t		recv = MACH_PORT_NULL;
	kern_return_t		kr;

	*port = MACH_PORT_NULL;
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&recv);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = (*ask)(server, key, recv);
	if (kr == KERN_SUCCESS)
		kr = mach_msg(&m.head, MACH_RCV_MSG | timed, 0, sizeof(m), recv,
			      limit_ms, MACH_PORT_NULL);
	if (kr == KERN_SUCCESS) {
		/* Only the name server holds a right to `recv', and once. */
		if (m.head.msgh_id == id &&
		    (m.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0 &&
		    m.body.msgh_descriptor_count == 1 &&
		    m.service.type == MACH_MSG_PORT_DESCRIPTOR)
			*port = m.service.name;
		else {
			mach_msg_destroy(&m.head);
			kr = MIG_BAD_ID;
		}
	}
	(void)mach_port_mod_refs(mach_task_self(), recv,
				 MACH_PORT_RIGHT_RECEIVE, -1);
	return kr;
}

static kern_return_t
ask_name(mach_port_t server, const char *name, mach_port_t recv)
{
	return netname_notify(server, name, recv);
}

static kern_return_t
ask_mount(mach_port_t server, const char *prefix, mach_port_t recv)
{
	return netname_notify_mount(server, prefix, recv);
}

kern_return_t
netname_wait(mach_port_t server, const char *name, mach_port_t *port)
{
	return wait_on(server, name, ask_name, NETNAME_NOTIFY_MSID, 0,
		       MACH_MSG_TIMEOUT_NONE, port);
}

kern_return_t
netname_wait_mount(mach_port_t server, const char *prefix, mach_port_t *port)
{
	return wait_on(server, prefix, ask_mount, NETNAME_NOTIFY_MOUNT_MSID, 0,
		       MACH_MSG_TIMEOUT_NONE, port);
}

kern_return_t
netname_wait_for(mach_port_t server, const char *name, unsigned int limit_ms,
		 mach_port_t *port)
{
	return wait_on(server, name, ask_name, NETNAME_NOTIFY_MSID,
		       MACH_RCV_TIMEOUT, limit_ms, port);
}

kern_return_t
netname_wait_mount_for(mach_port_t server, const char *prefix,
		       unsigned int limit_ms, mach_port_t *port)
{
	return wait_on(server, prefix, ask_mount, NETNAME_NOTIFY_MOUNT_MSID,
		       MACH_RCV_TIMEOUT, limit_ms, port);
}
