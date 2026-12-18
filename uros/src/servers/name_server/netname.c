/*
 * Copyright 1991-1998 by Open Software Foundation, Inc. 
 *              All Rights Reserved 
 *  
 * Permission to use, copy, modify, and distribute this software and 
 * its documentation for any purpose and without fee is hereby granted, 
 * provided that the above copyright notice appears in all copies and 
 * that both the copyright notice and this permission notice appear in 
 * supporting documentation. 
 *  
 * OSF DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE 
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS 
 * FOR A PARTICULAR PURPOSE. 
 *  
 * IN NO EVENT SHALL OSF BE LIABLE FOR ANY SPECIAL, INDIRECT, OR 
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM 
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN ACTION OF CONTRACT, 
 * NEGLIGENCE, OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION 
 * WITH THE USE OR PERFORMANCE OF THIS SOFTWARE. 
 */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990 Carnegie Mellon University
 * All Rights Reserved.
 * 
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 * 
 * CARNEGIE MELLON ALLOWS FREE USE OF THIS SOFTWARE IN ITS 
 * CONDITION.  CARNEGIE MELLON DISCLAIMS ANY LIABILITY OF ANY KIND FOR
 * ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 * 
 * Carnegie Mellon requests users of this software to return to
 * 
 *  Software Distribution Coordinator  or  Software.Distribution@CS.CMU.EDU
 *  School of Computer Science
 *  Carnegie Mellon University
 *  Pittsburgh PA 15213-3890
 * 
 * any improvements or extensions that they make and grant Carnegie the
 * rights to redistribute these changes.
 */
/*
 * MkLinux
 */

#include <stdio.h>
#include <string.h>
#define	MACH_INIT_SLOTS		1
#include <mach.h>
#include <mach/urmach_identity.h>	/* #747 */
#include "snames.h"			/* #747 */
#include <mach/message.h>
#include <mach/bootstrap.h>
#include <mach/notify.h>
#include <sa_mach.h>
#include <mach_error.h>

#include "service.h"
#include "netname_server.h"
#include "notify_server.h"

extern void netname_init(void);

char *program = NULL;
boolean_t Debug = FALSE;

mach_port_t notify_port;
mach_port_t watcher_port;	/* #1157: its watchers' dead-name requests */
mach_port_t netname_port;

mach_port_t root_ledger_wired;
mach_port_t root_ledger_paged;
mach_port_t security_port;

static boolean_t snames_demux(mach_msg_header_t *, mach_msg_header_t *);

static void
usage(void)
{
    panic("usage: %s [-d]\n", program);
}

int
main(int argc, char **argv)
{
    mach_port_t pset;
    int i;
    kern_return_t kr;
    mach_port_t host_port;
    mach_port_t device_port;

    /*
     * #488: argv[0], and a fallback, because until #488 there was no argument
     * frame to read it from.
     *
     * This line is where the whole of #488 surfaced: booted as the first task,
     * this server panicked under the name "/mach_servers/bootstrap" -- a
     * constant the kernel wrote into every boot task's frame -- and sent its
     * reader looking for a program that was not running.
     */
    program = (argc > 0 && argv != 0 && argv[0] != 0 && argv[0][0] != '\0')
	      ? argv[0] : (char *) "name_server";

    printf("%s: started, argc %d (#488)\n", program, argc);

    kr = bootstrap_ports(bootstrap_port,
		&host_port,
		&device_port,
		&root_ledger_wired,
		&root_ledger_paged,
		&security_port);
    if (kr != KERN_SUCCESS) {
	panic("%s: bootstrap_ports: %s\n",
		program, mach_error_string(kr));
    }

    printf_init(device_port);
    /*
     * 🔴 AND GIVEN BACK (#511).  That port is bus authority -- configuration
     * space, MMIO, DMA, interrupts -- and this task wanted it to open a
     * console.  See the note above printf_init() in libmach/printf.c.
     */
    (void) mach_port_deallocate(mach_task_self(), device_port);
    panic_init(host_port);

    printf("(name_server): started\n");

    if (argc > 0) {
	for (i = 1; i < argc; i++)
	    if (strcmp(argv[i], "-d") == 0)
		Debug = TRUE;
	    else if (strcmp(argv[i], "--") == 0) {
		i++;
		break;
	    } else if (argv[i][0] == '-')
		usage();
	    else
		break;

	argv += i;
	argc -= i;

	if (argc != 0)
	    usage();
    }

    /* Allocate our notification port. */

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &notify_port);
    if (kr != KERN_SUCCESS) {
	panic("%s: mach_port_allocate: %s\n",
		program, mach_error_string(kr));
    }

    /*
     * #1157: and the port its watchers' rights are watched on.  A watcher is
     * a send-once right a task gave it with netname_notify() or
     * netname_notify_mount(), kept until the name or the mount it waits for
     * is checked in; a task that stops waiting first destroys the port the
     * right is to, and the dead-name notice on this port takes the watcher
     * off.  Apart from notify_port because a watcher told is a right moved
     * out with its request on it, which brings a port-deleted notice: one
     * this port expects, and notify_port's handler says as unasked (#995).
     */
    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &watcher_port);
    if (kr != KERN_SUCCESS) {
	panic("%s: mach_port_allocate: %s\n",
		program, mach_error_string(kr));
    }

    /*
     * #744: asked on this server's own bootstrap port, which names it to
     * bootstrap, and not on the service port every task inherits.  Bootstrap
     * gives the name server's slot only to the name server now, and it gave
     * it to whoever asked first -- after a death of this server, any task.
     */
    kr = service_checkin(bootstrap_port, name_server_port, &netname_port);
    if (kr != KERN_SUCCESS) {
	panic("%s: service_checkin: %s\n",
	      program, mach_error_string(kr));
    }

    /*
     *	Prepare the name service.
     *	The three do_netname_check_in calls will consume user-refs
     *	for their port args, so we have to generate the refs.
     *	Note that mach_task_self() is just a macro;
     *	it doesn't return a ref.
     */

    netname_init();

    kr = mach_port_mod_refs(mach_task_self(), mach_task_self(),
			    MACH_PORT_RIGHT_SEND, 3);
    if (kr != KERN_SUCCESS) {
	panic("%s: mach_port_mod_refs: %s\n",
	      program, mach_error_string(kr));
    }

    kr = mach_port_mod_refs(mach_task_self(), netname_port,
			    MACH_PORT_RIGHT_SEND, 3);
    if (kr != KERN_SUCCESS) {
	panic("%s: mach_port_mod_refs: %s\n",
		program, mach_error_string(kr));
    }

    kr = do_netname_check_in(netname_port, (char *)"NameServer",
			     mach_task_self(), netname_port);
    if (kr != KERN_SUCCESS) {
	panic("%s: netname_check_in: %s\n",
		program, mach_error_string(kr));
    }

    kr = do_netname_check_in(netname_port, (char *)"NMMonitor",
			     mach_task_self(), netname_port);
    if (kr != KERN_SUCCESS) {
	panic("%s: netname_check_in: %s\n",
		program, mach_error_string(kr));
    }

    kr = do_netname_check_in(netname_port, (char *)"NMControl",
			     mach_task_self(), netname_port);
    if (kr != KERN_SUCCESS) {
	panic("%s: netname_check_in: %s\n",
		program, mach_error_string(kr));
    }

    /*
     * 🔴 "cap_server" IS PUBLISHED HERE, BEFORE ANYONE ELSE CAN ASK (#744).
     *
     * The name was cap_server's to check in when it got round to it, and a
     * name nobody holds goes to whoever asks first: six tasks start before
     * cap_server in the x86-64 bundle.  Its port is the registered port in
     * CAP_SERVER_SLOT, which bootstrap made and gives only to cap_server, so
     * the name can say which port it is from the start -- and nothing reaches
     * this server before it serves, since what arrives before the slot is
     * taken is bootstrap's and what arrives after waits until the loop below.
     * Signed as this server's own names are, and like them refused to anyone
     * else; a request to the port waits in its queue until cap_server takes
     * the receive right.
     */
    if (MACH_PORT_VALID(urmach_cap_server_port)) {
	kr = mach_port_mod_refs(mach_task_self(), mach_task_self(),
				MACH_PORT_RIGHT_SEND, 1);
	if (kr == KERN_SUCCESS)
	    kr = mach_port_mod_refs(mach_task_self(), urmach_cap_server_port,
				    MACH_PORT_RIGHT_SEND, 1);
	if (kr == KERN_SUCCESS)
	    kr = do_netname_check_in(netname_port, (char *)"cap_server",
				     mach_task_self(), urmach_cap_server_port);
	if (kr != KERN_SUCCESS) {
	    panic("%s: netname_check_in(cap_server): %s\n",
		  program, mach_error_string(kr));
	}
    }

    /* Prepare our port set. */

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_PORT_SET, &pset);
    if (kr != KERN_SUCCESS) {
	panic("%s: mach_port_allocate: %s\n",
		program, mach_error_string(kr));
    }

    kr = mach_port_move_member(mach_task_self(), netname_port, pset);
    if (kr != KERN_SUCCESS) {
	panic("%s: mach_port_move_member: %s\n",
		program, mach_error_string(kr));
    }

    kr = mach_port_move_member(mach_task_self(), notify_port, pset);
    if (kr != KERN_SUCCESS) {
	panic("%s: mach_port_move_member: %s\n",
		program, mach_error_string(kr));
    }

    kr = mach_port_move_member(mach_task_self(), watcher_port, pset);
    if (kr != KERN_SUCCESS) {
	panic("%s: mach_port_move_member: %s\n",
		program, mach_error_string(kr));
    }

    /*
     * #995: the notifications it does not ask for, made on its notification
     * port now that the port is in the set: the service loop below takes
     * them, before any request.  #1037: a development build's only.
     * #1157: and the four ways a watcher ends, on its watchers' port.
     */
#ifndef NDEBUG
    ns_notify_selftest();
    ns_watcher_selftest();
#endif

    /*
     * Let the bootstrap know we are finished.
     */
    (void)bootstrap_completed(bootstrap_port, mach_task_self());

    /*
     * Enter service loop.
     *
     * 🔴 AS LARGE AS THE LARGEST REQUEST AND THE LARGEST REPLY EITHER
     * SUBSYSTEM HAS, AS MIG SIZED THEM, AND NOT A NUMBER WRITTEN HERE (#716).
     * It was 256, and a request larger than the buffer is destroyed by the
     * kernel unread (MACH_RCV_TOO_LARGE), its reply right with it: the client
     * is told MIG_SERVER_DIED by a server that is alive.  netname_look_up_mount
     * takes a path of up to NETNAME_PATH_MAX, so a long path met it already;
     * a mount's check-in, which carries its capability, met it every time.
     *
     * ⚠️ _MAX_MESSAGE and not maxsize, which is a subsystem's largest reply
     * only: the kernel sizes reply buffers by it.  _MAX_MESSAGE is the
     * larger of the largest request and the largest reply, and
     * mach_msg_server() adds the room for the trailer.
     */
    kr = mach_msg_server(snames_demux,
			 do_netname_subsystem_MAX_MESSAGE >
			 do_notify_subsystem_MAX_MESSAGE ?
			 do_netname_subsystem_MAX_MESSAGE :
			 do_notify_subsystem_MAX_MESSAGE,
			 pset, URMACH_RCV_SENDER);	/* #747: who asks */
    panic("%s: mach_msg_server: %s\n",
	    program, mach_error_string(kr));
    return(1);
}

uint64_t snames_request_sender;

static boolean_t
snames_demux(mach_msg_header_t *request, mach_msg_header_t *reply)
{
    /* #747: who sent it, for a mount's capability it may carry. */
    snames_request_sender = urmach_msg_sender(request);
    if (request->msgh_local_port == netname_port)
	return netname_server(request, reply);
    else if (request->msgh_local_port == notify_port ||
	     request->msgh_local_port == watcher_port)	/* #1157 */
	return notify_server(request, reply);
    panic("%s: snames_demux: port = %x\n",
	  program, request->msgh_local_port);
    return (boolean_t)FALSE;
}
