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
 * MkLinux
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

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <mach.h>
#include <mach/message.h>
#include <mach/notify.h>
#include <mach/mach_traps.h>	/* #716: urmach_cap_verify */
#include <mach/cap_types.h>	/* #716: a mount's capability */
#include <sa_mach.h>
#include <mach_error.h>

#include <servers/netname_defs.h>
#include "netname_server.h"
#include "notify_server.h"
#include "snames.h"			/* #747: snames_request_sender */

extern void netname_init(void);

extern boolean_t Debug;
extern char *program;

extern mach_port_t notify_port;
extern mach_port_t netname_port;

typedef struct port_record {
    struct port_record *next;
    mach_port_t port;
    mach_port_urefs_t urefs;
} *port_record_t;

static port_record_t ports;

#define	MAX_UREFS	1000	/* max urefs we will hold for a port */
#define MORE_UREFS	1000	/* when we need urefs, how many to make */

static void
add_reference(mach_port_t port)
{
    port_record_t this, *last;
    mach_port_t previous;
    kern_return_t kr;

    if (!MACH_PORT_VALID(port))
	return;

    for (last = &ports, this = ports;
	 this != NULL;
	 last = &this->next, this = *last)
	if (this->port == port) {
	    /* we already know about this port */

	    if (++this->urefs > MAX_UREFS) {
		kr = mach_port_mod_refs(mach_task_self(), port,
					MACH_PORT_RIGHT_SEND, 1 - this->urefs);
		if (kr == KERN_SUCCESS)
		    this->urefs = 1;
		else if (kr == KERN_INVALID_RIGHT)
		    ; /* port is a dead name now */
		else {
		    panic("%s: add_reference: mach_port_mod_refs: %s\n",
			    program, mach_error_string(kr));
		}
	    }

	    /* remove the record and move it to the front */

	    *last = this->next;
	    goto insert;
	}

    /* we haven't seen this port before */

    this = (port_record_t) malloc(sizeof *this);
    this->port = port;
    this->urefs = 1;

    kr = mach_port_request_notification(mach_task_self(), port,
					MACH_NOTIFY_DEAD_NAME, TRUE,
					notify_port,
					MACH_MSG_TYPE_MAKE_SEND_ONCE,
					&previous);
    if ((kr != KERN_SUCCESS) || (previous != MACH_PORT_NULL)) {
	panic("%s: mach_port_request_notification: %s\n",
	      program, mach_error_string(kr));
    }

  insert:
    this->next = ports;
    ports = this;
}

static void
sub_reference(mach_port_t port)
{
    port_record_t this, *last;
    kern_return_t kr;

    if (!MACH_PORT_VALID(port))
	return;

    /* we must know about this port */

    for (last = &ports, this = ports;
	 this != NULL;
	 last = &this->next, this = *last)
	if (this->port == port)
	    break;

    /*
     * #574: and if it does not, it says so.  It was a mount whose server had
     * died: the dead-name notification took the port record and left the
     * mount, and the next look-up of the mount read this->next at address 0.
     * The mount goes with its server now; a record that outlives its port is
     * still a defect, and it is named here rather than read through.
     */
    if (this == NULL)
	panic("%s: sub_reference: port %x is in a record and not in the "
	      "port list (#574)\n", program, port);

    /* move it to the front */

    *last = this->next;
    this->next = ports;
    ports = this;

    /* make more user-references if we don't have enough */

    if (this->urefs == 1) {
	kr = mach_port_mod_refs(mach_task_self(), port,
				MACH_PORT_RIGHT_SEND, MORE_UREFS);
	if (kr == KERN_INVALID_RIGHT)
	    kr = mach_port_mod_refs(mach_task_self(), port,
				    MACH_PORT_RIGHT_DEAD_NAME, MORE_UREFS);
	if (kr != KERN_SUCCESS) {
	    panic("%s: mach_port_mod_refs: %s\n",
		  program, mach_error_string(kr));
	}

	this->urefs += MORE_UREFS;
    }

    this->urefs--;
}

static void
remove_port(mach_port_t port)
{
    port_record_t this, *last;
    kern_return_t kr;

    /* we must know about this port */

    for (last = &ports, this = ports;
	 this != NULL;
	 last = &this->next, this = *last)
	if (this->port == port)
	    break;

    /* deallocate the dead name */

    kr = mach_port_mod_refs(mach_task_self(), port,
			    MACH_PORT_RIGHT_DEAD_NAME, - this->urefs - 1);
    if (kr != KERN_SUCCESS) {
	panic("%s: mach_port_mod_refs: %s\n",
	      program, mach_error_string(kr));
    }

    /* remove the record */

    *last = this->next;
    free((char *) this);
}

/*
 *  We use a simple self-organizing list to keep track of
 *  registered ports.
 */

typedef struct name_record {
    struct name_record *next;
    netname_name_t key;
    mach_port_t name, sig;
} *name_record_t;

static name_record_t list;

/*
 * Watchers waiting for a service name to appear.
 * One-shot: removed after notification is sent.
 */
typedef struct watcher_record {
    struct watcher_record *next;
    netname_name_t key;
    mach_port_t notify;		/* send-once right */
} *watcher_record_t;

static watcher_record_t watchers;

/*
 * #964: and watchers waiting for a mount at a prefix (netname_notify_mount()),
 * on the same terms: one-shot, sent the mount's port when it is checked in.
 */
static watcher_record_t mount_watchers;

/*
 * 🔴 A WATCHER'S RIGHT IS WATCHED (#1157).
 *
 * A watcher is a send-once right a task gave with netname_notify() or
 * netname_notify_mount(), kept until the name or the mount it waits for is
 * checked in, and nothing watched it.  A task that stopped waiting first -- a
 * bounded wait run out, as netname_wait_for()'s does (#1153), or its death --
 * destroyed the port the right is to, and left the right a dead name here,
 * with its record, for as long as the name server runs.  A check-in after that
 * sent the notice to the dead name: a dead name is no destination, so the send
 * was refused without taking the right, and the record was freed and the name
 * was not.
 *
 * Now each watcher's right has a dead-name request on it, to watcher_port, as
 * add_reference() puts one on every port it records, and its notice takes the
 * watcher off (watcher_gone()).  Asked with sync, so that a right already
 * dead when it is kept brings its notice at once.  A request that could not be
 * made is said, and the watcher kept unwatched, as before.
 */
static void
watch_watcher(mach_port_t notify, const char *key)
{
    mach_port_t previous = MACH_PORT_NULL;
    kern_return_t kr;

    kr = mach_port_request_notification(mach_task_self(), notify,
					MACH_NOTIFY_DEAD_NAME, TRUE,
					watcher_port,
					MACH_MSG_TYPE_MAKE_SEND_ONCE,
					&previous);
    if (kr != KERN_SUCCESS)
	printf("%s: the watcher of \"%.40s\" could not be watched (0x%x): it "
	       "is kept unwatched (#1157)\n", program, key, kr);
    /* None was on it: a send-once right is given here once, and moved on. */
    if (MACH_PORT_VALID(previous))
	(void)mach_port_deallocate(mach_task_self(), previous);
}

static void netname_remove(mach_port_t name);

/*
 * #968: whether whoever had `port' has let go of it for good.
 *
 * 🔑 A RECORD OF A PORT THAT IS DEAD IS NOBODY'S, and is taken for none.  The
 * kernel's notice of the death takes it out, and comes behind the requests that
 * were sent before it: a driver that was started in the place of one that died
 * was refused the names that it had, as another's, and whoever looked one up was
 * given a dead right for an answer.
 */
static boolean_t
has_died(mach_port_t port)
{
    mach_port_type_t type = 0;

    return mach_port_type(mach_task_self(), port, &type) == KERN_SUCCESS &&
	   (type & MACH_PORT_TYPE_DEAD_NAME) != 0;
}

static boolean_t
netname_find(netname_name_in_t key, name_record_t *thisp, name_record_t **prevp)
{
    register name_record_t *prev, this;

    for (this = *(prev = &list);
	 this != NULL;
	 this = *(prev = &this->next))
	if (strcmp(this->key, key) == 0) {
	    mach_port_t dead = has_died(this->name) ? this->name :
			       has_died(this->sig) ? this->sig : MACH_PORT_NULL;

	    if (dead != MACH_PORT_NULL) {
		netname_remove(dead);
		return FALSE;
	    }
	    *thisp = this;
	    *prevp = prev;
	    return TRUE;
	}

    return FALSE;
}

void
netname_init(void)
{
    list = NULL;
    ports = NULL;
}

static void
netname_remove(mach_port_t name)
{
    register name_record_t *prev, this;

    if (Debug)
	printf("%s: netname_remove(%x)\n",
	       program, name);

    prev = &list;
    this = list;

    while (this != NULL)
	if ((this->name == name) ||
	    (this->sig == name)) {
	    register name_record_t last = this;

	    /* #574: what a server's death takes out of the registry, said. */
	    printf("%s: \"%.80s\" is gone with the port it named or was "
		   "signed by\n", program, last->key);
	    this = *prev = this->next;
	    free(last);
	} else
	    this = *(prev = &this->next);
}

/*
 * Send a one-shot notification to a watcher with the service port, a name's
 * (NETNAME_NOTIFY_MSID) or a mount's (NETNAME_NOTIFY_MOUNT_MSID, #964).
 * The notify port is a send-once right; it is consumed by the send.
 */
static void
notify_watcher_with(mach_port_t notify, mach_port_t service_port,
		    mach_msg_id_t id)
{
    netname_notify_msg_t msg;
    kern_return_t kr;

    memset(&msg, 0, sizeof(msg));
    msg.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) |
			 MACH_MSGH_BITS_COMPLEX;
    msg.head.msgh_size = sizeof(msg) - sizeof(mach_msg_trailer_t);
    msg.head.msgh_remote_port = notify;
    msg.head.msgh_local_port = MACH_PORT_NULL;
    msg.head.msgh_id = id;

    msg.body.msgh_descriptor_count = 1;

    msg.service.name = service_port;
    msg.service.disposition = MACH_MSG_TYPE_COPY_SEND;
    msg.service.type = MACH_MSG_PORT_DESCRIPTOR;

    kr = mach_msg(&msg.head, MACH_SEND_MSG,
		  sizeof(msg) - sizeof(mach_msg_trailer_t),
		  0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS && Debug)
	printf("%s: notify_watcher: mach_msg: %s\n",
	       program, mach_error_string(kr));

    /*
     * #1157: a watcher told after it had stopped waiting: its right is a dead
     * name, which the send refused without taking, and it is let go here.  The
     * dead-name notice its request brought lets its own reference go when
     * watcher_port's handler takes it (watcher_gone()).
     */
    if (kr == MACH_SEND_INVALID_DEST)
	(void)mach_port_mod_refs(mach_task_self(), notify,
				 MACH_PORT_RIGHT_DEAD_NAME, -1);
}

static void
notify_watcher(mach_port_t notify, mach_port_t service_port)
{
    notify_watcher_with(notify, service_port, NETNAME_NOTIFY_MSID);
}

/*
 * #964: every watcher of the mount prefix `prefix', sent `port', and taken off
 * the list: a mount is told once to each who asked before it came.
 */
static void
notify_mount_watchers_for(const char *prefix, mach_port_t port)
{
    watcher_record_t *prev = &mount_watchers, this;

    while ((this = *prev) != NULL)
	if (strncmp(this->key, prefix, sizeof(this->key)) == 0) {
	    *prev = this->next;
	    notify_watcher_with(this->notify, port, NETNAME_NOTIFY_MOUNT_MSID);
	    free(this);
	} else
	    prev = &this->next;
}

/*
 * Notify all watchers waiting for a given service name.
 * Watchers are one-shot: removed from the list after notification.
 */
static void
notify_watchers_for(netname_name_in_t key, mach_port_t service_port)
{
    watcher_record_t *prev, this;

    prev = &watchers;
    this = watchers;

    while (this != NULL) {
	if (strcmp(this->key, key) == 0) {
	    watcher_record_t w = this;
	    this = *prev = this->next;

	    if (Debug)
		printf("%s: notifying watcher for '%.80s' port=%x\n",
		       program, key, w->notify);

	    notify_watcher(w->notify, service_port);
	    free(w);
	} else {
	    prev = &this->next;
	    this = this->next;
	}
    }
}

/*
 * Whether `sig' can sign for `port' (#744), for a name and for a mount (#716).
 *
 * A name is its server's because nobody else can present the signature it was
 * checked in with, and this is the check of the half of that the name server
 * can see.  MACH_PORT_NULL is what every task can present: four servers passed
 * it, so their names were anyone's to check in again or out, and ext_server
 * and proc_server passed it for every mount, "/" among them.  A dead name is
 * the same for everyone too.  And the port being registered cannot sign for
 * itself, since everyone who looks the name up holds a send right to it.
 *
 * ⚠️ The other half is the caller's: a port nobody else holds a send right to.
 * The name server cannot tell one from a port the caller shares, and a task
 * port signs as well as a private one while handing the name server the task --
 * urmach_netname_signature() is that half.
 */
static boolean_t
signature_can_sign(mach_port_t sig, mach_port_t port)
{
    return MACH_PORT_VALID(sig) && sig != port;
}

kern_return_t
do_netname_check_in(mach_port_t server, netname_name_in_t key,
		    mach_port_t sig, mach_port_t name)
{
    name_record_t *prev, this;

    if (Debug)
	printf("%s: netname_check_in(%.80s, name=%x, sig=%x)\n",
	       program, key, name, sig);

    /*
     * Refused before the name is looked for, so that a name nobody holds yet
     * cannot be taken without a signature either.  The rights in the request
     * go back with it: mach_msg_server() destroys a request answered with an
     * error.
     */
    if (!signature_can_sign(sig, name))
	return NETNAME_INVALID_PORT;

    if (netname_find(key, &this, &prev)) {
	if (this->sig == sig) {
	    this->name = name;
	    *prev = this->next;
	} else
	    return NETNAME_NOT_YOURS;
    } else {
	this = (name_record_t) malloc(sizeof *this);
	if (this == NULL)
	    return KERN_RESOURCE_SHORTAGE;

	this->name = name;
	this->sig = sig;
	/* ⚠️ strncpy does NOT terminate when the source fills the bound, so
	 * a bound equal to the destination leaves an unterminated key --
	 * and the strcmp that runs off it runs for the NEXT client, not
	 * for the one that sent the long name.  Same shape as the
	 * mount-prefix copy below, which already had it right. */
	(void) strncpy(this->key, key, sizeof(netname_name_t) - 1);
	this->key[sizeof(netname_name_t) - 1] = '\0';
    }

    this->next = list;
    list = this;

    /* we take responsibility for the refs in the request */

    add_reference(sig);
    add_reference(name);

    /* notify any watchers waiting for this service */
    notify_watchers_for(key, name);

    return NETNAME_SUCCESS;
}

kern_return_t
do_netname_register_send_right(mach_port_t server, netname_name_in_t key,
			       mach_port_t sig, mach_port_t name)
{
    return do_netname_check_in(server, key, sig, name);
}

kern_return_t
do_netname_look_up(mach_port_t server, netname_name_in_t host,
		   netname_name_in_t key, mach_port_t *namep)
{
    name_record_t *prev, this;

    if (netname_find(key, &this, &prev)) {
	mach_port_t name = this->name;

	*prev = this->next;
	this->next = list;
	list = this;

	if (Debug)
	    printf("%s: netname_look_up(%.80s) => %x\n",
		   program, key, name);

	/* return a ref for the port */

	sub_reference(*namep = name);
	return NETNAME_SUCCESS;
    } else {
	if (Debug)
	    printf("%s: netname_look_up(%.80s) failed\n",
		   program, key);

	return NETNAME_NOT_CHECKED_IN;
    }
}

kern_return_t
do_netname_check_out(mach_port_t server, netname_name_in_t key, mach_port_t sig)
{
    name_record_t *prev, this;

    if (Debug)
	printf("%s: netname_check_out(%.80s, sig=%x)\n",
	       program, key, sig);

    if (!signature_can_sign(sig, MACH_PORT_NULL))
	return NETNAME_INVALID_PORT;		/* #744 */

    if (netname_find(key, &this, &prev)) {
	if (this->sig == sig) {
	    *prev = this->next;
	    free((char *) this);

	    /* we take responsibility for the ref in the request */

	    add_reference(sig);
	    return NETNAME_SUCCESS;
	} else
	    return NETNAME_NOT_YOURS;
    } else
	return NETNAME_NOT_CHECKED_IN;
}

kern_return_t
do_netname_version(mach_port_t server, netname_name_t version)
{
    if (Debug)
	printf("%s: netname_version()\n", program);

    (void) strcpy(version, "Simple Name Service 3.0");
    return KERN_SUCCESS;
}

/* ================================================================
 * Mount registry (#220 sub-step C).  Separate keyspace from the
 * service-name table: keys are absolute path prefixes and lookup is
 * longest-segment-match instead of exact.  Used by libvfs to route
 * filesystem RPCs to the right fs_server.
 * ================================================================ */

typedef struct mount_record {
    struct mount_record *next;
    netname_name_t       prefix;
    mach_port_t          port;
    mach_port_t          sig;
} *mount_record_t;

static mount_record_t mounts;

/*
 * Segment-aware prefix match: prefix must end at a '/' boundary in
 * path so that "/mnt/d" does not match "/mnt/disk1".  Returns the
 * length of the matched prefix, or 0 if no match.
 */
static size_t
mount_prefix_match(const char *path, const char *prefix)
{
    size_t pl = strlen(prefix);
    size_t patl = strlen(path);

    if (pl > patl)
	return 0;
    if (strncmp(path, prefix, pl) != 0)
	return 0;
    /* Root prefix "/" matches every absolute path. */
    if (pl == 1 && prefix[0] == '/')
	return 1;
    /* Otherwise the next char in path must be either end-of-string
     * or the path separator, so /mnt/d does not match /mnt/disk1. */
    if (path[pl] == '\0' || path[pl] == '/')
	return pl;
    return 0;
}

/*
 * Whether `token' lets its bearer check a mount in under `prefix' (#716).
 *
 * The kernel verifies it: urmach_cap_verify() checks the MAC with the key
 * cap_server installed, the type, the id, the operation, and whether it was
 * revoked.  The id is the prefix's as the caller spelled it, so a capability
 * for "/mnt/disk2" is not one for "/mnt" or for "/etc".  The copy is because
 * the token arrives as bytes inside the message, which promises nothing of
 * the alignment a struct uros_cap wants.
 */
static kern_return_t
mount_capability(netname_name_in_t prefix, const char *token,
		 mach_msg_type_number_t count)
{
    struct uros_cap t;

    if (count != sizeof t)
	return CAP_ERR_INVALID_TOKEN;
    memcpy(&t, token, sizeof t);
    /* #747: presented by the task that sent the check-in. */
    return urmach_cap_verify(&t, snames_request_sender, RESOURCE_MOUNT_POINT,
			     CAP_OP_MOUNT_REGISTER, cap_name_hash(prefix));
}

/*
 * The mounts of a port that died (#574): every record whose port or signature
 * is `name'.
 *
 * The dead-name notification removed a server's names and its port record,
 * and left its mounts: the next look-up of one handed sub_reference() a port
 * it no longer knew, and the name server died on a NULL.  And since #716 a
 * left record could not be checked out by anyone -- its signature was dead --
 * so a server started again could never mount its prefix either.
 */
static void
mount_remove(mach_port_t name)
{
    mount_record_t *prev = &mounts, this;

    while ((this = *prev) != NULL)
	if (this->port == name || this->sig == name) {
	    printf("%s: mount \"%.80s\" is gone with the port it named or "
		   "was signed by\n", program, this->prefix);
	    *prev = this->next;
	    free(this);
	} else
	    prev = &this->next;
}

/* The mount at exactly `prefix'; one whose server has died is none (#968). */
static mount_record_t
mount_at(netname_name_in_t prefix)
{
    mount_record_t this;

    for (this = mounts; this != NULL; this = this->next)
	if (strncmp(this->prefix, prefix, sizeof(this->prefix)) == 0) {
	    if (!has_died(this->port) && !has_died(this->sig))
		return this;
	    mount_remove(has_died(this->port) ? this->port : this->sig);
	    return NULL;
	}
    return NULL;
}

kern_return_t
do_netname_check_in_mount(mach_port_t server, netname_name_in_t prefix,
			  mach_port_t sig, mach_port_t port,
			  cap_token_t token, mach_msg_type_number_t tokenCnt)
{
    mount_record_t this;
    kern_return_t kr;

    if (Debug)
	printf("%s: netname_check_in_mount('%.80s', port=%x, sig=%x)\n",
	       program, prefix, port, sig);

    /*
     * #716: a mount is its server's on the same terms as a name, and the
     * signature is asked before the prefix is looked at, as do_netname_check_in
     * asks it.  The rights in the request go back with the refusal.
     */
    if (!signature_can_sign(sig, port))
	return NETNAME_INVALID_PORT;

    /* Validate: must be absolute. */
    if (prefix[0] != '/')
	return NETNAME_NOT_YOURS;

    /*
     * #716: and the prefix is the caller's to mount under only with a
     * capability for it.  Asked before the registry is, so that a refusal
     * says nothing of whether the prefix is taken; the kernel's answer goes
     * back as it is, a CAP_ERR_* that names why.
     */
    kr = mount_capability(prefix, token, tokenCnt);
    if (kr != KERN_SUCCESS)
	return kr;

    /* Reject duplicates (caller should check_out_mount first). */
    if (mount_at(prefix) != NULL)
	return NETNAME_MOUNT_EXISTS;

    this = (mount_record_t) malloc(sizeof *this);
    if (this == NULL)
	return KERN_RESOURCE_SHORTAGE;
    this->port = port;
    this->sig  = sig;
    (void) strncpy(this->prefix, prefix, sizeof(this->prefix) - 1);
    this->prefix[sizeof(this->prefix) - 1] = '\0';
    this->next = mounts;
    mounts = this;

    add_reference(sig);
    add_reference(port);

    /* #964: and whoever waits for a mount here is told, with its port. */
    notify_mount_watchers_for(this->prefix, port);
    return NETNAME_SUCCESS;
}

kern_return_t
do_netname_check_out_mount(mach_port_t server, netname_name_in_t prefix,
			   mach_port_t sig)
{
    mount_record_t *prev, this;

    if (Debug)
	printf("%s: netname_check_out_mount('%.80s', sig=%x)\n",
	       program, prefix, sig);

    if (!signature_can_sign(sig, MACH_PORT_NULL))
	return NETNAME_INVALID_PORT;		/* #716 */

    for (prev = &mounts, this = mounts;
	 this != NULL;
	 prev = &this->next, this = *prev) {
	if (strncmp(this->prefix, prefix, sizeof(this->prefix)) != 0)
	    continue;
	if (this->sig != sig)
	    return NETNAME_NOT_YOURS;
	*prev = this->next;
	free((char *) this);
	add_reference(sig);
	return NETNAME_SUCCESS;
    }
    return NETNAME_NOT_CHECKED_IN;
}

kern_return_t
do_netname_look_up_mount(mach_port_t server, netname_path_in_t path,
			 mach_port_t *out_port, netname_name_t out_matched)
{
    mount_record_t this, best;
    size_t best_len;

    /* Longest-prefix wins; first hit on equal length is fine since we
     * reject duplicates at check_in time.  One whose server has died is none,
     * as in mount_at(), and the path is then another's: of the mount that it
     * was made over (#968). */
    for (;;) {
	best = NULL;
	best_len = 0;
	for (this = mounts; this != NULL; this = this->next) {
	    size_t mlen = mount_prefix_match(path, this->prefix);
	    if (mlen > best_len) {
		best     = this;
		best_len = mlen;
	    }
	}
	if (best == NULL || (!has_died(best->port) && !has_died(best->sig)))
	    break;
	mount_remove(has_died(best->port) ? best->port : best->sig);
    }

    if (best == NULL) {
	if (Debug)
	    printf("%s: netname_look_up_mount('%.80s'): no match\n",
		   program, path);
	out_matched[0] = '\0';
	return NETNAME_NO_MOUNT;
    }

    if (Debug)
	printf("%s: netname_look_up_mount('%.80s') => '%.80s' port=%x\n",
	       program, path, best->prefix, best->port);

    sub_reference(*out_port = best->port);
    (void) strncpy(out_matched, best->prefix, sizeof(netname_name_t) - 1);
    out_matched[sizeof(netname_name_t) - 1] = '\0';
    return NETNAME_SUCCESS;
}

/*
 * #284: enumerate every mount prefix into a single newline-separated
 * buffer.  proc_server's shutdown drain splits the result and re-resolves
 * each prefix via netname_look_up_mount to fs_sync it.  If the registry
 * outgrows the buffer we stop early and report the count we managed to
 * emit — a partial sync is still better than none on the way down.
 */
kern_return_t
do_netname_list_mounts(mach_port_t server, netname_path_t out_prefixes,
		       int *out_count)
{
    mount_record_t this;
    size_t off = 0;
    int n = 0;
    const size_t cap = sizeof(netname_path_t);

    out_prefixes[0] = '\0';
    for (this = mounts; this != NULL; this = this->next) {
	size_t pl = strlen(this->prefix);
	/* prefix + '\n' + terminating NUL must fit. */
	if (off + pl + 2 > cap)
	    break;
	memcpy(out_prefixes + off, this->prefix, pl);
	off += pl;
	out_prefixes[off++] = '\n';
	n++;
    }
    out_prefixes[off] = '\0';
    *out_count = n;

    if (Debug)
	printf("%s: netname_list_mounts => %d mount(s)\n", program, n);
    return NETNAME_SUCCESS;
}

/*
 * #1037: the self-test below is a development build's, as bootstrap's is: a
 * release build carries nothing of it, and the harness asks it for none of
 * its lines.
 */
#ifndef NDEBUG
/*
 * #995: the notifications the name server makes as it starts, owed to its
 * notification port until a handler takes them, as bootstrap's are: a handler
 * that takes one says it came from the self-test.  The one server loop runs
 * after the self-test, which makes the first notices on the port, delivered
 * in order: the notice a flag owes is the one that pays it.  Exchanged, as
 * bootstrap's are.
 */
enum {
    NS_SELFTEST_SEND_ONCE,
    NS_SELFTEST_PORT_DELETED,
    NS_SELFTEST_NO_SENDERS,
    NS_SELFTEST_PORT_DESTROYED,
    NS_SELFTEST_DEAD_NAME,
    NS_SELFTEST_KINDS
};

static int ns_selftest_owed[NS_SELFTEST_KINDS];

/*
 * #995: and the send-once right the port-destroyed step keeps to the port its
 * notice brings, under a dead-name request to the notification port, whose
 * notice comes once the server loop has destroyed the right with the refused
 * message (the third review round of 24/11).  Known by its name.
 */
static mach_port_t ns_selftest_watch;

/* Whether `name' is the watch the self-test kept; it is kept no more. */
static int
ns_selftest_watch_paid(mach_port_t notify, mach_port_t name)
{
    return notify == notify_port && MACH_PORT_VALID(name) &&
	   __atomic_compare_exchange_n(&ns_selftest_watch, &name,
				       MACH_PORT_NULL, 0, __ATOMIC_ACQ_REL,
				       __ATOMIC_ACQUIRE);
}

static void
ns_selftest_owe(int kind, int owed)
{
    __atomic_store_n(&ns_selftest_owed[kind], owed, __ATOMIC_RELEASE);
}

/* " from its self-test", for a notice the self-test owed `notify', now paid. */
static const char *
ns_selftest_paid(mach_port_t notify, int kind)
{
    return notify == notify_port &&
	   __atomic_exchange_n(&ns_selftest_owed[kind], 0, __ATOMIC_ACQ_REL) ?
	   " from its self-test" : "";
}

/* #995: one step of ns_notify_selftest() that could not be made, said. */
static void
ns_selftest_said(int kind, const char *step, kern_return_t kr)
{
    if (kind >= 0)
	ns_selftest_owe(kind, 0);
    printf("%s: the %s notification could not be made on its notification "
	   "port: %s (0x%x) (#995)\n", program, step, mach_error_string(kr),
	   kr);
}

/*
 * #995: the name server makes, as it starts, each notification it does not
 * ask for -- it asks for dead names alone -- on its notification port, and a
 * dead-name notification for a port it does not watch:
 *
 *   send-once       a send-once right to the port, let go unused;
 *   port-deleted    a dead-name request on a send-once right to a port of its
 *                   own, and the right let go, which cancels the request;
 *   no-senders      a no-senders request on a port of its own, and its one
 *                   send right let go;
 *   port-destroyed  a port-destroyed request on a receive right of its own,
 *                   and the right destroyed, which sends it to the request;
 *                   with a send-once right to the port kept, under a
 *                   dead-name request, whose notice comes once the right the
 *                   first notice brings is destroyed;
 *   dead-name       a dead-name request on the send right of a port of its
 *                   own, and its receive right destroyed: its name is a dead
 *                   name with the send right's reference, which this lets
 *                   go, and the notice's, which the handler does.
 *
 * And after the port-deleted step a control: one more port-deleted notice,
 * which the self-test does not owe and announces by its name, to be said
 * unmarked, as a notice the self-test did not make is (the third review round
 * of 24/11).
 *
 * Its server loop takes them once it runs, and the harness reads a line for
 * each, from the self-test.  The first four panicked the name server, and the
 * fifth read a port record that was not there.  None comes otherwise: the
 * name server keeps a reference to each port it watches until the port dies
 * (sub_reference()), so no request of its on this port is cancelled, and it
 * asks for no other kind.  Its watchers' requests, which a watcher told does
 * cancel, go to watcher_port (#1157).  A step that fails lets go of every
 * right it made.
 */
void
ns_notify_selftest(void)
{
    mach_port_t me = mach_task_self();
    mach_port_t so, port, prev, watch, prev2;
    mach_msg_type_name_t type;
    kern_return_t kr, kd, kw;

    printf("%s: making the four notifications it does not ask for, on its "
	   "notification port, and a dead-name notification no watched "
	   "port's (#995)\n", program);

    /* send-once */
    ns_selftest_owe(NS_SELFTEST_SEND_ONCE, 1);
    so = MACH_PORT_NULL;
    kr = mach_port_extract_right(me, notify_port, MACH_MSG_TYPE_MAKE_SEND_ONCE,
				 &so, &type);
    if (kr == KERN_SUCCESS)
	kr = mach_port_deallocate(me, so);
    if (kr != KERN_SUCCESS)
	ns_selftest_said(NS_SELFTEST_SEND_ONCE, "send-once", kr);

    /* port-deleted */
    ns_selftest_owe(NS_SELFTEST_PORT_DELETED, 1);
    port = MACH_PORT_NULL;
    so = MACH_PORT_NULL;
    prev = MACH_PORT_NULL;
    kr = mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &port);
    if (kr == KERN_SUCCESS)
	kr = mach_port_extract_right(me, port, MACH_MSG_TYPE_MAKE_SEND_ONCE,
				     &so, &type);
    if (kr == KERN_SUCCESS)
	kr = mach_port_request_notification(me, so, MACH_NOTIFY_DEAD_NAME, 0,
					    notify_port,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    if (MACH_PORT_VALID(so)) {
	kd = mach_port_deallocate(me, so);
	if (kr == KERN_SUCCESS)
	    kr = kd;
    }
    if (kr != KERN_SUCCESS)
	ns_selftest_said(NS_SELFTEST_PORT_DELETED, "port-deleted", kr);
    if (MACH_PORT_VALID(prev))
	(void)mach_port_deallocate(me, prev);
    if (MACH_PORT_VALID(port))
	(void)mach_port_destroy(me, port);

    /* the control: a port-deleted notice not owed, announced by its name */
    port = MACH_PORT_NULL;
    so = MACH_PORT_NULL;
    prev = MACH_PORT_NULL;
    kr = mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &port);
    if (kr == KERN_SUCCESS)
	kr = mach_port_extract_right(me, port, MACH_MSG_TYPE_MAKE_SEND_ONCE,
				     &so, &type);
    if (kr == KERN_SUCCESS)
	kr = mach_port_request_notification(me, so, MACH_NOTIFY_DEAD_NAME, 0,
					    notify_port,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    if (kr == KERN_SUCCESS)
	printf("%s: the self-test's control: a port-deleted notification for "
	       "0x%x, on its notification port, which it does not owe, to be "
	       "said unmarked (#995)\n", program, (unsigned)so);
    if (MACH_PORT_VALID(so)) {
	kd = mach_port_deallocate(me, so);
	if (kr == KERN_SUCCESS)
	    kr = kd;
    }
    if (kr != KERN_SUCCESS)
	ns_selftest_said(-1, "control's port-deleted", kr);
    if (MACH_PORT_VALID(prev))
	(void)mach_port_deallocate(me, prev);
    if (MACH_PORT_VALID(port))
	(void)mach_port_destroy(me, port);

    /* no-senders */
    ns_selftest_owe(NS_SELFTEST_NO_SENDERS, 1);
    port = MACH_PORT_NULL;
    prev = MACH_PORT_NULL;
    kr = mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &port);
    if (kr == KERN_SUCCESS)
	kr = mach_port_insert_right(me, port, port, MACH_MSG_TYPE_MAKE_SEND);
    if (kr == KERN_SUCCESS)
	kr = mach_port_request_notification(me, port, MACH_NOTIFY_NO_SENDERS,
					    1, notify_port,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    if (kr == KERN_SUCCESS)
	kr = mach_port_mod_refs(me, port, MACH_PORT_RIGHT_SEND, -1);
    if (kr != KERN_SUCCESS)
	ns_selftest_said(NS_SELFTEST_NO_SENDERS, "no-senders", kr);
    if (MACH_PORT_VALID(prev))
	(void)mach_port_deallocate(me, prev);
    if (MACH_PORT_VALID(port))
	(void)mach_port_destroy(me, port);

    /* port-destroyed: the right goes to the request, not away; watched. */
    ns_selftest_owe(NS_SELFTEST_PORT_DESTROYED, 1);
    port = MACH_PORT_NULL;
    prev = MACH_PORT_NULL;
    watch = MACH_PORT_NULL;
    prev2 = MACH_PORT_NULL;
    kr = mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &port);
    if (kr == KERN_SUCCESS)
	kr = mach_port_request_notification(me, port,
					    MACH_NOTIFY_PORT_DESTROYED, 0,
					    notify_port,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    if (kr == KERN_SUCCESS) {
	kw = mach_port_extract_right(me, port, MACH_MSG_TYPE_MAKE_SEND_ONCE,
				     &watch, &type);
	if (kw == KERN_SUCCESS)
	    kw = mach_port_request_notification(me, watch,
						MACH_NOTIFY_DEAD_NAME, 0,
						notify_port,
						MACH_MSG_TYPE_MAKE_SEND_ONCE,
						&prev2);
	if (kw == KERN_SUCCESS)
	    __atomic_store_n(&ns_selftest_watch, watch, __ATOMIC_RELEASE);
	else {
	    ns_selftest_said(-1, "port-destroyed's watch", kw);
	    if (MACH_PORT_VALID(watch))
		(void)mach_port_deallocate(me, watch);
	}
    }
    /* With the request the right goes to it; without, it goes. */
    if (MACH_PORT_VALID(port))
	(void)mach_port_mod_refs(me, port, MACH_PORT_RIGHT_RECEIVE, -1);
    if (kr != KERN_SUCCESS)
	ns_selftest_said(NS_SELFTEST_PORT_DESTROYED, "port-destroyed", kr);
    if (MACH_PORT_VALID(prev))
	(void)mach_port_deallocate(me, prev);
    if (MACH_PORT_VALID(prev2))
	(void)mach_port_deallocate(me, prev2);

    /* dead-name, for a port the name server does not watch */
    ns_selftest_owe(NS_SELFTEST_DEAD_NAME, 1);
    port = MACH_PORT_NULL;
    prev = MACH_PORT_NULL;
    kr = mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &port);
    if (kr == KERN_SUCCESS)
	kr = mach_port_insert_right(me, port, port, MACH_MSG_TYPE_MAKE_SEND);
    if (kr == KERN_SUCCESS)
	kr = mach_port_request_notification(me, port, MACH_NOTIFY_DEAD_NAME, 0,
					    notify_port,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    if (kr == KERN_SUCCESS)
	kr = mach_port_mod_refs(me, port, MACH_PORT_RIGHT_RECEIVE, -1);
    if (kr == KERN_SUCCESS)
	kr = mach_port_mod_refs(me, port, MACH_PORT_RIGHT_DEAD_NAME, -1);
    else if (MACH_PORT_VALID(port))
	(void)mach_port_destroy(me, port);
    if (kr != KERN_SUCCESS)
	ns_selftest_said(NS_SELFTEST_DEAD_NAME, "dead-name", kr);
    if (MACH_PORT_VALID(prev))
	(void)mach_port_deallocate(me, prev);
}

/*
 * #1157: the four ways a watcher ends, made as the name server starts, after
 * #995's notices: a name's watcher and a mount's that stop waiting, a watcher
 * told after it had stopped, and a watcher told.  Each is the name server's
 * own: a receive right of its, and a send-once right to it given to
 * do_netname_notify() or do_netname_notify_mount() as a task's request gives
 * it.  A watcher stops waiting as a task's does, its receive right destroyed;
 * one is told as a check-in tells it, by notify_watchers_for(), with no name
 * recorded.  The server loop takes their notices on watcher_port once it runs,
 * and the harness reads a line for each, marked as the self-test's.  Without
 * the dead-name request on a watcher's right none comes; and a right that a
 * refused send kept is a name left, which the late watcher's line says.
 */
#define NS_WATCH_NAME_KEY	"ns-selftest-1157"
#define NS_WATCH_MOUNT_KEY	"/ns-selftest-1157"
#define NS_WATCH_LATE_KEY	"ns-selftest-1157-late"
#define NS_WATCH_TOLD_KEY	"ns-selftest-1157-told"

enum {
    NS_WATCH_NAME,
    NS_WATCH_MOUNT,
    NS_WATCH_LATE,
    NS_WATCH_TOLD,
    NS_WATCH_KINDS
};

/* Each the name of the self-test's watcher's right, until its notice comes. */
static mach_port_t ns_watch_owed[NS_WATCH_KINDS];

/* " from its self-test", for the notice the self-test's watcher `kind' owed. */
static const char *
ns_watch_paid(mach_port_t notify, int kind, mach_port_t name)
{
    return notify == watcher_port && MACH_PORT_VALID(name) &&
	   __atomic_compare_exchange_n(&ns_watch_owed[kind], &name,
				       MACH_PORT_NULL, 0, __ATOMIC_ACQ_REL,
				       __ATOMIC_ACQUIRE) ?
	   " from its self-test" : "";
}

/* #1157: one step of ns_watcher_selftest() that could not be made, said. */
static void
ns_watch_said(int kind, const char *step, kern_return_t kr)
{
    __atomic_store_n(&ns_watch_owed[kind], MACH_PORT_NULL, __ATOMIC_RELEASE);
    printf("%s: the self-test's %s could not be made: %s (0x%x) (#1157)\n",
	   program, step, mach_error_string(kr), kr);
}

/*
 * A watcher of the self-test's: a receive right in *recv, and a send-once
 * right to it kept as a watcher of `key', a mount's if `mount', and owed.
 */
static kern_return_t
ns_watch_make(int kind, const char *key, int mount, mach_port_t *recv)
{
    mach_port_t me = mach_task_self();
    mach_port_t so = MACH_PORT_NULL;
    mach_msg_type_name_t type;
    kern_return_t kr;

    *recv = MACH_PORT_NULL;
    kr = mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, recv);
    if (kr == KERN_SUCCESS)
	kr = mach_port_extract_right(me, *recv, MACH_MSG_TYPE_MAKE_SEND_ONCE,
				     &so, &type);
    if (kr == KERN_SUCCESS) {
	__atomic_store_n(&ns_watch_owed[kind], so, __ATOMIC_RELEASE);
	kr = mount ? do_netname_notify_mount(netname_port, (char *)key, so)
		   : do_netname_notify(netname_port, (char *)key, so);
	/* Refused, the right is still this task's, and goes. */
	if (kr != NETNAME_SUCCESS)
	    (void)mach_port_deallocate(me, so);
    }
    return kr;
}

void
ns_watcher_selftest(void)
{
    mach_port_t me = mach_task_self();
    mach_port_t recv;
    kern_return_t kr;

    printf("%s: watching its watchers: a name's and a mount's that stop "
	   "waiting, one told after it had stopped, and one told (#1157)\n",
	   program);

    /* A name's watcher that stops waiting: its port destroyed. */
    kr = ns_watch_make(NS_WATCH_NAME, NS_WATCH_NAME_KEY, 0, &recv);
    if (MACH_PORT_VALID(recv))
	(void)mach_port_mod_refs(me, recv, MACH_PORT_RIGHT_RECEIVE, -1);
    if (kr != KERN_SUCCESS)
	ns_watch_said(NS_WATCH_NAME, "name's watcher", kr);

    /* A mount's watcher that stops waiting. */
    kr = ns_watch_make(NS_WATCH_MOUNT, NS_WATCH_MOUNT_KEY, 1, &recv);
    if (MACH_PORT_VALID(recv))
	(void)mach_port_mod_refs(me, recv, MACH_PORT_RIGHT_RECEIVE, -1);
    if (kr != KERN_SUCCESS)
	ns_watch_said(NS_WATCH_MOUNT, "mount's watcher", kr);

    /*
     * A watcher told after it had stopped waiting: its port destroyed, and
     * its dead-name notice owed, before a check-in of its name sends it the
     * notice -- the send is refused, and the right is let go there.
     */
    kr = ns_watch_make(NS_WATCH_LATE, NS_WATCH_LATE_KEY, 0, &recv);
    if (MACH_PORT_VALID(recv))
	(void)mach_port_mod_refs(me, recv, MACH_PORT_RIGHT_RECEIVE, -1);
    if (kr == KERN_SUCCESS)
	notify_watchers_for((char *)NS_WATCH_LATE_KEY, netname_port);
    else
	ns_watch_said(NS_WATCH_LATE, "late watcher", kr);

    /*
     * A watcher told: the notice moves its right out with the request on it,
     * which brings a port-deleted notice to watcher_port.  The notice it was
     * told goes with the port it came to.
     */
    kr = ns_watch_make(NS_WATCH_TOLD, NS_WATCH_TOLD_KEY, 0, &recv);
    if (kr == KERN_SUCCESS)
	notify_watchers_for((char *)NS_WATCH_TOLD_KEY, netname_port);
    else
	ns_watch_said(NS_WATCH_TOLD, "told watcher", kr);
    if (MACH_PORT_VALID(recv))
	(void)mach_port_mod_refs(me, recv, MACH_PORT_RIGHT_RECEIVE, -1);
}
#else	/* NDEBUG */
/* #1037: no self-test is made, so no notice is owed to one. */
#define ns_selftest_paid(notify, kind)	""
#define ns_watch_paid(notify, kind, name)	""		/* #1157 */
#endif	/* NDEBUG */

/*
 * #1157: a watcher's right died before it was told.  Its record is taken off
 * the list of names or of mounts it was on, and its name let go: two
 * references, the right's and the notice's.  With no record left, it was told
 * after it had stopped waiting, and notify_watcher_with() let the right's
 * reference go then: the notice's alone is left.  Said, with what is left of
 * the name: a name kept is a right this server holds for nothing.
 */
static void
watcher_gone(mach_port_t notify, mach_port_t name)
{
    watcher_record_t *prev, this;
    const char *kind = NULL, *mark;
    char key[sizeof(netname_name_t)];
    mach_port_urefs_t refs = 0;
    kern_return_t kr, kg;
    char left[48];
    int found = 0;

    for (prev = &watchers; (this = *prev) != NULL; prev = &this->next)
	if (this->notify == name) {
	    kind = "name";
	    break;
	}
    if (this == NULL)
	for (prev = &mount_watchers; (this = *prev) != NULL;
	     prev = &this->next)
	    if (this->notify == name) {
		kind = "mount";
		break;
	    }
    if (this != NULL) {
	(void) strncpy(key, this->key, sizeof key - 1);
	key[sizeof key - 1] = '\0';
	*prev = this->next;
	free(this);
	found = 1;
    }

    kr = mach_port_mod_refs(mach_task_self(), name, MACH_PORT_RIGHT_DEAD_NAME,
			    found ? -2 : -1);
    kg = mach_port_get_refs(mach_task_self(), name, MACH_PORT_RIGHT_DEAD_NAME,
			    &refs);
    if (kg == KERN_INVALID_NAME)
	(void)snprintf(left, sizeof left, "the name gone");
    else if (kg == KERN_SUCCESS)
	(void)snprintf(left, sizeof left, "the name kept, %u reference(s) left",
		       (unsigned)refs);
    else
	(void)snprintf(left, sizeof left, "the name not asked (0x%x)", kg);

    if (found) {
	mark = ns_watch_paid(notify, kind[0] == 'n' ? NS_WATCH_NAME :
			     NS_WATCH_MOUNT, name);
	printf("%s: the watcher of the %s \"%.40s\"%s stopped waiting before "
	       "it was told: its record taken off, its references let go "
	       "(0x%x), %s (#1157)\n", program, kind, key, mark, kr, left);
    } else {
	mark = ns_watch_paid(notify, NS_WATCH_LATE, name);
	printf("%s: a watcher%s told after it had stopped waiting: the "
	       "notice's reference let go (0x%x), %s (#1157)\n", program, mark,
	       kr, left);
    }
}

/* #1157: the port a notification came to, in the words its line says it in. */
static const char *
notify_port_said(mach_port_t notify)
{
    return notify == watcher_port ? "its watchers' port" :
				    "its notification port";
}

/*
 * #995: a notification the name server did not ask for is said, and the
 * name server goes on: each panicked it, and every look-up with it.  None
 * comes today but the self-test's; a port-deleted one would be a death it no
 * longer hears of, said where it stopped everything.  A port-destroyed notice
 * is refused, and the server loop destroys its message with the right as the
 * message brought it.  #1157: on its watchers' port too, but for the two
 * kinds a watcher's request brings there, a dead name and a port deleted.
 */
kern_return_t
do_mach_notify_port_deleted(mach_port_t notify, mach_port_t name)
{
    /*
     * #1157: a watcher told -- its right moved out in the notice with its
     * dead-name request on it, which the move cancels.  Every watcher told
     * brings one, and nothing is said of it; the self-test's, which shows the
     * way it is taken, is said.
     */
    if (notify == watcher_port) {
	const char *mark = ns_watch_paid(notify, NS_WATCH_TOLD, name);

	if (mark[0] != '\0')
	    printf("%s: a watcher%s told: its dead-name request went with its "
		   "right, as every watcher told's does, and nothing is said of "
		   "theirs (#1157)\n", program, mark);
	return KERN_SUCCESS;
    }
    printf("%s: a port-deleted notification%s for 0x%x, on its notification "
	   "port: said, and the name server goes on (#995)\n", program,
	   ns_selftest_paid(notify, NS_SELFTEST_PORT_DELETED), (unsigned)name);
    return KERN_SUCCESS;
}

kern_return_t
do_mach_notify_port_destroyed(mach_port_t notify, mach_port_t port)
{
    printf("%s: a port-destroyed notification%s: the right 0x%x it brings, "
	   "none it asked for, is refused and destroyed with its message; the "
	   "name server goes on (#995)\n", program,
	   ns_selftest_paid(notify, NS_SELFTEST_PORT_DESTROYED),
	   (unsigned)port);
    return KERN_FAILURE;
}

kern_return_t
do_mach_notify_no_senders(mach_port_t notify, mach_port_mscount_t mscount)
{
    printf("%s: a no-senders notification%s, make-send count %u, on %s: "
	   "said, and the name server goes on (#995)\n",
	   program, ns_selftest_paid(notify, NS_SELFTEST_NO_SENDERS),
	   (unsigned)mscount, notify_port_said(notify));
    return KERN_SUCCESS;
}

kern_return_t
do_mach_notify_send_once(mach_port_t notify)
{
    printf("%s: a send-once notification%s, on %s: said, and the name server "
	   "goes on (#995)\n", program,
	   ns_selftest_paid(notify, NS_SELFTEST_SEND_ONCE),
	   notify_port_said(notify));
    return KERN_SUCCESS;
}

/* #995: whether the name server watches `port': a record of it is kept. */
static boolean_t
port_watched(mach_port_t port)
{
    port_record_t this;

    for (this = ports; this != NULL; this = this->next)
	if (this->port == port)
	    return TRUE;
    return FALSE;
}

kern_return_t
do_mach_notify_dead_name(mach_port_t notify, mach_port_t name)
{
    if (Debug)
	printf("%s: do_mach_notify_dead_name: %x\n", program, name);

    /* #1157: a watcher's right, dead before it was told. */
    if (notify == watcher_port) {
	watcher_gone(notify, name);
	return KERN_SUCCESS;
    }

#ifndef NDEBUG
    /*
     * #995: the watch the self-test kept: the port its port-destroyed notice
     * brought died with the refused message.  Its two references go, its own
     * and the notice's, and the name with them, which is read.
     */
    if (ns_selftest_watch_paid(notify, name)) {
	mach_port_urefs_t refs = 0;
	kern_return_t kr, kg;
	char left[48];

	kr = mach_port_mod_refs(mach_task_self(), name,
				MACH_PORT_RIGHT_DEAD_NAME, -2);
	kg = mach_port_get_refs(mach_task_self(), name,
				MACH_PORT_RIGHT_DEAD_NAME, &refs);
	if (kg == KERN_INVALID_NAME)
	    (void)snprintf(left, sizeof left, "the name gone");
	else if (kg == KERN_SUCCESS)
	    (void)snprintf(left, sizeof left,
			   "the name kept, %u reference(s) left",
			   (unsigned)refs);
	else
	    (void)snprintf(left, sizeof left, "the name not asked (0x%x)", kg);
	printf("%s: a dead-name notification from its self-test for 0x%x: the "
	       "port its port-destroyed notice brought is destroyed; its "
	       "references let go (0x%x), %s, and the name server goes on "
	       "(#995)\n", program, (unsigned)name, kr, left);
	return KERN_SUCCESS;
    }
#endif	/* NDEBUG */

    /*
     * #995: a name it does not watch has no record, and remove_port() read
     * the record it did not find.  The notice's reference is let go, and it
     * is said.
     */
    if (!port_watched(name)) {
	mach_port_urefs_t refs = 0;
	kern_return_t kr, kg;
	char left[48];

	/* The release, and what it left, read (the review of 24/11). */
	kr = mach_port_mod_refs(mach_task_self(), name,
				MACH_PORT_RIGHT_DEAD_NAME, -1);
	kg = mach_port_get_refs(mach_task_self(), name,
				MACH_PORT_RIGHT_DEAD_NAME, &refs);
	if (kg == KERN_INVALID_NAME)
	    (void)snprintf(left, sizeof left, "the name gone");
	else if (kg == KERN_SUCCESS)
	    (void)snprintf(left, sizeof left,
			   "the name kept, %u reference(s) left",
			   (unsigned)refs);
	else
	    (void)snprintf(left, sizeof left, "the name not asked (0x%x)", kg);
	printf("%s: a dead-name notification%s for 0x%x, which no port it "
	       "watches has: its reference let go (0x%x), %s, and the name "
	       "server goes on (#995)\n", program,
	       ns_selftest_paid(notify, NS_SELFTEST_DEAD_NAME), (unsigned)name,
	       kr, left);
	return KERN_SUCCESS;
    }

    netname_remove(name);
    mount_remove(name);		/* #574 */
    remove_port(name);
    return KERN_SUCCESS;
}

kern_return_t
do_netname_notify(mach_port_t server, netname_name_in_t key,
		  mach_port_t notify)
{
    name_record_t *prev, this;

    if (Debug)
	printf("%s: netname_notify(%.80s, notify=%x)\n",
	       program, key, notify);

    /* If the service is already registered, notify immediately */
    if (netname_find(key, &this, &prev)) {
	mach_port_t service = this->name;

	*prev = this->next;
	this->next = list;
	list = this;

	notify_watcher(notify, service);
	return NETNAME_SUCCESS;
    }

    /* Service not yet available — add to watcher list */
    {
	watcher_record_t w;

	w = (watcher_record_t) malloc(sizeof *w);
	if (w == NULL)
	    return KERN_RESOURCE_SHORTAGE;

	(void) strncpy(w->key, key, sizeof(netname_name_t) - 1);
	w->key[sizeof(netname_name_t) - 1] = '\0';
	w->notify = notify;
	w->next = watchers;
	watchers = w;
	watch_watcher(notify, w->key);	/* #1157 */
    }

    return NETNAME_SUCCESS;
}

/*
 * #964: netname_notify for a mount: at once if one is checked in at exactly
 * `prefix', else when one is.  The send-once right is kept until then, as
 * do_netname_notify keeps a name's watcher.
 */
kern_return_t
do_netname_notify_mount(mach_port_t server, netname_name_in_t prefix,
			mach_port_t notify)
{
    mount_record_t this;
    watcher_record_t w;

    if (Debug)
	printf("%s: netname_notify_mount(%.80s, notify=%x)\n",
	       program, prefix, notify);

    if (prefix[0] != '/')
	return NETNAME_NOT_YOURS;	/* as a check-in of it would be */

    this = mount_at(prefix);
    if (this != NULL) {
	notify_watcher_with(notify, this->port, NETNAME_NOTIFY_MOUNT_MSID);
	return NETNAME_SUCCESS;
    }

    w = (watcher_record_t) malloc(sizeof *w);
    if (w == NULL)
	return KERN_RESOURCE_SHORTAGE;
    (void) strncpy(w->key, prefix, sizeof(netname_name_t) - 1);
    w->key[sizeof(netname_name_t) - 1] = '\0';
    w->notify = notify;
    w->next = mount_watchers;
    mount_watchers = w;
    watch_watcher(notify, w->key);	/* #1157 */
    return NETNAME_SUCCESS;
}

kern_return_t
do_netname_debug_on(mach_port_t server)
{
    printf("%s: do_netname_debug_on\n", program);
    Debug = TRUE;
    return KERN_SUCCESS;
}

kern_return_t
do_netname_debug_off(mach_port_t server)
{
    printf("%s: do_netname_debug_off\n", program);
    Debug = FALSE;
    return KERN_SUCCESS;
}

