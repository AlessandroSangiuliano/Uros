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
 * Copyright (c) 1991,1990,1989 Carnegie Mellon University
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
 * Bootstrap the various built-in servers.
 */

#include "bootstrap.h"

#include <ctype.h>
#include <stdlib.h>
#include <mach_error.h>

#include <mach/mach_traps.h>
#include <mach/mach_interface.h>
#include <mach/bootstrap.h>
#include <mach/host_info.h>
#include <mach/mach_host.h>
#include <mach/module_pool.h>
#include "device_master.h"	/* device_driver_port (#964) */
#include "bundle.h"
/* The server halves this program answers, generated in its own build (#931). */
#include "excServer.h"
#include "bootstrapServer.h"
#include "notifyServer.h"		/* #716: bootstrap_msg_size */
#include "serviceServer.h"		/* #716: bootstrap_msg_size */

#include <device/device_types.h>
#include <device/device.h>

/* Issue #185: stage-2 path — load late binaries via BDS, not kernel IDE. */
#include <blk.h>
#include <libcap.h>
#include <mach/cap_types.h>
#include <mach/cap_manifest.h>          /* #216 v2.1 */
#include <mach/task_special_ports.h>    /* TASK_CAP_PORT (#216 v2.1) */
#include <servers/netname.h>
#include <servers/netname_defs.h>
#include "file_system.h"
#include "log_forwarder.h"

/*
 * Override the pthread stack size for bootstrap server threads.
 * MIG stubs such as device_set_status allocate ~4 KB of local vars;
 * give every thread 1 MB.
 */
int _pthread_stack_size = 1024 * 1024;

mach_port_t	bootstrap_master_device_port;	/* local name */
mach_port_t	bootstrap_master_host_port;	/* local name */
mach_port_t	bootstrap_notification_port;	/* local name */

/*
 * #964: the kernel's driver's port, which a driver gets in bootstrap_ports()'s
 * device slot in place of the master port, on the drivers' bootstrap port.
 */
mach_port_t	bootstrap_driver_device_port = MACH_PORT_NULL;

/*const char default_config[] = "\
name_server name_server\n\
default_pager default_pager\n\
unix startup -s\n\
";*/

const char default_config[] = "\
name_server name_server\n\
-H default_pager default_pager disk0c\n\
";

struct server *servers;
int nservers;

/*
 * #964: the drivers' bootstrap port, one for every driver, made at start:
 * bootstrap_ports() on it answers the driver's port, and bootstrap keeps
 * nothing of the tasks that hold it -- a driver's task is its supervisor's.
 */
static struct server	drivers_server;

struct server *datadev;
int ndatadev;

static char my_name[] = "(bootstrap):";
char *program_name = (char *)"(bootstrap)";
char *data_name = (char *)"(data_server)";

/* static functions */
static void parse_path(struct server *, const char *);
static int parse_config_file(char *, size_t);
#ifndef NDEBUG
static void datadev_selftest(void);
static void empty_reply_selftest(void);
#endif
static char *parse_boot_args(char **data, struct server **sp);
static void data_device_loop(void);
static kern_return_t data_device_load_file(task_port_t, const char *,
					   vm_address_t *, vm_size_t *);

/*
 * provision_cap_port_for_child (#216 v2.1) — look up an optional
 * compiled-manifest blob `<symtab>.cmf` in the boot bundle, hand it
 * to cap_server via cap_provision_task, and stamp the returned
 * per-task cap_port into the freshly-created child task as
 * TASK_CAP_PORT.  Best-effort: missing manifest, cap_server listed
 * after the child or gone before it took its slot, or RPC failure
 * all leave the child without a per-task port, so every capability it
 * asks for is refused (#511).  Returns 1 on a successful install (info
 * only), 0 otherwise.
 */
static int
provision_cap_port_for_child(task_port_t child_task,
			     const char *symtab_name);

/*
 * The cap_server task once it has been started, NULL before (#511).
 *
 * 🔑 It decides which of two very different things a failed provisioning is.
 * A task listed BEFORE cap_server cannot be provisioned -- there is nothing to
 * ask -- and that is the arrangement working: such a task is early precisely
 * because it needs nothing.  A task listed AFTER one that is running and still
 * not provisioned is a fault.
 *
 * ⚠️ Without the distinction the message is the same in both cases, and it is
 * printed on every healthy boot.  A line that cries wolf once a boot is a line
 * that stops being read, which is how the real one gets missed.
 *
 * 🔑 The server and not a flag (#412), so that the wait for its slot can also
 * see it die: cap_server_checked_in().
 */
static struct server	*cap_server_sp;

/*
 * #743: the one send right to cap_server's provisioning port, the only port
 * cap_provision_task answers on.  cap_server gives it on its own bootstrap
 * port (do_bootstrap_cap_provisioner()), once; MACH_PORT_NULL until then.
 */
static mach_port_t	cap_provisioner = MACH_PORT_NULL;

char	*boot_device = (char *)BOOT_DEVICE_NAME;

boolean_t bootstrap_demux(mach_msg_header_t *, mach_msg_header_t *);
static mach_port_t server_bootstrap_port_make(void);
static struct server *server_by_bootstrap_port(mach_port_t);
void bootstrap_initialize(mach_port_t);
void start_bootstrap_thread(boolean_t);
boolean_t bootstrap_compat(mach_msg_header_t *, mach_msg_header_t *);

/*
 * Our task port.
 */
task_port_t	bootstrap_self;
mach_port_t	bootstrap_exception_port;

/*
 * Port set for bootstrap task.
 */
mach_port_t	bootstrap_set;

/*
 * #620: requests come in on each server's own bootstrap port
 * (server_bootstrap_port_make()), so that the port a request arrives on says
 * which server sent it.  There used to be one port for every task, and
 * bootstrap_ports() could not tell who was asking: it handed the master host
 * and device ports to anyone.
 */

/*
 * #620: the console, opened once from the master device port and copied to
 * any task that asks bootstrap_console().  Printing is all most tasks wanted
 * the master device port for.
 */
mach_port_t	bootstrap_console_port;
static kern_return_t console_open_kr;	/* what opening it answered */

/*
 * Security token for device operations
 */
security_token_t        bootstrap_security_token;

/*
 * Port for data_device thread
 */
thread_port_t bootstrap_data_device;

/*
 * Maximum message size for mach_msg_server: the largest message, request or
 * reply, of the three subsystems bootstrap_demux() serves, as MIG sized them
 * (#716).  It was 128, written here, and bootstrap_get_module() takes a
 * request of up to 176 bytes, two names of 64: one with long names was
 * destroyed by the kernel unread, and its sender told MIG_SERVER_DIED.
 */
#define	BOOTSTRAP_MAX(a, b)	((a) > (b) ? (a) : (b))
mach_msg_size_t bootstrap_msg_size =
	BOOTSTRAP_MAX(do_bootstrap_subsystem_MAX_MESSAGE,
		      BOOTSTRAP_MAX(do_service_subsystem_MAX_MESSAGE,
				    do_notify_subsystem_MAX_MESSAGE));

/*
 * Set when we should ask user for server path and arguments
 */
boolean_t	prompt = FALSE;

/*
 * Try to collocate all servers regardless of bootstrap.conf
 * flag (set via -k).
 */
boolean_t       collocation_autotry = FALSE;

/*
 * Prohibit using collocation, regardless of bootstrap.conf
 * flag (set via -u).
 */
boolean_t       collocation_prohibit = FALSE;

/*
 * I/O console synchronization
 */
pthread_mutex_t		io_mutex;
pthread_cond_t		io_condition;
boolean_t		io_in_progress;

/*
 * ── Waiting for a `-w' server to be up (#513) ────────────────────────
 *
 * 🔴 THE FLAG IS SET BY ONE THREAD AND WAITED ON BY ANOTHER, and until this
 * pair existed the waiter could not see it.  The `-w' loop used to run
 * mach_msg_server_once() on bootstrap_set and re-test the flag after each
 * message -- but bootstrap_service_thread() is receiving from that SAME port
 * set, so the message that sets the flag is as likely to be taken by the
 * service thread as by the waiter.  When it was, the waiter stayed blocked
 * inside mach_msg with no timeout, waiting for a message that had already
 * been delivered to somebody else, and the boot stopped where it stood.
 *
 * 🔑 It is the classic shape of two halves that have to agree: the condition
 * was correct, the wake-up was correct, and nothing connected them.  A server
 * that ANSWERS -- name_server, which sends bootstrap_completed() -- happened to
 * survive it, because its message usually reached the waiter; a server that
 * merely DIES could not, because the notification is one message and losing
 * the draw is permanent.
 *
 * ⚠️ Which is why the comment on bootstrap_service_thread() -- "the old in-line
 * mach_msg_server_once is kept for code-path compatibility but isn't exercised
 * by any current bootstrap.conf" -- was true when it was written and stopped
 * being true with #492, which put `-w' on the name server.
 */
static pthread_mutex_t	start_mutex;
static pthread_cond_t	start_condition;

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
 * A `-w' server is up -- because it said so, or because it died (#513).
 *
 * ⚠️ Every writer of bootstrap_completed goes through here.  There are three,
 * in three different threads, and one of them is a notification handler: a
 * plain store in any of them is a wake-up the waiter can miss.
 */
static void
server_mark_completed(struct server *sp)
{
	pthread_mutex_lock(&start_mutex);
	sp->bootstrap_completed = 1;
	pthread_cond_broadcast(&start_condition);
	pthread_mutex_unlock(&start_mutex);
}

/*
 * service_thread — runs the bootstrap demux loop on bootstrap_set so
 * the main thread can make synchronous RPCs (cap_request, netname_notify,
 * device_open_cap …) without deadlocking against children that need
 * bootstrap to answer their own bootstrap_ports / service_checkin /
 * bootstrap_get_module requests.  Started once, right after service_init.
 *
 * ⚠️ IT RECEIVES FROM bootstrap_set, WHICH IS WHY THE `-w' WAIT MUST NOT.
 * This comment used to say the SERVER_SERIALIZE_F path "isn't exercised by any
 * current bootstrap.conf", and that stopped being true with #492.  Two threads
 * receiving from one port set share the messages out between them, so a waiter
 * that also received here would lose the one it was waiting for whenever this
 * loop got it first.  See start_condition (#513).
 */
static void *
bootstrap_service_thread(void *arg)
{
	(void)arg;
	for (;;) {
		(void)mach_msg_server(bootstrap_demux,
				      bootstrap_msg_size,
				      bootstrap_set,
				      MACH_MSG_OPTION_NONE);
	}
	return NULL;
}

/*
 * #887: exceptions have a thread of their own, for two reasons.
 *
 * A thread that faults waits for the answer, so a fault in the only thread
 * that serves a port would wait for itself, in silence.  With its own thread
 * that is left to the code below, which does little.
 *
 * And bootstrap_msg_size is what a bootstrap request needs.  An exception
 * carries a thread state, which does not fit: the kernel would destroy the
 * message, MACH_RCV_TOO_LARGE, and the handler would never see it.
 */
static void *
bootstrap_exception_thread(void *arg)
{
	(void)arg;
	for (;;) {
		/*
		 * The larger of request and reply: the subsystem's maxsize is
		 * its largest reply, and a state exception's request is longer.
		 */
		(void)mach_msg_server(exc_server,
				      catch_exc_subsystem_MAX_MESSAGE,
				      bootstrap_exception_port,
				      MACH_MSG_OPTION_NONE);
	}
	return NULL;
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

/*
 * The root provisions itself, once, before the first capability it asks for
 * -- see the comment in bootstrap_enter_stage2(), where it was done and only
 * done.
 *
 * 🔴 #204: A LIST WITHOUT block_device_server REACHES NO STAGE 2, and the
 * other capability bootstrap asks for, the log's surface its drain draws on
 * (log_forwarder.c), went to the well-known port, which issues nothing of a
 * type cap_server models.  The tag 'GPU\0' it asked for before was issued
 * there to anyone, and hid it; the first boot of entry 74 with RESOURCE_GPU
 * drew no line of the log.  So it is asked before the drain too, and done
 * by whichever comes first.  Both run on the main thread.
 */
static void
bootstrap_provision_self(void)
{
	static int	done;

	if (done)
		return;
	done = 1;
	if (provision_cap_port_for_child(mach_task_self(), "bootstrap"))
		(void)task_get_special_port(mach_task_self(), TASK_CAP_PORT,
					    &mach_cap_port);
}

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

/*
 * Issue #186: convert a bootstrap.conf-style absolute path into a
 * stage-1 bundle key.  Bundle entries are stored without the boot
 * filesystem prefix ("bootstrap.conf", "name_server",
 * "modules/blk/ahci.so", ...).
 */
static const char *
to_bundle_key(const char *path)
{
	static const char prefix[] = "/dev/boot_device/mach_servers/";
	if (path == NULL)
		return NULL;
	if (strncmp(path, prefix, sizeof(prefix) - 1) == 0)
		return path + sizeof(prefix) - 1;
	if (path[0] != '/')
		return path;
	return NULL;
}

/*
 * boot_open_file — open a server binary by its bootstrap.conf path,
 * trying back ends in order: stage-0 multiboot bundle (Issue #186),
 * stage-2 BDS handle (Issue #185), stage-1 kernel master device port.
 */
int
boot_open_file(const char *path, struct file *fp)
{
	if (bundle_active()) {
		const char *key = to_bundle_key(path);
		if (key != NULL && bundle_open(key, fp) == 0)
			return 0;
	}
	if (stage2_active && bds_boot_handle != MACH_PORT_NULL) {
		const char *rel = strip_dev_prefix(path);
		if (rel != NULL)
			return open_file_on_port(bds_boot_handle, rel, fp);
	}
	return open_file(bootstrap_master_device_port, path, fp);
}

/*
 * cap_server_checked_in -- wait until cap_server has given bootstrap its
 * provisioning port, or is gone (#412, #744, #743).  Returns 1 once it has; 0
 * when cap_server was never started, or died first.
 *
 * 🔑 THE FACT IS THE PROVISIONING PORT NOW (#743).  It was the slot taken, and
 * cap_server gives the port right after it takes the slot; the port is what a
 * provisioning needs, since cap_provision_task answers on it and on nothing
 * else.
 *
 * 🔴 THE WAIT WAS A COUNT OF YIELDS, AND A COUNT OF YIELDS IS A DEADLINE.
 * #432 retried cap_provision two hundred times with a depressed yield between
 * the tries; #511 found KVM losing that race for cap_test in eight boots of
 * twelve and made it twenty thousand, "large enough that losing it means
 * something is wrong rather than merely slow".  #412's merge test (run
 * 38449516704) lost twenty thousand on GitHub's EPYC 9V45 under KVM in two
 * boots of 648, cap_server checking in on the next line of the log -- a race
 * no boot of another tree had lost there in 5500.  How long twenty thousand
 * yields last is what a yield costs, and that changes with the accelerator,
 * the host and the kernel: a bound that holds on one is a deadline on the next.
 *
 * 🔑 So the wait ends on a FACT, as stage 2's does (#520).  A server listed
 * BEFORE cap_server is not waited for at all, which is what the bound was for:
 * no boot hangs on a server behind it in the queue.
 *
 * 🔴 AND THE FACT WAS A NAME (#744).  It was cap_server's name checked in with
 * the name server, which any task could check in first; the name server now
 * publishes "cap_server" before anyone can ask, so the name says nothing about
 * cap_server.  What does is bootstrap's own: the service thread handing
 * cap_server its slot (do_service_checkin()), or the notification of its
 * death.  Each sets its flag and wakes this wait (bootstrap_wake()), so there
 * is no polling period left either.  A request to the slot's port waits in its
 * queue until cap_server serves it.
 */
static int
cap_server_checked_in(void)
{
	static int	checked_in;
	int		up;

	if (checked_in)
		return 1;
	if (cap_server_sp == NULL)
		return 0;

	pthread_mutex_lock(&start_mutex);
	while (cap_provisioner == MACH_PORT_NULL &&
	       !(cap_server_sp->flags & SERVER_DIED_F))
		pthread_cond_wait(&start_condition, &start_mutex);
	up = cap_provisioner != MACH_PORT_NULL &&
	     !(cap_server_sp->flags & SERVER_DIED_F);
	pthread_mutex_unlock(&start_mutex);

	checked_in = up;
	return up;
}

/*
 * provision_cap_port_for_child — see forward declaration.
 *
 * Lookup the manifest in the boot bundle as "<symtab>.cmf"; if found
 * and well-formed, ask cap_server for a per-task cap_port and stamp
 * it as TASK_CAP_PORT on the child.  Missing manifest is the common
 * case (no .cmf shipped for legacy / unmigrated servers) — silently
 * skip.  Everything else is logged but non-fatal: a child without
 * TASK_CAP_PORT is refused every capability it asks for (#511).
 */
static int
provision_cap_port_for_child(task_port_t child_task,
			     const char *symtab_name)
{
	char		path[BOOT_BUNDLE_NAME_MAX];
	struct file	f;
	void		*blob = NULL;
	size_t		sz;
	int		r;
	mach_port_t	cap_port = MACH_PORT_NULL;
	kern_return_t	kr;

	if (!bundle_active() || symtab_name == NULL || *symtab_name == '\0')
		return 0;

	/*
	 * 🔥 libcap REACHES cap_server THROUGH `name_server_port', AND THIS
	 * FILE WIRED IT IN STAGE 2 -- which runs after every stage-1 task has
	 * already been created.  So during the only window in which a manifest
	 * can be installed, bootstrap's own name-server slot was null and the
	 * lookup could not succeed however long it waited.
	 *
	 * ⚠️ The comment in bootstrap_stage2() explains exactly why the slot
	 * needs wiring -- "mach_init_ports never populates it for bootstrap
	 * (no TASK_BOOTSTRAP_PORT to inherit from)" -- and wires it three
	 * hundred lines and one boot phase away from the caller that needs it
	 * first.  Nothing noticed, because until #432 shipped a .cmf this
	 * function returned before ever reaching a cap_server call.
	 */
	if (name_server_port == MACH_PORT_NULL)
		name_server_port = bootstrap_name_server_port();

	if (snprintf(path, sizeof(path), "%s.cmf", symtab_name)
	    >= (int)sizeof(path))
		return 0;	/* name too long for our path buffer */

	r = bundle_open(path, &f);
	if (r != 0)
		return 0;	/* expected for unmigrated servers */

	sz = file_size(&f);
	if (sz == 0 || sz > CAP_MANIFEST_MAX_BYTES) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: %s: manifest blob size %u out of range\n",
		       program_name, symtab_name, (unsigned)sz);
		BOOTSTRAP_IO_UNLOCK();
		close_file(&f);
		return 0;
	}

	blob = malloc(sz);
	if (!blob) {
		close_file(&f);
		return 0;
	}
	r = read_file(&f, 0, (vm_offset_t)blob, sz);
	close_file(&f);
	if (r != 0) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: %s: manifest read failed (%d)\n",
		       program_name, symtab_name, r);
		BOOTSTRAP_IO_UNLOCK();
		free(blob);
		return 0;
	}

	/*
	 * 🔥 cap_server IS A TASK THIS FILE STARTED.  #216 provisions at
	 * task-CREATION time and cap_server is itself created here, so the
	 * first child with a manifest is offered one before cap_server is
	 * there.  Until #744 cap_provision then answered CAP_ERR_INTERNAL, and
	 * the task ran WITHOUT its manifest, refused everything it would have
	 * allowed (#511).
	 *
	 * ⚠️ INVISIBLE UNTIL #432 SHIPPED THE FIRST .cmf.  Nothing had a
	 * manifest, so this call had never once been reached with a blob to
	 * hand over.
	 *
	 * 🔑 SINCE #744 THE WAIT NO LONGER DECIDES THAT.  The slot's port is
	 * bootstrap's until cap_server takes it: a request sent before then
	 * waits in its queue, and one to a slot whose cap_server died first is
	 * refused (service_cap_server_refuse()).  With the wait taken out and
	 * cap_server's check-in held back 10 s, cap_test had its manifest in 4
	 * boots of 4.  The wait spares a call that could only be refused; how
	 * it ends is cap_server_checked_in()'s business.
	 */
	if (cap_server_checked_in())
		kr = cap_provision(cap_provisioner, child_task, blob,
				   (unsigned int)sz, &cap_port);
	else
		kr = CAP_ERR_INTERNAL;

	free(blob);
	if (kr != KERN_SUCCESS || cap_port == MACH_PORT_NULL) {
		BOOTSTRAP_IO_LOCK();
		if (cap_server_sp == NULL)
			printf("%s: %s: no per-task cap port — it is listed "
			       "ahead of cap_server, so there was nobody to "
			       "ask.  Its manifest goes unread and any "
			       "capability it wants would be refused\n",
			       program_name, symtab_name);
		else if (cap_server_sp->flags & SERVER_DIED_F)
			printf("%s: %s: cap_server exited before it checked in "
			       "its name — this task ships a manifest and will "
			       "run without one, so every capability it asks "
			       "for is refused\n",
			       program_name, symtab_name);
		else
			printf("%s: %s: cap_provision_task failed (%d) — it "
			       "ships a manifest and will run without one, so "
			       "every capability it asks for is refused\n",
			       program_name, symtab_name, kr);
		BOOTSTRAP_IO_UNLOCK();
		return 0;
	}

	kr = task_set_special_port(child_task, TASK_CAP_PORT, cap_port);
	if (kr != KERN_SUCCESS) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: %s: task_set_special_port(TASK_CAP_PORT) failed (%d)\n",
		       program_name, symtab_name, kr);
		BOOTSTRAP_IO_UNLOCK();
		(void)mach_port_deallocate(mach_task_self(), cap_port);
		return 0;
	}

	BOOTSTRAP_IO_LOCK();
	printf("%s: %s: TASK_CAP_PORT=0x%x (manifest %u bytes)\n",
	       program_name, symtab_name, (unsigned)cap_port,
	       (unsigned)sz);
	BOOTSTRAP_IO_UNLOCK();

	/*
	 * 🔴 AND OURS GOES BACK (#743).  The task holds the port now, in its
	 * TASK_CAP_PORT, and this copy was the second reason no per-task port
	 * could ever have no senders: bootstrap kept one for every task it
	 * provisioned, itself included, and cap_server could never learn that a
	 * task was gone.
	 */
	(void)mach_port_deallocate(mach_task_self(), cap_port);

	/*
	 * And checked, because nothing else can see it: a right kept here is a
	 * sender no other task can count, and cap_server only ever learns of
	 * the last one going.
	 */
	{
		mach_port_type_t	type;

		if (mach_port_type(mach_task_self(), cap_port, &type)
		    == KERN_SUCCESS && (type & MACH_PORT_TYPE_SEND)) {
			BOOTSTRAP_IO_LOCK();
			printf("%s: %s: still holds a send right to its "
			       "TASK_CAP_PORT after giving it back — WRONG "
			       "(#743)\n", program_name, symtab_name);
			BOOTSTRAP_IO_UNLOCK();
		}
	}
	return 1;
}

/*
 * Bootstrap task.
 * Runs in user space.
 *
 * Called as 'bootstrap [bootstrap-flags]'
 *
 */
int
main(int argc, char **argv)
{
	kern_return_t	kr;
	task_port_t		user_task;
	thread_port_t		user_thread;
	mach_port_t		prev_port;
	int			i;
	char			pathname[PATH_MAX];
	char			*ptr;
	char			*config_data;
	size_t			config_size;
	struct server	        *sp;
	int			result;
	mach_port_t		root_ledger_wired, root_ledger_paged;
	mach_port_t		security_port;
	boolean_t		retry;
	mach_msg_type_number_t	count;
	struct file		f;

	/*
	 * Initialize synchronization
	 */
	pthread_cond_init(&io_condition, NULL);
	pthread_mutex_init(&io_mutex, NULL);
	pthread_cond_init(&start_condition, NULL);
	pthread_mutex_init(&start_mutex, NULL);

	/*
	 * Get master host and device ports.  #620: the root ledgers and the
	 * host security port come too, and are given straight back: bootstrap
	 * hands them to no task and has no use for them itself.
	 */
	kr = bootstrap_ports(bootstrap_port,
			     &bootstrap_master_host_port,
			     &bootstrap_master_device_port,
			     &root_ledger_wired,
			     &root_ledger_paged,
			     &security_port);
	if (kr != KERN_SUCCESS) 
	    panic(my_name);
	(void) mach_port_deallocate(mach_task_self(), root_ledger_wired);
	(void) mach_port_deallocate(mach_task_self(), root_ledger_paged);
	(void) mach_port_deallocate(mach_task_self(), security_port);

	/*
	 * Initialize console and reboot services
	 */
	printf_init(bootstrap_master_device_port);
	panic_init(bootstrap_master_host_port);

	/*
	 * #964: the driver's port, for the drivers the HAL makes.  Without it
	 * the drivers' bootstrap port answers no device port, and no driver
	 * reaches its device; the servers of bootstrap.conf do not need it.
	 */
	kr = device_driver_port(bootstrap_master_device_port,
				&bootstrap_driver_device_port);
	if (kr != KERN_SUCCESS) {
	    bootstrap_driver_device_port = MACH_PORT_NULL;
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: the kernel gave no driver's port (0x%x): no driver "
		   "can reach its device (#964)\n", my_name, kr);
	    BOOTSTRAP_IO_UNLOCK();
	}

	/*
	 * Issue #186: scan argv for --bundle=ADDR,SIZE injected by the
	 * kernel when a stage-1 multiboot bundle (mod[1]) was provided.
	 * Remove the option from argv before handing off to parse_args
	 * so the legacy switch parser does not stumble on it.
	 */
	{
		int j, k;
		/*
		 * ⚠️ uintptr_t and not uint32_t: this is where the bundle was
		 * MAPPED, and the kernel prints it with %lx (#422).  strtoul
		 * already returns a wide enough value on both machines -- what
		 * truncated was the cast into a 32-bit variable, which on this
		 * target reads as a plausible address rather than a failure.
		 * The SIZE stays 32-bit, because the offsets inside the bundle
		 * are (see bundle.h).
		 */
		uintptr_t baddr = 0;
		uint32_t bsize = 0;
		for (j = 1; j < argc; j++) {
			if (strncmp(argv[j], "--bundle=", 9) != 0)
				continue;
			char *end = NULL;
			baddr = (uintptr_t) strtoul(argv[j] + 9, &end, 0);
			if (end != NULL && *end == ',')
				bsize = (uint32_t) strtoul(end + 1, NULL, 0);
			for (k = j; k < argc - 1; k++)
				argv[k] = argv[k + 1];
			argv[--argc] = NULL;
			break;
		}
		if (baddr != 0 && bsize != 0)
			(void) bundle_init(baddr, bsize);
	}

	/*
	 * #488: this task's own name, from the frame the kernel built rather
	 * than from a constant below.
	 *
	 * It was `"(bootstrap)"' -- correct, and correct for the wrong reason:
	 * it was right because this program happens to be the one the kernel
	 * starts, not because anything had asked.  Taking it from argv[0]
	 * makes every `bootstrap: ...' line in every boot log the consumer
	 * that tests the kernel's half of #488, on both machines, for free.
	 *
	 * The constant stays as the fallback, for a kernel that starts this
	 * task without a frame -- which is what every kernel did until today.
	 */
	if (argc > 0 && argv != 0 && argv[0] != 0 && argv[0][0] != '\0')
		program_name = (char *) boot_program_name(argv[0]);

	parse_args(argc, argv, pathname);

	/*
	 *	This task will become the bootstrap task.
	 */
	bootstrap_self = mach_task_self();

	/*
	 *	Initialize the exception port.
	 */
	kr = mach_port_allocate(bootstrap_self, MACH_PORT_RIGHT_RECEIVE,
				&bootstrap_exception_port);
	if (kr != KERN_SUCCESS)
	    panic(my_name);

	kr = mach_port_allocate(bootstrap_self, MACH_PORT_RIGHT_PORT_SET,
				&bootstrap_set);
	if (kr != KERN_SUCCESS)
	    panic(my_name);

	/*
	 * Initialize the security token for device operations
	 */
	count = TASK_SECURITY_TOKEN_COUNT;
	kr = task_info(bootstrap_self, TASK_SECURITY_TOKEN,
		       (task_info_t)&bootstrap_security_token, &count);
	if (kr != KERN_SUCCESS)
	    panic(my_name);

	/*
	 * #620: the console a task without the master device port prints on,
	 * opened before any server starts, since a server's first printf can
	 * come before anything else it does.  A failure is said and kept:
	 * bootstrap_console() then answers it to whoever asks.
	 */
	console_open_kr = device_open(bootstrap_master_device_port,
				      MACH_PORT_NULL, D_READ | D_WRITE,
				      bootstrap_security_token,
				      (char *)"console",
				      &bootstrap_console_port);
	if (console_open_kr != KERN_SUCCESS) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: the console for tasks without the master device "
		   "port did not open: %s (%d) -- they cannot print (#620)\n",
		   program_name, mach_error_string(console_open_kr),
		   (int)console_open_kr);
	    BOOTSTRAP_IO_UNLOCK();
	}

	/*
	 *  Have a reply port for dead-name notification.
	 *  TODO: implement automatic service restart on MACH_NOTIFY_DEAD_NAME.
	 */
	kr = mach_port_allocate(bootstrap_self, MACH_PORT_RIGHT_RECEIVE,
				&bootstrap_notification_port);
	if (kr != KERN_SUCCESS)
		panic(my_name);

	kr = mach_port_move_member(bootstrap_self,
				   bootstrap_notification_port,
				   bootstrap_set);
	if (kr != KERN_SUCCESS)
		panic(my_name);

	/* #964: the drivers' bootstrap port, in the set its answers come from */
	drivers_server.symtab_name = "a driver";
	drivers_server.server_name = "(the drivers' bootstrap port)";
	drivers_server.flags = SERVER_DRIVER_F;
	drivers_server.bootstrap_port = server_bootstrap_port_make();

	/*
	 * Allocate the service server ports and add them to our
	 * port set.
	 */
	service_init();

	/*
	 * #995: and the notifications it does not ask for, on the port it asks
	 * for its servers' deaths on and on the one it asks for its service
	 * ports' on, made here, where both are in the set the service thread
	 * receives from.  #1037: a development build's only.
	 */
#ifndef NDEBUG
	notify_selftest();
#endif

	/*
	 * #744: libcap asks the cap_server bootstrap starts, not a name.  Every
	 * child finds the port in its registered ports, and bootstrap, whose own
	 * were read before it made them, is told here.
	 */
	urmach_cap_server_port = bootstrap_cap_server_port();

	/*
	 * task_set_exception_ports requires a send right (and
	 * task_set_bootstrap_port too: server_bootstrap_port_make()).
	 */
	(void) mach_port_insert_right(bootstrap_self, bootstrap_exception_port,
				      bootstrap_exception_port,
				      MACH_MSG_TYPE_MAKE_SEND);

	/*
	 * Change our exception port.
	 *
	 * #887: the flavor has to be one the kernel can read, as for the
	 * tasks we start.  This one was 0, so that no fault of ours ever
	 * reached catch_exception_raise_state_identity().
	 */
	kr = task_set_exception_ports(bootstrap_self,
				      EXC_MASK_ALL &
				      ~(EXC_MASK_SYSCALL |
					EXC_MASK_MACH_SYSCALL),
				      bootstrap_exception_port,
				      EXCEPTION_STATE_IDENTITY,
				      MACHINE_THREAD_STATE);
	if (kr != KERN_SUCCESS)
	    panic("task_set_exception_ports %d", kr);
	{
		pthread_t exc_th;
		pthread_create(&exc_th, NULL,
			       bootstrap_exception_thread, NULL);
		pthread_detach(exc_th);
	}

#ifndef NDEBUG
	datadev_selftest();			/* #1005 */
#endif

	/*
	 * Read our configuration file.
	 */
	config_size = strlen(default_config);
	config_data = malloc(config_size+1);
	memcpy(config_data, default_config, config_size+1);
	retry = FALSE;

	for (;;) {
	    char *conf;
	    size_t size;
	    int line;

	    if (prompt || retry) {
		char newpath[PATH_MAX];

		BOOTSTRAP_IO_LOCK();
		printf("Configuration file (or 'builtin'): ");
		safe_gets(pathname, newpath, sizeof(newpath));
		BOOTSTRAP_IO_UNLOCK();
		if (strcmp(newpath, "builtin") == 0) {
		    config_size = strlen(default_config);
		    config_data = malloc(config_size+1);
		    memcpy(config_data, default_config, config_size+1);
		    
			if (parse_config_file(config_data, config_size) >= 0)
				panic("Error in bootstrap builtin configuration\n");
		    
			break;
		}
		if (newpath[0] != '\0')
		    strlcpy(pathname, newpath, sizeof(pathname));
	    }
	    memset((char *)&f, 0, sizeof(f));
	    /*
	     * Configuration file is read before any server has started, so
	     * stage 2 is not yet active here.  boot_open_file() correctly
	     * falls through to the kernel-IDE path.
	     */
	    result = boot_open_file(pathname, &f);
	    if (result != 0) {
		if (!retry && !prompt) {
		    /*
		     * First attempt failed and we are not interactive.
		     * Fall back to the builtin configuration instead of
		     * looping forever waiting for console input.
		     */
		    BOOTSTRAP_IO_LOCK();
		    printf("Configuration file not found; using builtin\n");
		    BOOTSTRAP_IO_UNLOCK();
		    if (parse_config_file(config_data, config_size) >= 0)
			panic("Error in bootstrap builtin configuration\n");
		    break;
		}
	        BOOTSTRAP_IO_LOCK();
		printf("\nERROR: bootstrap task cannot find configuration file, please make sure that\n");
		printf("       your boot device and partition is correctly specified.\n");
		printf("\n");
	        BOOTSTRAP_IO_UNLOCK();
		/* Loop back around, prompting for everything */
		retry=TRUE;
		continue;
	    }
	    size = file_size(&f);
	    conf = malloc(size+1);
	    conf[size] = 0;
	    result = read_file(&f, 0, (vm_offset_t) conf, size);
	    close_file(&f);
	    if (result != 0) {
		free(conf);
		BOOTSTRAP_IO_LOCK();
		printf("Error reading configuration file\n");
		BOOTSTRAP_IO_UNLOCK();
		if (!retry)
		    retry = TRUE;
		continue;
	    }

	    config_data = conf;
	    config_size = size;
            switch (line = parse_config_file(config_data, config_size)) {
            default:
                if (!retry)
                    retry = TRUE;
		free(conf);
		BOOTSTRAP_IO_LOCK();
                printf("Syntax error in configuration file (line %d)\n",
		       line);
		BOOTSTRAP_IO_UNLOCK();
                continue;

            case 0:
		BOOTSTRAP_IO_LOCK();
                printf("Empty bootstrap configuration file\n");
		BOOTSTRAP_IO_UNLOCK();
                break;

            case -1:
                break;
            }
            break;
 	}

	/*
	 * #995: a request naming no task finds no server.  The configuration is
	 * read and no server is made: every task port is null, so a handler
	 * that took a null task for a server's would find the first here.  The
	 * two handlers that find a server by the task a request names are asked
	 * as a request would ask them, and what they answer is said (the fifth
	 * and sixth review rounds of 24/11).
	 */
	{
	    vm_offset_t args = 0;
	    mach_msg_type_number_t args_count = 0;
	    kern_return_t ka, kc;

	    ka = do_bootstrap_arguments(MACH_PORT_NULL, MACH_PORT_NULL, &args,
					&args_count);
	    if (ka == KERN_SUCCESS && args != 0)
		(void)vm_deallocate(mach_task_self(), args,
				    round_page(args_count));
	    kc = do_bootstrap_completed(MACH_PORT_NULL, MACH_PORT_NULL);
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: a request naming no task, before any server is made: "
		   "its arguments 0x%x, its completion 0x%x, where 0x%x "
		   "refuses%s (#995)\n", program_name, ka, kc,
		   KERN_INVALID_ARGUMENT,
		   ka == KERN_INVALID_ARGUMENT && kc == KERN_INVALID_ARGUMENT ?
		   "" : " -- WRONG, a server was found by no task");
	    BOOTSTRAP_IO_UNLOCK();
	}

	/*
	 * Start data_device thread
	 */
	if (ndatadev > 0) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: started\n", data_name);
	    BOOTSTRAP_IO_UNLOCK();
	    {
		pthread_t data_th;
		pthread_create(&data_th, NULL,
			       (void *(*)(void *))data_device_loop, (void *)0);
		pthread_detach(data_th);
	    }
	}

	/*
	 * Issue #185: spin up the demuxer thread BEFORE launching any
	 * server.  Children need bootstrap to answer bootstrap_ports /
	 * service_checkin RPCs as part of their own startup; once the
	 * main thread starts blocking on synchronous RPCs in stage 2
	 * those answers must keep flowing in parallel.
	 */
	{
		pthread_t svc_th;
		pthread_create(&svc_th, NULL,
			       bootstrap_service_thread, NULL);
		pthread_detach(svc_th);
	}

#ifndef NDEBUG
	empty_reply_selftest();			/* #1000: answered by svc_th */
#endif

	/*
	 * #744: with no cap_server in bootstrap.conf, nobody takes its slot,
	 * and what waits there would wait for ever.
	 */
	for (i = 0; i < nservers; i++)
	    if (strcmp(servers[i].symtab_name, "cap_server") == 0)
		break;
	if (i == nservers)
	    service_cap_server_refuse();

	/*
	 * Start all servers
	 */
	for (i = 0; i < nservers; i++) {
	    struct objfmt ofmt;
	    char newpath[PATH_MAX];

	    retry = FALSE;
	    while (1) {
	    sp = &servers[i];
	    /* If -a was seen in bootstrap args then prompt for
	     * the name and path of the server. 
	     */
	    if (prompt || retry) {
		char oldpath[PATH_MAX];
		const char *p1;
		char *p2;

		BOOTSTRAP_IO_LOCK();
		printf("%s: ", sp->symtab_name);
		for (p1 = sp->server_name, p2 = oldpath;
		     p1 < sp->server_name + sp->args_size;
		     p1++, p2++) {
			if (*p1 == '\0')
				*p2 = ' ';
			else if (*p1 == ' ') {
				*p2++ = '\\';
				*p2 = *p1;
			} else
				*p2 = *p1;
		}
		*p2 = '\0';		
		safe_gets(oldpath, newpath, sizeof(newpath));
		BOOTSTRAP_IO_UNLOCK();
	    } else {
		newpath[0] = 0;
	    }

	    parse_path(sp, newpath);

	    BOOTSTRAP_IO_LOCK();
	    printf("%s: loading %s\n", program_name, sp->server_name);
	    BOOTSTRAP_IO_UNLOCK();

	    /*
	     * Open the file and validate its format
	     */
	    memset((char *)&f, 0, sizeof (f));
	    /*
	     * Issue #185: stage-2 path kicks in once block_device_server
	     * has been loaded — see end of this loop iteration.
	     */
	    result = boot_open_file(sp->server_name, &f);
	    if (result != 0) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: unable to open file (result = %d)\n",
		       program_name, result);
		BOOTSTRAP_IO_UNLOCK();
		retry = TRUE;
		continue;
	    }
	    result = ex_get_header(&f, &ofmt);
	    close_file(&f);
	    if (result) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: unloadable file format (result = 0x%x)\n",
		       program_name, result);
		BOOTSTRAP_IO_UNLOCK();
		retry = TRUE;
		continue;
	    }

	    /*
	     * Create a task and thread to run a server
	     * If SERVER_IN_KERNEL_F is set, TRY to collocate the
	     * server.  If it is not loadable by the kernel, then
	     * turn off the flag and load it in user-space.
	     */
	    if (!(sp->flags & SERVER_IN_KERNEL_F))
		map_init(&sp, FALSE);
	    if (collocation_autotry || (sp->flags & SERVER_IN_KERNEL_F)) {
	        if (!collocation_prohibit) {
		    if (!(sp->flags & SERVER_IN_KERNEL_F))
			map_init(&sp, TRUE);
		    if (is_kernel_loadable(sp, &ofmt))
			sp->flags |= SERVER_IN_KERNEL_F;
		    else {
			sp->flags &= ~SERVER_IN_KERNEL_F;
			map_init(&sp, FALSE);
		    }
		}
		else {
		    sp->flags &= ~SERVER_IN_KERNEL_F;
		}
		if (sp->flags & SERVER_IN_KERNEL_F) {
		    /*
		     * #752: kernel_task_create now takes the privileged host
		     * port as the authority.  bootstrap holds it as
		     * bootstrap_master_host_port, so collocation still loads.
		     */
		    kr = kernel_task_create(bootstrap_self,
					    bootstrap_master_host_port,
					    sp->mapbase, sp->mapsize,
					    &user_task);
		    sp->mapend = sp->mapbase + sp->mapsize;
	        }
		else {
		    kr = task_create(bootstrap_self, (ledger_port_array_t)0, 0,
				     FALSE, &user_task);
		}
	    } else {
		    kr = task_create(bootstrap_self, (ledger_port_array_t)0, 0,
				     FALSE, &user_task);
	    }
			
	    if (kr != KERN_SUCCESS)
		panic("[kernel_]task_create %d", kr);

	    sp->task_port = user_task;
	    kr = task_set_exception_ports(user_task,
					  EXC_MASK_ALL &
					  ~(EXC_MASK_SYSCALL |
					    EXC_MASK_MACH_SYSCALL),
					  bootstrap_exception_port,
					  EXCEPTION_STATE_IDENTITY, 
					  MACHINE_THREAD_STATE);
	    if (kr != KERN_SUCCESS) {
		    BOOTSTRAP_IO_LOCK();
		    printf("%s: task_set_exception_ports returned 0x%x",
			   program_name, kr);
		    BOOTSTRAP_IO_UNLOCK();
	    }
		    
	    /*
	     * #620: a bootstrap port of its own, recorded before the task has
	     * a thread, so that whatever it asks arrives on a port that says
	     * which server it is.  A task it creates inherits the port, and
	     * with it what this server is given: that is the server's
	     * authority to pass on, as it could pass on the ports themselves.
	     */
	    sp->bootstrap_port = server_bootstrap_port_make();
	    kr = task_set_bootstrap_port(user_task, sp->bootstrap_port);

	    if (kr != KERN_SUCCESS)
		panic("task_set_bootstrap_port 0x%x", kr);
	    (void) mach_port_deallocate(bootstrap_self, sp->bootstrap_port);

	    /*
	     * #216 v2.1 — best-effort per-task cap_port provisioning.
	     * Servers with a "<symtab>.cmf" manifest in the boot bundle
	     * get a TASK_CAP_PORT stamped on them now, before thread
	     * creation so libmach init reads it on the first instruction.
	     * The call is a silent no-op for unmigrated servers; one with
	     * a manifest, listed after cap_server, waits until cap_server
	     * has taken its slot or died (cap_server_checked_in(), #412).
	     */
	    (void)provision_cap_port_for_child(user_task, sp->symtab_name);

	    /*
	     * Recorded AFTER the child is created, because what matters to the
	     * next one is that the server exists to be asked -- not that it has
	     * finished starting, which is what the wait inside the call above
	     * is for.
	     */
	    if (strcmp(sp->symtab_name, "cap_server") == 0) {
		cap_server_sp = sp;
		/*
		 * #744: the kernel takes its HMAC key from this task and no
		 * other, told before the task has a thread.  It used to take it
		 * from whichever task installed a key first.
		 */
		kr = urmach_cap_server_set(bootstrap_master_host_port, user_task);
		if (kr != KERN_SUCCESS) {
		    BOOTSTRAP_IO_LOCK();
		    printf("%s: urmach_cap_server_set failed (%d): no task may "
			   "install the capability key\n", program_name, kr);
		    BOOTSTRAP_IO_UNLOCK();
		}
	    }

	    kr = thread_create(user_task, &user_thread);
	    if (kr != KERN_SUCCESS)
		panic("thread_create 0x%x", kr);

	    strlcpy(pathname, sp->symtab_name, sizeof(pathname));
	    strlcat(pathname, "_name", sizeof(pathname));
	    ptr = getenv(pathname);
	    if (ptr != NULL)
		parse_path(sp, ptr);

#ifdef DEBUG
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: Task created for server %d: %s\n",
		   program_name, i, sp->server_name);
	    BOOTSTRAP_IO_UNLOCK();
#endif	    
	    /*
	     * Load the server.
	     */
	    kr = boot_load_program(bootstrap_master_host_port,
				   bootstrap_master_device_port,
				   user_task,
				   user_thread,
				   sp->flags,
				   sp->symtab_name, 
				   sp->server_name,
				   sp->mapend);

	    /*
	     * If we couldn't load the server, prompt and
	     * loop around for another try.
	     */
	    if (kr != 0) {
		BOOTSTRAP_IO_LOCK();
		printf("boot_load_program failed - %d\n", kr);
		BOOTSTRAP_IO_UNLOCK();
		kr = task_terminate(user_task);
		if (kr != KERN_SUCCESS) {
		    BOOTSTRAP_IO_LOCK();
		    printf("Failure terminating task - %d\n", kr);
		    BOOTSTRAP_IO_UNLOCK();
		}
		retry = TRUE;
		continue;
	    }
#ifdef DEBUG
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: Server loaded %d: %s\n",
		   program_name, i, sp->server_name);
	    BOOTSTRAP_IO_UNLOCK();
#endif	    

	    /*
	     *  TODO: implement automatic service restart on MACH_NOTIFY_DEAD_NAME.
	     *
	     * #1199: with sync TRUE, so that a server whose task has ended by
	     * now is one that died, said and waited for as any other.
	     */
	    kr = mach_port_request_notification(bootstrap_self,
						sp->task_port,
						MACH_NOTIFY_DEAD_NAME,
						TRUE,
						bootstrap_notification_port,
						MACH_MSG_TYPE_MAKE_SEND_ONCE,
						&prev_port);
	    if (kr != KERN_SUCCESS)
		panic("request_notification %d", kr);

	    /*
	     * Start up the thread
	     */
	    kr = thread_resume(user_thread);
	    if (kr != KERN_SUCCESS) {
		/* Its death notice comes, and ends the wait below (#1199). */
		BOOTSTRAP_IO_LOCK();
		printf("%s: '%s' not started (0x%x): ended\n",
		       program_name, sp->server_name, kr);
		BOOTSTRAP_IO_UNLOCK();
		(void) task_terminate(sp->task_port);
	    }

	    /*
	     * If we are supposed to wait for this server to start up, wait
	     * until it says so with bootstrap_completed() -- or until it dies,
	     * which bootstrap_notify_dead_name() reports the same way.
	     *
	     * 🔴 WAIT ON THE FLAG AND NOT ON A MESSAGE (#513).  This loop used
	     * to run mach_msg_server_once() on bootstrap_set and re-test the
	     * flag after each message it handled itself.  bootstrap_service_thread
	     * receives from that same port set, so whichever thread got to the
	     * message decided whether this one ever woke: with the service
	     * thread taking it, the flag was set and this loop stayed blocked
	     * inside mach_msg with no timeout, for ever.
	     *
	     * ⚠️ A server that ANSWERS mostly survived that -- its reply is an
	     * RPC this thread was likely to be the one receiving.  A server that
	     * merely DIES could not: the dead-name notification is a single
	     * message, and losing the draw once is losing it permanently.  The
	     * boot then stopped with no panic and nothing printed, which is the
	     * shape of failure this is worst at.
	     */
	    if (sp->flags & SERVER_SERIALIZE_F) {
		pthread_mutex_lock(&start_mutex);
		while (!sp->bootstrap_completed)
		    pthread_cond_wait(&start_condition, &start_mutex);
		pthread_mutex_unlock(&start_mutex);
	    }
	    (void) mach_port_deallocate(bootstrap_self, user_thread);

	    /*
	     * Issue #185: once block_device_server has been launched, stop
	     * reading further server binaries via the in-kernel IDE driver.
	     * bootstrap_enter_stage2() blocks until BDS publishes the boot
	     * partition under the stable netname, then mints a long-lived
	     * cap-authenticated handle that boot_open_file() will use for
	     * every subsequent load in this loop.
	     */
	    /*
	     * ⚠️ And only if anything is still to be loaded (#520).  Stage 2
	     * exists to serve the servers that come AFTER the block device
	     * server; when it is last -- which it is on x86-64 today -- there
	     * is nothing to open through the handle, and entering would be
	     * blocking for a capability nobody will use.
	     */
	    if (!stage2_active &&
		strcmp(sp->symtab_name, "block_device_server") == 0) {
		if (i + 1 < nservers)
		    bootstrap_enter_stage2(sp);
		else
		    printf("%s: stage-2 not entered: nothing follows "
			   "block_device_server, so no load needs the disk\n",
			   program_name);
	    }

	    break;
	    } /* end retry loop */

	} /* end foreach server */

	/*
	 *	Deallocate the excess send rights.
	 */
	(void) mach_port_deallocate(bootstrap_self, bootstrap_exception_port);

	BOOTSTRAP_IO_LOCK();
	printf("%s: started\n", program_name);
	BOOTSTRAP_IO_UNLOCK();

	/*
	 * Issue #198: with every bootstrap.conf server now up, hand off
	 * on-screen logging to gpu_server.  No-op (and harmless) when
	 * gpu_server isn't in the bundle — log_forwarder_init() returns
	 * < 0 and no drain is started.  #204: provisioned first, as the
	 * drain's capability for the log's surface is the manifest's to give.
	 */
	bootstrap_provision_self();
	(void)log_forwarder_init();

	/*
	 * Issue #185: the demuxer is now owned by bootstrap_service_thread.
	 * Park the main thread on a private receive port that will never
	 * see a message — running a second mach_msg_server loop here would
	 * race the service thread for messages on bootstrap_set.
	 */
	{
		mach_port_t park_port = MACH_PORT_NULL;
		mach_msg_header_t hdr;
		(void)mach_port_allocate(bootstrap_self,
					 MACH_PORT_RIGHT_RECEIVE, &park_port);
		for (;;)
			(void)mach_msg(&hdr, MACH_RCV_MSG, 0, sizeof(hdr),
				       park_port, MACH_MSG_TIMEOUT_NONE,
				       MACH_PORT_NULL);
	}
}

void
parse_path(struct server *sp, const char *np)
{
	char *newpath, *p, *endp, *slash;
	const char *cp;
	const char *op, *endop;

	op = sp->server_name;
	endop = sp->server_name + sp->args_size;
	p = newpath = malloc(PATH_MAX);
	endp = newpath + PATH_MAX - 1;

	/* before parsing path, check for any per-server boot options */
	np = parse_boot_args((char**) &np, &sp);

	while (isspace(*np))
	    np++;
	if (*np == '-') {
	    while (p < endp && (*p++ = *op++))
		;
	} else if (*np) {
	    if (*np == '/') {
		if (strncmp(np, "/dev/", 5) != 0) {
		    cp = "/dev/boot_device";
		    while (*cp && p < endp)
			*p++ = *cp++;
		}
		while (*op++)
		    ;
	    } else {
		slash = p;
		while (p < endp && (*p = *op++))
		    if (*p++ == '/')
			slash = p;
		if (p == slash) {
		    cp = "/dev/boot_device/mach_servers/";
		    while (*cp && p < endp)
			*p++ = *cp++;
		} else
		    p = slash;
	    }
	    while (*np && !isspace(*np) && p < endp)
		*p++ = *np++;
	    *p++ = 0;
	    while (isspace(*np))
		np++;
	}
	if (*np == 0) {
	    if (endop - op > 0) {
		size_t remain = endop - op;
		if (remain > (size_t)(endp - p))
		    remain = endp - p;
		memcpy(p, op, remain);
		p += remain;
	    }
	} else {
	    for (;;) {
		while (*np && !isspace(*np) && p < endp) {
		    if (*np == '\\') {
			/* Skip the backslash and take next char blindly */
			np++;
			if (!*np)	/* ... except if it doesn't exist */
			    break;
		    } else if (*np == '"') {
			/* quoted string */
			np++;
			while (*np && *np != '"' && p < endp) {
			    *p++ = *np++;
			}
			np++;
			continue;
		    }
		    *p++ = *np++;
		}
		while (*np && isspace(*np))
		    np++;
		if (*np == 0)
		    break;
		if (p < endp)
		    *p++ = 0;
	    }
	}
	sp->server_name = newpath;
	sp->args_size = p - newpath;
}

/* Parse the per-server/request bootstrap arguments */
char* 
parse_boot_args(char **data, struct server **sp)
{
    char* ptr = *data;
	unsigned int val;

    while (TRUE) {
	if (*ptr != '-')
	    return ptr;       /* Done with bootstrap args */
	else
	    ptr++;

        switch (*ptr++) {
	    case 'S':
		/* collocated server mapsize - implies -k */
		val = strtoul(ptr, &ptr, 0); 
		if (collocation_prohibit)
		    break;
		if (!((*sp)->flags & SERVER_IN_KERNEL_F)) {
		    (*sp)->flags |= SERVER_IN_KERNEL_F;
		    (void) map_init(sp, TRUE);  /* initialize kernel map info */
		}
		(*sp)->mapsize = round_page(val);
		break;
	    case 'k':
		/* collocation indicator (only - text start becomes mapbase) */
		if (collocation_prohibit)
			break;
		if (!((*sp)->flags & SERVER_IN_KERNEL_F)) {
		    (*sp)->flags |= SERVER_IN_KERNEL_F;
		    (void) map_init(sp, TRUE);  /* set kernel map info */
		}
		break;
	    case 'w':
		/* Wait for this server to finish startup before continuing.  */
		(*sp)->flags |= SERVER_SERIALIZE_F;
		break;
	    case 'd':
		/* Data request line */
		(*sp)->flags |= SERVER_DATA_F;
		break;
	    case 'H':
		/* #620: the master host port, for bootstrap_ports() to hand */
		(*sp)->flags |= SERVER_HOST_PRIV_F;
		break;
	    case 'D':
		/* #620: the master device port, for bootstrap_ports() to hand */
		(*sp)->flags |= SERVER_DEVICE_F;
		break;
	    default:
		BOOTSTRAP_IO_LOCK();
		printf("%s: Unrecognized switch '-%c'\n",
		           program_name, *(ptr-1));
		BOOTSTRAP_IO_UNLOCK();
		break;
	}

	while (isspace(*ptr))
	    ptr++;
    }
}

/*
 * Is this conf entry the name server?
 *
 * By the last path component, because the entry names a file: the bundle
 * spells it `name_server' and the disk spells it
 * `/dev/boot_device/mach_servers/name_server', and both are it.
 */
static boolean_t
server_is_name_server(struct server *sp)
{
	const char	*p, *base;

	if (sp->server_name == NULL)
		return FALSE;

	base = sp->server_name;
	for (p = sp->server_name; *p != '\0'; p++)
		if (*p == '/')
			base = p + 1;

	return strcmp(base, "name_server") == 0;
}

static int
parse_config_file(char *conf, size_t size)
{
	char *pptr, *ptr = conf;
	char *endp = conf + size;
	int count = 0;
	int line;
	char c;
	struct server *sp, *spp;
	struct server s;

	while (ptr < endp) {
	    while (isspace(*ptr) && *ptr != '\n' && *ptr != '\r')
		ptr++;
	    if (*ptr == '#') {
		*ptr++ = ' ';
		while (ptr < endp && *ptr != '\n' && *ptr != '\r')
		    *ptr++ = ' ';
		if (ptr == endp)
		    break;
	    }
	    if (*ptr == '\n' || *ptr == '\r') {
		ptr++;
		continue;
	    }
	    count++;
	    while (ptr < endp && *ptr != '\n' && *ptr != '\r' && *ptr != '#')
		ptr++;
	    if (ptr == endp)
		break;
	}
	if (count == 0)
	    return 0;

	line = 1;
	servers = (struct server *) malloc(count * sizeof (struct server));
	nservers = count;
	pptr = conf;
	for (sp = servers; sp - servers < count; sp++) {

	    /* initialize server map info & bootstrap_completed flag */
	    sp->mapend = 0;
	    sp->mapbase = 0;
	    sp->mapsize = 0;
	    sp->flags = 0;
	    sp->bootstrap_completed = 0;
	    sp->bootstrap_port = MACH_PORT_NULL;
	    /*
	     * #995: bootstrap_notify_dead_name() compares it for every server,
	     * started or not, and the self-test's dead-name notice on the
	     * servers' port meets it before most of them are: malloc() gave
	     * garbage (the fourth review round of 24/11).  Null until the task
	     * is made, so no request naming a task finds a server by it before
	     * (do_bootstrap_arguments(), do_bootstrap_completed()).
	     */
	    sp->task_port = MACH_PORT_NULL;

	    for (;;) {
		ptr = pptr;
		while (*pptr != '\n' && *ptr != '\r' && *pptr != '\0')
		    pptr++;
		c = *pptr;
		if (*pptr == '\n' || *pptr == '\r')
		    *pptr = '\0';
		while (isspace(*ptr))
		    ptr++;
		if (ptr != pptr++)
		    break;
		if (c == '\n' || c == '\r')
		    line++;
	    }

	    /* first see if any boot args exist for the server */
	    ptr = parse_boot_args(&ptr, &sp);

	    while (isspace(*ptr))
		ptr++;
	    sp->symtab_name = ptr;
	    while (*ptr && !isspace(*ptr))
		ptr++;
	    if (*ptr == '\0') {
		free(servers);
		return line;
	    }
	    *ptr++ = 0;
	    while (isspace(*ptr))
		ptr++;
	    if (*ptr == '\0' || *ptr == '-') {
		free(servers);
		return line;
	    }
	    sp->server_name = "";
	    sp->args_size = 1;
	    parse_path(sp, ptr);

	    /*
	     * The name server is waited for whether or not the line says so
	     * (#492).
	     *
	     * 🔥 SERVER_SERIALIZE_F and bootstrap_completed() are two halves of
	     * a handshake that both worked and were never joined: name_server
	     * has sent the message since it was written, this loop has honoured
	     * the flag since it was written, and no configuration file on any
	     * target set it.  So "first in the list" decided the order tasks are
	     * CREATED and not the order their first instruction runs, and
	     * netname_test lost that race in five boots out of five -- printing
	     * its verdict and being reaped before the server said "started".
	     *
	     * 🔑 Set HERE and not in the configuration files, because there are
	     * four of them: CMake generates x86-64's, make-bundle.sh and
	     * make-disk-image.sh write i386's two stages, and default_config[]
	     * above is the fallback when none is found.  A flag that has to be
	     * remembered in four places is a flag that will be missing from the
	     * fifth.  One decision, where the name is known.
	     *
	     * ⚠️ It is still a flag, so a line MAY carry -w for any other
	     * server; this only guarantees the one case everything depends on.
	     */
	    if (server_is_name_server(sp))
		sp->flags |= SERVER_SERIALIZE_F;

	    if (c == '\n' || c == '\r')
		line++;
	}

	/*
	 * Finally isolate server names from data_device requests
	 */
	datadev = sp = &servers[nservers];
	while (sp > servers) {
	    sp--;
	    if ((sp->flags & SERVER_DATA_F) == 0)
		continue;
	    s = *sp;
	    /*
	     * #1005: up to the slot `s' takes, datadev - 1.  To datadev the
	     * shift read one struct past the array at the first move, where
	     * datadev is &servers[nservers]: overwritten at once by `s', so
	     * nothing wrong was kept, but read outside the allocation, a fault
	     * if the array ends a page.
	     */
	    for (spp = sp; spp < datadev - 1; spp++)
		*spp = *(spp + 1);
	    *--datadev = s;
	    ndatadev++;
	    nservers--;
	}

	return -1;
}

/*
 * #1005, decided with the user on 29/11: the self-test is a development
 * build's, and a release one has none.  The flavour reaches the userland as
 * NDEBUG (#485, CMakeLists.txt): defined in release, dropped in development.
 */
#ifndef NDEBUG
/*
 * #1005: the data-device move asked, on a configuration of its own, before the
 * real one is parsed.  No configuration bootstrap reads has a -d line, so
 * nothing else ever runs the move: three servers, the middle one's line
 * flagged -d, must come out as the other two in order and the data device
 * after them.  What the move
 * read past the array before #1005 left no trace in the order, and no test
 * sees it: a guard page after the array would.  The parser's state is given
 * back, as it was, before the real configuration.
 */
/* Whether a server's path ends in the file `name', as parse_path() makes it
 * a path under the boot device. */
static boolean_t
server_file_is(const struct server *sp, const char *name)
{
	const char	*p, *base;

	if (sp->server_name == NULL)
		return FALSE;
	base = sp->server_name;
	for (p = sp->server_name; *p != '\0'; p++)
		if (*p == '/')
			base = p + 1;
	return strcmp(base, name) == 0;
}

static void
datadev_selftest(void)
{
	char		conf[] = "first first_server\n"
				 "-d second second_server\n"
				 "third third_server\n";
	int		r, i;
	boolean_t	ok;

	r = parse_config_file(conf, sizeof conf - 1);
	ok = r < 0 && nservers == 2 && ndatadev == 1 &&
	     datadev == &servers[2] &&
	     server_file_is(&servers[0], "first_server") &&
	     server_file_is(&servers[1], "third_server") &&
	     server_file_is(&datadev[0], "second_server");
	/* A line refused freed the array: nothing of it is read then. */
	/*
	 * #802: the verdict, then the paths, each line under the console's 256
	 * bytes: with the three paths in it the line was 310.
	 */
	printf("bootstrap: its configuration parser, given three servers the "
	       "middle one -d, answered %d with %d servers and %d data device "
	       "-- %s (#1005)\n", r, r < 0 ? nservers : 0, r < 0 ? ndatadev : 0,
	       ok ? "the data device last, the others in order" : "WRONG");
	printf("bootstrap: its parser's servers %s and %s, and its data device "
	       "%s (#1005)\n",
	       r < 0 && nservers > 0 && servers[0].server_name ?
	       servers[0].server_name : "(none)",
	       r < 0 && nservers > 1 && servers[1].server_name ?
	       servers[1].server_name : "(none)",
	       r < 0 && ndatadev > 0 && datadev[0].server_name ?
	       datadev[0].server_name : "(none)");
	if (r < 0)		/* a line refused freed the array already */
		for (i = 0; i < nservers + ndatadev; i++)
			free((void *)servers[i].server_name);	/* parse_path()'s */
	if (r < 0)
		free(servers);
	servers = NULL;
	nservers = 0;
	datadev = NULL;
	ndatadev = 0;
}
#endif /* NDEBUG */

/*
 *	We have three types of requests:
 *
 *		bootstrap requests from our "children"
 *		exceptions from ourself, or our "children"
 *		service requests from our "children"
 */

/*
 * #1000, as #1005's: a development build's, and a release one has none
 * (decided with the user on 29/11; NDEBUG, #485).
 */
#ifndef NDEBUG
/*
 * #1000: bootstrap asks itself, by the path every task's crt0 asks it by,
 * what a reply of nothing costs it.  Once its service thread runs, and before
 * any server is started, it sends ER_ASKS bootstrap_environment requests, and
 * ER_ASKS bootstrap_list_modules for a class no module has, on the drivers'
 * bootstrap port, which every chora's crt0 asks its environment on -- a port
 * of no server's is not answered (bootstrap_demux()) -- and reads its size as
 * the kernel says it, task_info() of itself,
 * before and after each burst.  Each reply is Dealloc, and the kernel takes
 * out of this task only the pages a reply names: a page allocated for a reply
 * of nothing stayed, one for each request, and ER_ASKS of them show here where
 * the replies keep nothing.  A reply that carries memory is given back by the
 * asker, as crt0 does.  The bound is half the requests: a few pages the first
 * request's own buffers may take are not one for each.
 */
#define ER_ASKS		64

static vm_size_t
task_virtual_size(kern_return_t *kr)
{
	struct task_basic_info	info;
	mach_msg_type_number_t	cnt = TASK_BASIC_INFO_COUNT;

	*kr = task_info(mach_task_self(), TASK_BASIC_INFO, (task_info_t)&info,
			&cnt);
	return *kr == KERN_SUCCESS ? info.virtual_size : 0;
}

static void
empty_reply_selftest(void)
{
	mach_port_t		port = drivers_server.bootstrap_port;
	module_name_t		cls;		/* the stub copies all of it */
	vm_size_t		v0, v1, v2;
	vm_offset_t		data;
	mach_msg_type_number_t	count;
	kern_return_t		ke = KERN_SUCCESS, km = KERN_SUCCESS;
	kern_return_t		k0, k1, k2;
	long			env_pages, mod_pages;
	int			i, ok;

	memset(cls, 0, sizeof cls);
	strcpy(cls, "none1000");
	v0 = task_virtual_size(&k0);
	for (i = 0; i < ER_ASKS && ke == KERN_SUCCESS; i++) {
		data = 0;
		count = 0;
		ke = bootstrap_environment(port, mach_task_self(), &data, &count);
		if (ke == KERN_SUCCESS && count != 0)
			(void) vm_deallocate(mach_task_self(), data, count);
	}
	v1 = task_virtual_size(&k1);
	for (i = 0; i < ER_ASKS && km == KERN_SUCCESS; i++) {
		data = 0;
		count = 0;
		km = bootstrap_list_modules(port, cls, &data, &count);
		if (km == KERN_SUCCESS && count != 0)
			(void) vm_deallocate(mach_task_self(), data, count);
	}
	v2 = task_virtual_size(&k2);

	env_pages = ((long)v1 - (long)v0) / (long)vm_page_size;
	mod_pages = ((long)v2 - (long)v1) / (long)vm_page_size;
	ok = ke == KERN_SUCCESS && km == KERN_SUCCESS && k0 == KERN_SUCCESS &&
	     k1 == KERN_SUCCESS && k2 == KERN_SUCCESS &&
	     env_pages < ER_ASKS / 2 && mod_pages < ER_ASKS / 2;
	BOOTSTRAP_IO_LOCK();
	printf("%s: %d bootstrap_environment requests to itself and %d "
	       "bootstrap_list_modules for a class no module has, answered %d "
	       "and %d: its size as the kernel says it grew %ld and %ld pages "
	       "(task_info %d, %d, %d) -- %s (#1000)\n", program_name, ER_ASKS,
	       ER_ASKS, ke, km, env_pages, mod_pages, k0, k1, k2,
	       ok ? "the replies of nothing kept nothing" : "WRONG");
	BOOTSTRAP_IO_UNLOCK();
}
#endif /* NDEBUG */

/*
 * #620: a receive right in bootstrap_set, with the send right that
 * task_set_bootstrap_port() copies to the server.
 */
static mach_port_t
server_bootstrap_port_make(void)
{
	mach_port_t	port;
	kern_return_t	kr;

	kr = mach_port_allocate(bootstrap_self, MACH_PORT_RIGHT_RECEIVE, &port);
	if (kr != KERN_SUCCESS)
	    panic("server bootstrap port: allocate %d", kr);
	kr = mach_port_move_member(bootstrap_self, port, bootstrap_set);
	if (kr != KERN_SUCCESS)
	    panic("server bootstrap port: into the set %d", kr);
	kr = mach_port_insert_right(bootstrap_self, port, port,
				    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS)
	    panic("server bootstrap port: send right %d", kr);
	return port;
}

/*
 * #620: the server a bootstrap request came from, by the port it arrived
 * on, or 0.  The receive right is ours, so a task cannot make a request
 * arrive on another server's port.
 */
static struct server *
server_by_bootstrap_port(mach_port_t port)
{
	int		i;
	struct server	*sp;

	if (port == MACH_PORT_NULL)
	    return 0;
	for (i = 0, sp = servers; i < nservers; i++, sp++)
	    if (sp->bootstrap_port == port)
		return sp;
	/* #964: and the port every driver shares */
	if (drivers_server.bootstrap_port != MACH_PORT_NULL &&
	    port == drivers_server.bootstrap_port)
	    return &drivers_server;
	return 0;
}

/* #744: the server a bootstrap port is, by its name in bootstrap.conf. */
const char *
bootstrap_server_name(mach_port_t bootstrap_port)
{
	struct server *sp = server_by_bootstrap_port(bootstrap_port);

	return sp != 0 ? sp->symtab_name : NULL;
}

/*
 * #744: a fact somebody may be waiting for on start_condition -- a slot taken
 * (do_service_checkin()) or a server dead (bootstrap_notify_dead_name()).  The
 * writer sets its flag, then broadcasts under the mutex, so a waiter that read
 * the flag clear is already waiting when the broadcast comes.
 */
void
bootstrap_wake(void)
{
	pthread_mutex_lock(&start_mutex);
	pthread_cond_broadcast(&start_condition);
	pthread_mutex_unlock(&start_mutex);
}

boolean_t
bootstrap_demux(mach_msg_header_t *in, mach_msg_header_t *out)
{
	/*
	 * #744: a server's own bootstrap port also takes service_checkin(), so
	 * that the port the request arrives on says which server wants a slot.
	 */
	if (server_by_bootstrap_port(in->msgh_local_port) != 0)
		return bootstrap_server(in, out) || service_server(in, out);
	return service_demux(in, out);
}

/*
 *	Catch exceptions.
 */

kern_return_t
catch_exception_raise(mach_port_t exception_port,
		      mach_port_t thread,
		      mach_port_t task,
		      exception_type_t exception,
		      exception_data_t codes,
		      mach_msg_type_number_t codeCnt)
{
	BOOTSTRAP_IO_LOCK();
	printf("%s: catch_exception_raise(%d)\n",
	       program_name, exception);
	BOOTSTRAP_IO_UNLOCK();
	panic(my_name);

	/* mach_msg_server will deallocate thread/task for us */

	return KERN_FAILURE;
}

kern_return_t
catch_exception_raise_state(mach_port_t port,
			    exception_type_t exc_type,
			    exception_data_t ecode,
			    mach_msg_type_number_t code_count,
			    int *flavor,
			    thread_state_t in_state,
			    mach_msg_type_number_t icnt,
			    thread_state_t out_state,
			    mach_msg_type_number_t *ocnt)
{
	BOOTSTRAP_IO_LOCK();
	printf("%s: catch_exception_raise_state(%d)\n",
	       program_name, exc_type);
	BOOTSTRAP_IO_UNLOCK();
	panic(my_name);

	/* mach_msg_server will deallocate thread/task for us */

	return KERN_FAILURE;
}

kern_return_t
catch_exception_raise_state_identity(mach_port_t port,
				     mach_port_t thread_port,
				     mach_port_t task_port,
				     exception_type_t exc_type,
				     exception_data_t code,
				     mach_msg_type_number_t code_count,
				     int *flavor,
				     thread_state_t in_state,
				     mach_msg_type_number_t icnt,
				     thread_state_t out_state,
				     mach_msg_type_number_t *ocnt)
{
	int			i;
	kern_return_t		kr;
	int			pset_id, task_id, thread_id;
	int			n_pset, n_task, n_thread;
	processor_set_name_port_array_t	pset_list;
	mach_msg_type_number_t 	pset_count;
	task_port_array_t	task_list;
	mach_msg_type_number_t	task_count;
	thread_port_array_t	thread_list;
	mach_msg_type_number_t	thread_count;

	/*
	 * #887: a server that faults is left to the kernel, which ends it and
	 * says so.  What follows ends with a panic, and is for a fault of ours,
	 * after which nothing can start or answer a server.
	 */
	if (task_port != bootstrap_self)
		return KERN_FAILURE;

	BOOTSTRAP_IO_LOCK();
	printf("%s: task 0x%x exception %d codes",
	       program_name, task_port, exc_type);
	for (i = 0; i < code_count; i++)
		printf(" %d", code[i]);
	printf("\n");
	BOOTSTRAP_IO_UNLOCK();

	/* copy input state to output state */
	*ocnt = icnt;
	memcpy(out_state, in_state, icnt * sizeof (int));
	BOOTSTRAP_IO_LOCK();
	printf("State is at %p (count = %d)\n", (void *) out_state, *ocnt);
	for (i = 0; i < icnt; i++) {
		if (i % 4)
			printf("\n");
		printf("  %d", in_state[i]);
	}
	printf("\n");
	BOOTSTRAP_IO_UNLOCK();

	/* try and find out more about the task and thread */
	pset_id = -1;
	task_id = -1;
	thread_id = -1;
	kr = host_processor_sets(bootstrap_master_host_port,
				 &pset_list,
				 &pset_count);
	if (kr != KERN_SUCCESS) {
		BOOTSTRAP_IO_LOCK();
		printf("host_processor_sets failed 0x%x %s\n",
		       kr, mach_error_string(kr));
		BOOTSTRAP_IO_UNLOCK();
	} else for (n_pset = 0; n_pset < pset_count; n_pset++) {
		kr = processor_set_tasks(pset_list[n_pset],
					 &task_list,
					 &task_count);
		if (kr != KERN_SUCCESS) {
			BOOTSTRAP_IO_LOCK();
			printf("processor_set_tasks failed 0x%x %s\n",
			       kr, mach_error_string(kr));
			BOOTSTRAP_IO_UNLOCK();
			continue;
		}
		for (n_task = 0; n_task < task_count; n_task++) {
			if (task_list[n_task] == task_port) {
				/* found the task */
				task_id = n_task;
				kr = task_threads(task_port,
						  &thread_list,
						  &thread_count);
				if (kr != KERN_SUCCESS) {
					BOOTSTRAP_IO_LOCK();
					printf("task_threads failed 0x%x %s\n",
					       kr, mach_error_string(kr));
					BOOTSTRAP_IO_UNLOCK();
					continue;
				}
				for (n_thread = 0; n_thread < thread_count;
				     n_thread++) {
					if (thread_list[n_thread] ==
					    thread_port) {
						/* found thread */
						thread_id = n_thread;
					}
					(void) mach_port_deallocate(
						mach_task_self(),
						thread_list[n_thread]);
				}
				(void) vm_deallocate(mach_task_self(),
						     (vm_offset_t) thread_list,
						     thread_count * 
						     sizeof (thread_list[0]));
			}
			(void) mach_port_deallocate(mach_task_self(),
						    task_list[n_task]);
		}
		(void) mach_port_deallocate(mach_task_self(),
					    pset_list[n_pset]);
		(void) vm_deallocate(mach_task_self(),
				     (vm_offset_t) task_list,
				     task_count * sizeof (task_list[0]));
	}
	(void) vm_deallocate(mach_task_self(),
			     (vm_offset_t) pset_list,
			     pset_count * sizeof (pset_list[0]));
	BOOTSTRAP_IO_LOCK();
	printf("processor_set #%d, task #%d, thread #%d\n",
	       pset_id, task_id, thread_id);
	BOOTSTRAP_IO_UNLOCK();

	panic(my_name);

	/* mach_msg_server will deallocate thread/task for us */

	return KERN_FAILURE;
}

/*
 *	Handle bootstrap requests.
 */
kern_return_t
do_bootstrap_ports(mach_port_t bootstrap,
		   mach_port_t *hostp,
		   mach_port_t *devicep,
		   mach_port_t *root_ledger_wiredp,
		   mach_port_t *root_ledger_pagedp,
		   mach_port_t *security_portp)
{
	struct server *sp = server_by_bootstrap_port(bootstrap);
	unsigned int flags = sp != 0 ? sp->flags : 0;

	/*
	 * #620: only what the server's line in bootstrap.conf gives it -- -H
	 * the master host port, -D the master device port -- and to any other
	 * task nothing.  A null port is the answer, not an error, so that a
	 * task which asked only to print goes on: printf_init() of a null port
	 * gets the console from bootstrap_console().  The root ledgers and the
	 * host security port go to no task: none in the tree uses them, and
	 * the security port sets the security token of a task
	 * (task_set_security_token()).
	 */
	*hostp = (flags & SERVER_HOST_PRIV_F) ? bootstrap_master_host_port
					       : MACH_PORT_NULL;
	/* #964: a driver gets the driver's port, and never the master port. */
	*devicep = (flags & SERVER_DEVICE_F) ? bootstrap_master_device_port
		 : (flags & SERVER_DRIVER_F) ? bootstrap_driver_device_port
		 : MACH_PORT_NULL;
	*root_ledger_wiredp = MACH_PORT_NULL;
	*root_ledger_pagedp = MACH_PORT_NULL;
	*security_portp = MACH_PORT_NULL;
	return KERN_SUCCESS;
}

/*
 * #743: cap_server's provisioning port.  Taken from the cap_server this file
 * started, asking on its own bootstrap port -- which the request arriving
 * there proves, since the receive right is ours (#620): from any other task it
 * would make that task the judge of who provisions, and is refused with
 * KERN_NO_ACCESS.  And taken once: provision_cap_port_for_child() reads
 * cap_provisioner without start_mutex once cap_server_checked_in() has seen
 * it, which holds only for a port that is never written again, so a second
 * offer is refused with KERN_NAME_EXISTS.
 *
 * Two rules, two answers.  An offer made after cap_server has given its port
 * breaks both, and only the answer says which one refused it: cap_test [41]
 * wants KERN_NO_ACCESS, so it sees the first rule go even with the second in
 * place.  A refused right goes back with the request.
 */
kern_return_t
do_bootstrap_cap_provisioner(mach_port_t bootstrap, mach_port_t provisioner)
{
	struct server	*sp = server_by_bootstrap_port(bootstrap);

	if (sp == NULL || sp != cap_server_sp) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: bootstrap_cap_provisioner: refused to %s (#743)\n",
		       program_name,
		       sp == NULL ? "a task asking on the shared service port" :
		       sp->symtab_name);
		BOOTSTRAP_IO_UNLOCK();
		return KERN_NO_ACCESS;
	}
	if (cap_provisioner != MACH_PORT_NULL) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: bootstrap_cap_provisioner: refused to cap_server, "
		       "which gave one already (#743)\n", program_name);
		BOOTSTRAP_IO_UNLOCK();
		return KERN_NAME_EXISTS;
	}
	cap_provisioner = provisioner;
	bootstrap_wake();		/* cap_server_checked_in() */
	return KERN_SUCCESS;
}

/*
 * #620: the console, to any task: printing confers nothing else.
 */
kern_return_t
do_bootstrap_console(mach_port_t bootstrap, mach_port_t *consolep)
{
	(void)bootstrap;
	if (bootstrap_console_port == MACH_PORT_NULL)
	    return console_open_kr != KERN_SUCCESS ? console_open_kr
						   : KERN_FAILURE;
	*consolep = bootstrap_console_port;
	return KERN_SUCCESS;
}

kern_return_t
do_bootstrap_arguments(mach_port_t bootstrap,
		       task_port_t task_port,
		       vm_offset_t *args,
		       mach_msg_type_number_t *args_count)
{
	kern_return_t kr;
	vm_size_t args_size;
	int i;
	struct server *sp;

	/*
	 * #995: no task is no server's: a server not yet made has a null task
	 * port (parse_config_file()), which a request naming no task would
	 * otherwise find (the fifth review round of 24/11).
	 */
	if (!MACH_PORT_VALID(task_port))
	    return KERN_INVALID_ARGUMENT;
	for (i = 0, sp = servers; i < nservers; i++, sp++) {
	    if (task_port == sp->task_port)
		break;
	}
	if (i == nservers)
	    return KERN_INVALID_ARGUMENT;
	args_size = round_page(sp->args_size);
	kr = vm_allocate(mach_task_self(), args, args_size, TRUE);
	if (kr != KERN_SUCCESS)
		return kr;
	memcpy((char *)(*args), (char *)sp->server_name, sp->args_size);
	*args_count = sp->args_size;
	return KERN_SUCCESS;
}

extern char **__environment;


kern_return_t
do_bootstrap_environment(mach_port_t bootstrap,
			 task_port_t task_port,
			 vm_offset_t *env,
			 mach_msg_type_number_t *env_count)
{
	kern_return_t kr;
	vm_size_t env_size, alloc_size;
	char **ep;
	char *p1, *p2;

	env_size = 0;
	for (ep = __environment; *ep; ep++)
		env_size += strlen(*ep) + 1;
	/*
	 * #1000: a reply of nothing allocates nothing.  The reply is Dealloc
	 * (bootstrap.defs), and the kernel takes out of this task only the
	 * pages it names: a page allocated for an empty environment, which it
	 * always is, and a reply of 0 bytes kept the page here, 4 KiB at every
	 * program start, crt0 asking for it in each.
	 */
	if (env_size == 0) {
		*env = 0;
		*env_count = 0;
		return KERN_SUCCESS;
	}
	alloc_size = round_page(env_size);
	kr = vm_allocate(mach_task_self(), env, alloc_size, TRUE);
	if (kr != KERN_SUCCESS)
		return kr;
	/* Safe: buffer is vm_allocated to env_size which is the exact total */
	p1 = (char *)(*env);
	for (ep = __environment; *ep; ep++) {
		p2 = *ep;
		while (*p2 != '\0')
			*p1++ = *p2++;
		*p1++ = '\0';
	}
	*env_count = env_size;
	return KERN_SUCCESS;
}

kern_return_t
do_bootstrap_completed(mach_port_t bootstrap,
		       task_port_t task_port)
{
	unsigned i;
	struct server *sp;

	/*
	 * #995: and no task, as a dead one, is no server's: a server not yet
	 * made has a null task port, and a completion naming no task marked it
	 * completed (the fifth review round of 24/11).
	 */
	if (!MACH_PORT_VALID(task_port))
	    return KERN_INVALID_ARGUMENT;

	for (i = 0, sp = servers; i < nservers; i++, sp++) {
	    if (task_port == sp->task_port)
		break;
	}
	if (i == nservers)
	    return KERN_INVALID_ARGUMENT;
	server_mark_completed(sp);
	return KERN_SUCCESS;
}

/*
 * Module pool — serve plug-in modules (e.g. block device drivers)
 * from /mach_servers/modules/<class>/ on the boot filesystem.
 *
 * The boot filesystem is mounted at /dev/boot_device in the open_file()
 * namespace, so the real path is /dev/boot_device/mach_servers/modules/<class>/.
 */
#define MODULE_POOL_PREFIX	"/dev/boot_device/mach_servers/modules/"
#define MODULE_POOL_MAX_ENTRIES	64

static boolean_t
valid_module_component(const char *s)
{
	const char *p;

	if (s == NULL || *s == '\0')
		return FALSE;
	if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
		return FALSE;
	for (p = s; *p != '\0'; p++)
		if (*p == '/')
			return FALSE;
	return TRUE;
}

kern_return_t
do_bootstrap_list_modules(mach_port_t bootstrap,
			  module_name_t class,
			  vm_offset_t *names,
			  mach_msg_type_number_t *names_count)
{
	char pathname[128];
	struct file f;
	struct fs_dirent *dirents;
	unsigned int n = 0, i;
	int rc;
	size_t total = 0, l;
	vm_size_t alloc_size;
	char *dst;
	kern_return_t kr;

	if (!valid_module_component(class))
		return KERN_INVALID_ARGUMENT;

	/*
	 * Issue #186: prefer the in-memory stage-1 bundle when present.
	 * The bundle stores modules under "modules/<class>/<name>".
	 */
	if (bundle_active()) {
		char prefix[64];
		uint32_t used = 0, count = 0;
		if ((size_t)snprintf(prefix, sizeof(prefix),
				     "modules/%s", class) < sizeof(prefix)) {
			alloc_size = round_page(vm_page_size);
			kr = vm_allocate(mach_task_self(), names, alloc_size,
					 TRUE);
			if (kr != KERN_SUCCESS)
				return kr;
			if (bundle_list(prefix, (char *)*names,
					(uint32_t)alloc_size, &used,
					&count) == 0) {
				/* #1000: an empty list keeps no page. */
				if (used == 0) {
					(void) vm_deallocate(mach_task_self(),
							     *names, alloc_size);
					*names = 0;
				}
				*names_count = used;
				return KERN_SUCCESS;
			}
			(void) vm_deallocate(mach_task_self(), *names,
					     alloc_size);
		}
	}

	if (strlen(class) + sizeof(MODULE_POOL_PREFIX) >= sizeof(pathname))
		return KERN_INVALID_ARGUMENT;
	strcpy(pathname, MODULE_POOL_PREFIX);
	strcat(pathname, class);

	memset(&f, 0, sizeof(f));
	rc = open_file(bootstrap_master_device_port, pathname, &f);
	if (rc != 0) {
		/* Absent class directory → empty list, not an error, and
		 * #1000: no page for it. */
		*names = 0;
		*names_count = 0;
		return KERN_SUCCESS;
	}

	dirents = (struct fs_dirent *)
		malloc(sizeof(*dirents) * MODULE_POOL_MAX_ENTRIES);
	if (dirents == NULL) {
		close_file(&f);
		return KERN_RESOURCE_SHORTAGE;
	}

	rc = readdir_file(&f, dirents, MODULE_POOL_MAX_ENTRIES, &n);
	close_file(&f);
	if (rc != 0) {
		free(dirents);
		return KERN_FAILURE;
	}

	for (i = 0; i < n; i++) {
		if (!valid_module_component(dirents[i].name))
			continue;
		if (dirents[i].type == FS_DT_DIR)
			continue;
		total += strlen(dirents[i].name) + 1;
	}

	if (total == 0) {			/* #1000: no page for nothing */
		free(dirents);
		*names = 0;
		*names_count = 0;
		return KERN_SUCCESS;
	}
	alloc_size = round_page(total);
	kr = vm_allocate(mach_task_self(), names, alloc_size, TRUE);
	if (kr != KERN_SUCCESS) {
		free(dirents);
		return kr;
	}

	dst = (char *)(*names);
	for (i = 0; i < n; i++) {
		if (!valid_module_component(dirents[i].name))
			continue;
		if (dirents[i].type == FS_DT_DIR)
			continue;
		l = strlen(dirents[i].name) + 1;
		memcpy(dst, dirents[i].name, l);
		dst += l;
	}

	free(dirents);
	*names_count = total;
	return KERN_SUCCESS;
}

/*
 * Issue #186: open a module either from the stage-1 bundle (preferred)
 * or from the boot filesystem via the kernel master device port.
 */
static int
open_module_file(const char *class, const char *name, struct file *fp)
{
	char pathname[160];

	memset(fp, 0, sizeof(*fp));

	if (bundle_active()) {
		char key[160];
		if ((size_t)snprintf(key, sizeof(key),
				     "modules/%s/%s", class, name)
		    < sizeof(key) &&
		    bundle_open(key, fp) == 0)
			return 0;
	}

	if (strlen(class) + strlen(name) + sizeof(MODULE_POOL_PREFIX) + 1
	    >= sizeof(pathname))
		return -1;
	strcpy(pathname, MODULE_POOL_PREFIX);
	strcat(pathname, class);
	strcat(pathname, "/");
	strcat(pathname, name);
	return open_file(bootstrap_master_device_port, pathname, fp);
}

/* #964: where a program of the bundle is named, as a server's line names it */
#define PROGRAM_PATH_PREFIX	"/dev/boot_device/mach_servers/"

/*
 * #964: an open file's bytes, given whole, out-of-line, and the file closed:
 * a module's (do_bootstrap_get_module()) and a program's
 * (do_bootstrap_get_program()).
 */
static kern_return_t
give_file(struct file *fp, vm_offset_t *data,
	  mach_msg_type_number_t *data_count)
{
	struct file f = *fp;
	int rc;
	size_t fsize;
	vm_size_t alloc_size;
	kern_return_t kr;

	fsize = file_size(&f);
	if (fsize == 0) {
		close_file(&f);
		return KERN_INVALID_ARGUMENT;
	}

	alloc_size = round_page(fsize);
	kr = vm_allocate(mach_task_self(), data, alloc_size, TRUE);
	if (kr != KERN_SUCCESS) {
		close_file(&f);
		return kr;
	}

	rc = read_file(&f, 0, *data, fsize);
	close_file(&f);
	if (rc != 0) {
		vm_deallocate(mach_task_self(), *data, alloc_size);
		return KERN_FAILURE;
	}

	*data_count = fsize;
	return KERN_SUCCESS;
}

kern_return_t
do_bootstrap_get_module(mach_port_t bootstrap,
			module_name_t class,
			module_name_t name,
			vm_offset_t *data,
			mach_msg_type_number_t *data_count)
{
	struct file f;

	if (!valid_module_component(class) || !valid_module_component(name))
		return KERN_INVALID_ARGUMENT;
	if (open_module_file(class, name, &f) != 0)
		return KERN_INVALID_ARGUMENT;
	return give_file(&f, data, data_count);
}

/*
 * #964: the drivers' bootstrap port, for a child the caller makes to drive a
 * device -- asked only by a server that holds the master device port (-D),
 * since giving a task the driver's port is the master port's holder's to
 * decide; a driver cannot give it on.
 */
kern_return_t
do_bootstrap_drivers_port(mach_port_t bootstrap, mach_port_t *drivers_p)
{
	struct server	*sp = server_by_bootstrap_port(bootstrap);

	if (sp == NULL || !(sp->flags & SERVER_DEVICE_F) ||
	    (sp->flags & SERVER_DRIVER_F)) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: bootstrap_drivers_port: refused to %s, which holds no "
		   "master device port (#964)\n", program_name,
		   sp == NULL ? "a task asking on the shared service port"
			      : sp->symtab_name);
	    BOOTSTRAP_IO_UNLOCK();
	    return KERN_NO_ACCESS;
	}
	*drivers_p = drivers_server.bootstrap_port;
	return KERN_SUCCESS;
}

/*
 * #964: a program's bytes, from the bundle -- for the HAL, which hands them to
 * exec_server to load a driver before any disk is served.  Asked only by a -D
 * server, as the drivers' port is.
 */
kern_return_t
do_bootstrap_get_program(mach_port_t bootstrap,
			 module_name_t program,
			 vm_offset_t *data,
			 mach_msg_type_number_t *data_count)
{
	struct server	*sp = server_by_bootstrap_port(bootstrap);
	struct file	f;
	char		path[sizeof (PROGRAM_PATH_PREFIX) + MODULE_NAME_MAX];

	if (sp == NULL || !(sp->flags & SERVER_DEVICE_F) ||
	    (sp->flags & SERVER_DRIVER_F)) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: bootstrap_get_program: refused to %s, which holds no "
		   "master device port (#964)\n", program_name,
		   sp == NULL ? "a task asking on the shared service port"
			      : sp->symtab_name);
	    BOOTSTRAP_IO_UNLOCK();
	    return KERN_NO_ACCESS;
	}
	if (!valid_module_component(program))
	    return KERN_INVALID_ARGUMENT;
	(void) snprintf(path, sizeof (path), "%s%s", PROGRAM_PATH_PREFIX,
			program);
	memset(&f, 0, sizeof (f));
	if (boot_open_file(path, &f) != 0)
	    return KERN_INVALID_ARGUMENT;
	return give_file(&f, data, data_count);
}

kern_return_t
bootstrap_notify_dead_name(mach_port_t name)
{
	int i;
	struct server *sp;

	for (i = 0, sp = servers; i < nservers; i++, sp++) {
	    if (name == sp->task_port)
		break;
	}
	if (i == nservers)
	    return KERN_FAILURE;

	BOOTSTRAP_IO_LOCK();
	printf("%s: '%s' task terminated\n", program_name, sp->server_name);
	BOOTSTRAP_IO_UNLOCK();

	/*
	 * 🔴 Recorded for EVERY server, not only the serialised ones (#520).
	 * That a task died is a fact; `bootstrap_completed' below is a
	 * contract, and only a server somebody waits for has one.  The flag
	 * was set under the contract's guard because only those servers ever
	 * read it -- and stage 2 now needs to know that the block device
	 * server is gone, and it is not serialised.
	 */
	sp->flags |= SERVER_DIED_F;

	/*
	 * #744: a cap_server that died before taking its slot leaves requests
	 * waiting in the slot's queue for a server that is not coming.
	 */
	if (sp == cap_server_sp)
	    service_cap_server_refuse();
	bootstrap_wake();

	if (sp->flags & SERVER_SERIALIZE_F)
	    server_mark_completed(sp);

	return KERN_SUCCESS;
}

/*
 * Code only run be the second thread of the bootstrap task
 * There is no need for any locking since the 2 threads only share
 * bootstrap ports.
 */
static void
data_device_loop(void)
{
    io_buf_ptr_t local_addr;
    mach_msg_type_number_t local_size;
    mach_msg_type_number_t iosize;
    io_buf_len_t bytes_wanted;
    vm_address_t addr;
    vm_size_t size;
    io_return_t kr;
    unsigned i;
    struct server *sp;
    mach_port_t device_port;

    /*
     * Loop through all data requests
     */
    local_addr = (io_buf_ptr_t)0;
    bytes_wanted = vm_page_size;
    for (;;) {
	/*
	 * Open data_device
	 */
	kr = device_open(bootstrap_master_device_port, MACH_PORT_NULL,
			 D_READ|D_WRITE, bootstrap_security_token,
			 (char *)"data_device", &device_port);
	if (kr == D_NO_SUCH_DEVICE) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: '/dev/data_device' not configured (fatal)\n",
		   data_name);
	    BOOTSTRAP_IO_UNLOCK();
	    pthread_exit(0);
	}
	if (kr != KERN_SUCCESS) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: '/dev/data_device' open returned %d (fatal)\n",
		   data_name, kr);
	    BOOTSTRAP_IO_UNLOCK();
	    pthread_exit(0);
	}

	/*
	 * Free previous local_addr
	 */
	if (local_addr != (io_buf_ptr_t)0) {
	    kr = vm_deallocate(bootstrap_self,
			       (vm_address_t)local_addr, local_size);
	    if (kr != KERN_SUCCESS) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: vm_deallocate returned %d (skipped)\n",
		       data_name, kr);
		BOOTSTRAP_IO_UNLOCK();
	    }
	    local_addr = (io_buf_ptr_t)0;
	}

	/*
	 * Get data request
	 */
	kr = device_read(device_port, 0, 0,
			 bytes_wanted, &local_addr, &local_size);
	if (kr == D_INVALID_SIZE) {
	    kr = device_close(device_port);
	    if (kr != KERN_SUCCESS)
		break;
	    bytes_wanted += vm_page_size;
	    continue;
	}
	if (kr != KERN_SUCCESS) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: device_read returned %d (fatal)\n", data_name, kr);
	    BOOTSTRAP_IO_UNLOCK();
	    pthread_exit(0);
	}

	/*
	 * Look for the requested file
	 */
	for (i = 0, sp = datadev; i < ndatadev; i++, sp++)
	    if (!strcmp(sp->symtab_name, local_addr))
		break;
	if (i == ndatadev) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: Unknown data request '%s' (skipped)\n",
		   data_name, local_addr);
	    BOOTSTRAP_IO_UNLOCK();
	    kr = device_close(device_port);
	    if (kr != KERN_SUCCESS)
		break;
	    continue;
	}

	/*
	 * Load requested file
	 */
	if (data_device_load_file(bootstrap_self, sp->server_name,
				  &addr, &size) != KERN_SUCCESS) {
	    kr = device_close(device_port);
	    if (kr != KERN_SUCCESS)
		break;
	    continue;
	}
	server_mark_completed(sp);
	sp->mapbase = addr;
	sp->mapsize = size;

	/*
	 * Check for null file size
	 */
	if (size == 0) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: NULL file size '%s' (skipped)\n",
		   data_name, sp->server_name);
	    BOOTSTRAP_IO_UNLOCK();
	    kr = device_close(device_port);
	    if (kr != KERN_SUCCESS)
		break;
	    continue;
	}

	/*
	 * Write requested file into the kernel
	 */
	kr = device_write(device_port, 0, 0,
			  (io_buf_ptr_t)sp->mapbase, sp->mapsize,
			  (io_buf_len_t *)&iosize);
	if (kr != KERN_SUCCESS) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s : Device_write failed on '%s' (%d) (skipped)\n",
		   data_name, sp->server_name, kr);
	    BOOTSTRAP_IO_UNLOCK();
	    kr = device_close(device_port);
	    if (kr != KERN_SUCCESS)
		break;
	    continue;
	}

	/*
	 * Deallocate memory
	 */
	kr = vm_deallocate(bootstrap_self, sp->mapbase, sp->mapsize);
	if (kr != KERN_SUCCESS) {
	    BOOTSTRAP_IO_LOCK();
	    printf("%s: vm_deallocate returned %d (skipped)\n",
		   data_name, kr);
	    BOOTSTRAP_IO_UNLOCK();
	}

	/*
	 * Advertise kernel data request service
	 */
	BOOTSTRAP_IO_LOCK();
	printf("%s: loaded %s\n", data_name, sp->server_name);
	BOOTSTRAP_IO_UNLOCK();

	/*
	 * Close device
	 */
	kr = device_close(device_port);
	if (kr != KERN_SUCCESS)
	    break;
    }

    /*
     * Advertise error on device_close()
     */
    BOOTSTRAP_IO_LOCK();
    printf("%s: device_close returned %d (fatal)\n",
	   data_name, kr);
    BOOTSTRAP_IO_UNLOCK();
    pthread_exit(0);
}

/*
 * Load a file into the vm of the task argument.
 * Currently only called for the bootstrap_task; extend if needed.
 */
static kern_return_t
data_device_load_file(
    task_port_t task_port,
    const char *filename,
    vm_address_t *addr,
    vm_size_t *size)
{
	int result;
	kern_return_t kr;
	kern_return_t ret;
	vm_address_t faddr;
	vm_size_t fsize;
	struct file f;

	/*
	 * Open the file.
	 */
	memset((char *)&f, 0, sizeof (f));
	result = open_file(bootstrap_master_device_port, filename, &f);
	if (result != 0)
	    return (KERN_INVALID_ARGUMENT);
	fsize = file_size(&f);
	if (fsize == 0) {
	    *size = 0;
	    *addr = 0;
	    close_file(&f);
	    return (KERN_SUCCESS);
	}

	/*
	 * Allocate the vm_region in the target task
	 */
	kr = vm_allocate(task_port, &faddr, fsize, TRUE);
	if (kr != KERN_SUCCESS) {
	    close_file(&f);
	    return (kr);
	}

	if (task_port == bootstrap_self) {
	    /*
	     * Read the file contents
	     */
	    result = read_file(&f, 0, faddr, fsize);
	    if (result) {
		ret = vm_deallocate(task_port, faddr, fsize);
		if (ret != KERN_SUCCESS) {
		    BOOTSTRAP_IO_LOCK();
		    printf("%s: vm_deallocate returned 0x%x\n",
			   data_name, ret);
		    BOOTSTRAP_IO_UNLOCK();
		}
		close_file(&f);
		return (KERN_FAILURE);
	    }

	} else {
	    vm_address_t laddr;
	    vm_size_t lsize;
	    vm_size_t count;
	    vm_size_t rsize;

	    /*
	     * Allocate the vm_region in the local task
	     */
	    lsize = fsize;
	    do {
		lsize = ((lsize +
			  vm_page_size - 1) / vm_page_size) * vm_page_size;
		kr = vm_allocate(bootstrap_self, &laddr, lsize, TRUE);
		if (kr == KERN_SUCCESS)
		    break;
		lsize = (lsize + 1) >> 1;
	    } while (vm_page_size < lsize);

	    if (kr != KERN_SUCCESS) {
		ret = vm_deallocate(task_port, faddr, fsize);
		if (ret != KERN_SUCCESS) {
		    BOOTSTRAP_IO_LOCK();
		    printf("%s: vm_deallocate returned 0x%x\n",
			   program_name, ret);
		    BOOTSTRAP_IO_UNLOCK();
		}
		close_file(&f);
		return (kr);
	    }

	    /*
	     * Read the file contents and write it to the target task vm space
	     */
	    for (count = 0; count < fsize; count += rsize) {
		rsize = (count + lsize <= fsize ? lsize : fsize - count);

		result = read_file(&f, count, laddr, rsize);
		if (result)
		    kr = KERN_FAILURE;
		else {
		    kr = vm_write(task_port, faddr + count, laddr, rsize);
		    if (kr == KERN_SUCCESS)
			continue;
		}

		ret = vm_deallocate(bootstrap_self, laddr, lsize);
		if (ret != KERN_SUCCESS) {
		    BOOTSTRAP_IO_LOCK();
		    printf("%s: vm_deallocate returned 0x%x\n",
			   program_name, ret);
		    BOOTSTRAP_IO_UNLOCK();
		}
		ret = vm_deallocate(task_port, faddr, fsize);
		if (ret != KERN_SUCCESS) {
		    BOOTSTRAP_IO_LOCK();
		    printf("%s: vm_deallocate returned 0x%x\n",
			   program_name, ret);
		    BOOTSTRAP_IO_UNLOCK();
		}
		close_file(&f);
		return (kr);
	    }

	    /*
	     * Deallocate local space
	     */
	    ret = vm_deallocate(bootstrap_self, laddr, lsize);
	    if (ret != KERN_SUCCESS) {
		BOOTSTRAP_IO_LOCK();
		printf("%s: vm_deallocate returned 0x%x\n",
		       program_name, ret);
		BOOTSTRAP_IO_UNLOCK();
	    }
	}

	/*
	 * clean up and return
	 */
	close_file(&f);
	*size = fsize;
	*addr = faddr;
	return (KERN_SUCCESS);
}
