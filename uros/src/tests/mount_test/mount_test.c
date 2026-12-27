/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Who may mount where, and what a reader takes from a mount's server (#716).
 *
 * ── The registry ──
 *
 * A mount was checked in with MACH_PORT_NULL and was anyone's to check out,
 * "/" included; a longer prefix needed nobody's leave, and the look-up takes
 * the longest match, so a task that registered "/etc" answered every open
 * under it.  A prefix is now mounted on a capability for it and unmounted on
 * the signature it was checked in with.
 *
 * [2] to [6] are the two attacks #716 names, from a task whose manifest grants
 * a mount capability -- for /mount_test, which is the wrong one here, a closer
 * miss than holding none: "/" checked out with no signature and with one that
 * is not its owner's, and "/etc" checked in with no token, with a token this
 * task is refused, and with its own.  [7] to [11] are the same rules on its
 * own prefix, where it holds the right capability, and [9] is their control:
 * the right signature and the right token mount.  [12] asks for a path as long
 * as netname takes, which the name server's old 256-byte buffer destroyed
 * unread.  Each refusal is asserted by its whole value, and each is followed
 * by the look-up that shows the registry did not move.
 *
 * ── The reader ──
 *
 * [13] to [19] read and write through libvfs from the mount this task serves
 * (mount_liar.c), which answers wrong on the files that ask it to.  libvfs
 * copied what a server said it had: a Mach read's length, a FLIPC read's
 * length and offset, a write's count.  [13] and [17] are the controls -- the
 * Mach path and the FLIPC path, each shown to be the path that answered --
 * and without them the refusals after each could pass on a path never taken.
 * [20] checks the mount out, which is the control for [11].
 *
 * ── A server that dies registered (#574) ──
 *
 * `mount_test die' is the same program on a line of its own: it checks a name
 * and a mount in and terminates itself with both checked in, which is what a
 * server that faults leaves behind.  The name server kept the mounts of a
 * port that died -- the next look-up of one killed it -- and since #716
 * nobody could check such a record out.  [21] is the presence: the mount
 * there, then the death, seen as this task's right to its port turning dead.
 * [22] to [24] are what must follow: the mount gone with the name server
 * still answering, the name gone, and the prefix free to mount again.  [25]
 * is the notification bootstrap was refused when the name server itself
 * died, asked of the kernel directly (mount_notify.c).
 *
 * [26] is [12]'s question asked of bootstrap: a request as long as its
 * interface takes.  Both servers sized their buffers by hand, the name server
 * at 256 and bootstrap at 128, and a subsystem's maxsize, which they could
 * have used, is its largest reply and not its largest request (#716).
 *
 * ── What a server is handed (#911) ──
 *
 * libvfs sent its task port with every open, and FLIPC's connect sent it to
 * every endpoint: each server held all of each client, to learn when it died.
 * [27] asks what the liar's fs_open is handed now, and has the kernel refuse
 * this task's port offered by hand; [28] the same of FLIPC's connect.  [29]
 * and [30] are what the right was for: a connection ends with its token, when
 * the client lets it go and when the client dies with two of them -- `mount_test
 * die' connects twice to an endpoint this run serves, and dies.  [31] is the
 * real ext_server keeping a client's right through a failed open: it let the
 * right go and so did the request's destruction, and the second release came
 * out of the reference an open file was counting on.
 *
 * ── Two loads in flight at exec_server (#964) ──
 *
 * [32] mounts /mount_test again and has exec_server load a program from it,
 * whose open the liar holds until the arm lets it go (LIAR_STALL), and then a
 * second, /hello_exec from "/", with the first held: the second must come
 * back.  exec_server serves its file port with a pool of threads, so that one
 * execve held on a file does not hold the next; with one thread, the second
 * waited until the first was let go.  Let go, the first comes back as a name
 * the liar does not have.
 *
 * ── Waiting for a mount (#964) ──
 *
 * [33] is netname_notify_mount(): a watcher of "/" is told at once, with "/"'s
 * port; a watcher of /mount_test, which is not mounted then, is told nothing
 * until the arm checks the mount in, and then the mount's port.  The name
 * server sends each before it answers, so the arm receives without waiting,
 * and a notification that came later is a WRONG and not a boot that never
 * ends.  netname_wait_mount() of "/" last, once "/" has been told at once.
 * The HAL waits for "/" so, whose disk holds the modules the bundle does not.
 *
 * [42], asked after it, is the same wait with a limit, netname_wait_mount_for()
 * (#1153): of a prefix nobody mounts it must run out and hand back no port, and
 * of "/", with no time to wait at all, it must hand back "/"'s.  How long it
 * waits is netname_test's [11] to ask.  [1] does not wait for "/" with it, but
 * by the look-up: a wait that never ended there would leave [33] and [42] not
 * asked, which are what would say why.
 *
 * ── What ext_server's FLIPC endpoint takes from a client (#715) ──
 *
 * Any task could look the endpoint up by name and connect, and the server
 * took the write's source and the read's cap from memory the client writes:
 * a write's data offset and length, and the forward channel's header.  [34]
 * asks that the name is gone and that "/"'s port hands the endpoint's out.
 * The rest connect on a channel of 4 KiB, the smallest, once the endpoint has
 * a place for one client more: [35] writes whose data lie past the reverse
 * channel's region, its header saying 0xFFFFFFFF, on a directory so that
 * nothing is written whatever the answer; [36] a read longer than the forward
 * channel's region, its header saying the same, which must answer the
 * region's length and the bytes the Mach path reads; [37] a handle with bit 32
 * set over this task's own fid, which must be no handle; [38] a read and a
 * write at offset 2^44, past the 4 GiB the backend takes, which both paths
 * must refuse.  Each asks after that ext_server still answers.
 *
 * ── What ext_server's Mach path takes from a client (#714) ──
 *
 * A VFS request names its mount by the port it is sent to, whose protected
 * payload is the mount's slot, and a file's pager listens in the same port
 * set.  [39] is [37] on the Mach path: a read, a write and a close naming this
 * task's fid with bit 32 set must each be no handle -- the write on a
 * directory, so that the directory's own refusal tells a handle that reached
 * it -- and the fid itself reads after them.  [40] a read at offset 1 of
 * 0xFFFFFFFF bytes, whose end is past 32 bits, must answer the file's bytes
 * from offset 1, as many as a read of exactly those.  [41] a stat sent to a
 * file's pager instead of its mount, in the VFS protocol and in ext_server's
 * own, must be no routine of that port's, MIG_BAD_ID, and ext_server must
 * answer after them.  [41] is last: where a request is taken on any port, it
 * is the one that kills ext_server.
 */

#include <mach.h>
#include <mach/message.h>
#include <mach/mig_errors.h>		/* MIG_SERVER_DIED */
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>
#include <mach/bootstrap.h>		/* [26] */
#include <mach/cap_types.h>
#include <mach_init.h>			/* name_server_port */

#include <stdio.h>
#include <string.h>

#include <servers/netname.h>
#include <servers/netname_defs.h>
#include <servers/netname_wait.h>	/* netname_wait_mount(): [33] */

#include <libcap.h>
#include <libvfs.h>
#include <vfs_flipc.h>
#include <flipc2.h>
#include <pthread.h>

#include "vfs.h"			/* fs_open(), fs_close(): [27], [31] */
#include "flipc2_endpoint.h"		/* flipc2_endpoint_connect_rpc(): [28] */
#include "exec.h"			/* exec_load(): [32] */
#include "exec_types.h"			/* EXEC_OK, EXEC_ERR_NOT_FOUND: [32] */
#include "ext2fs_server.h"		/* ext2_stat(): [41] */
#include "mount_test.h"

#define	MT_PREFIX	"/mount_test"
#define	MT_ARMS		42
#define	MT_WAIT_STEPS	1200		/* x 100 ms: "/" has 120 s to appear */

/* #574: what `mount_test die' checks in and dies with, and the word it waits
 * for from the main run before it dies. */
#define	MT_DEAD_PREFIX	"/mount_test_dead"
#define	MT_DEAD_NAME	"mount_test_dead"
#define	MT_SEEN_NAME	"mount_test_seen"

/* #911: the endpoints [29] and [30] connect to, served by this run; `mount_test
 * die' connects to the second twice before it dies. */
#define	MT_OWN_EP	"flipc.mount_test_own"
#define	MT_PAIR_EP	"flipc.mount_test_pair"

static int	passed, arms;

static void
mt_result(int ok)
{
	arms++;
	if (ok)
		passed++;
}

/*
 * One look-up of `path', the reference it hands back given back: the caller
 * compares the name, which outlives that reference for a port this task holds
 * another right to -- the receive right of its own mount, or the reference [1]
 * keeps to "/"'s.
 */
static kern_return_t
mt_look_up(const char *path, mach_port_t *port, netname_name_t matched)
{
	kern_return_t kr;

	*port = MACH_PORT_NULL;
	matched[0] = '\0';
	kr = netname_look_up_mount(name_server_port, (char *)path, port,
				   matched);
	if (kr == NETNAME_SUCCESS && MACH_PORT_VALID(*port))
		(void)mach_port_deallocate(mach_task_self(), *port);
	return kr;
}

/* Whether `path' still resolves to `want' under `prefix'. */
static int
mt_resolves(const char *path, mach_port_t want, const char *prefix)
{
	netname_name_t	matched;
	mach_port_t	got;

	return mt_look_up(path, &got, matched) == NETNAME_SUCCESS &&
	       got == want && strcmp(matched, prefix) == 0;
}

static mach_port_t
another_port(void)
{
	mach_port_t p = MACH_PORT_NULL;

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p)
	    != KERN_SUCCESS)
		return MACH_PORT_NULL;
	if (mach_port_insert_right(mach_task_self(), p, p,
				   MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS)
		return MACH_PORT_NULL;
	return p;
}

static int
mt_all(const char *buf, char c, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (buf[i] != c)
			return 0;
	return 1;
}

/* What a read into this buffer may write past its first LIAR_SIZE bytes. */
static struct {
	char	buf[LIAR_SIZE];
	char	guard[2 * LIAR_MORE_BY];
} mt_read;

static void
mt_read_reset(void)
{
	memset(mt_read.buf, 0, sizeof mt_read.buf);
	memset(mt_read.guard, 0xA5, sizeof mt_read.guard);
}

static int
mt_guard_intact(void)
{
	return mt_all(mt_read.guard, (char)0xA5, sizeof mt_read.guard);
}

static void
mt_print_buf(char *out, size_t size)
{
	size_t i;

	for (i = 0; i < LIAR_SIZE && i + 1 < size; i++) {
		unsigned char c = (unsigned char)mt_read.buf[i];
		out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
	}
	out[i] = '\0';
}

/*
 * #911: an endpoint this run serves for [29] and [30], and what its pump has
 * seen: connections made, and connections ended -- by a token's dead name,
 * the only way a connection ends now.
 */
struct mt_ep {
	const char		*name;
	uint32_t		max;
	flipc2_endpoint_t	ep;
	volatile uint32_t	news;
	volatile uint32_t	deads;
};

static struct mt_ep	mt_own = { MT_OWN_EP, 1, 0, 0, 0 };
static struct mt_ep	mt_pair = { MT_PAIR_EP, 2, 0, 0, 0 };

static void *
mt_ep_pump(void *arg)
{
	struct mt_ep		*e = arg;
	flipc2_ep_event_t	ev;

	for (;;) {
		if (flipc2_endpoint_pump(e->ep, 100, &ev) != FLIPC2_SUCCESS) {
			thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
			continue;
		}
		if (ev.type == FLIPC2_EP_EVENT_NEW) {
			e->news++;
		} else if (ev.type == FLIPC2_EP_EVENT_DEAD) {
			flipc2_channel_destroy(ev.fwd_ch);
			flipc2_channel_destroy(ev.rev_ch);
			e->deads++;
		}
	}
	return NULL;
}

/* NULL, or what failed. */
static const char *
mt_ep_start(struct mt_ep *e)
{
	pthread_t	t;

	if (flipc2_endpoint_create(e->name, e->max, VFS_FLIPC_CHANNEL_SIZE,
				   VFS_FLIPC_RING_ENTRIES, 0, &e->ep)
	    != FLIPC2_SUCCESS)
		return "flipc2_endpoint_create failed";
	if (pthread_create(&t, NULL, mt_ep_pump, e) != 0)
		return "pthread_create failed";
	return NULL;
}

/* Wait up to `tenths' tenths of a second for `*counter' to reach `want'. */
static int
mt_reaches(volatile uint32_t *counter, uint32_t want, unsigned int tenths)
{
	unsigned int	i;

	for (i = 0; i < tenths && *counter < want; i++)
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
	return *counter >= want;
}

/*
 * `mount_test die''s half of [30]: two connections to the main run's pair
 * endpoint, which this task's death must end, both of them.  The endpoint may
 * not be up yet, so the first connect is tried until it is.  How many were
 * made.
 */
static int
mt_die_connect(void)
{
	flipc2_channel_t	fwd, rev;
	flipc2_return_t		ret = FLIPC2_ERR_NAME_NOT_FOUND;
	unsigned int		step;
	int			made = 0;

	for (step = 0; step < MT_WAIT_STEPS; step++) {
		ret = flipc2_endpoint_connect(MT_PAIR_EP, 0, 0, &fwd, &rev);
		if (ret != FLIPC2_ERR_NAME_NOT_FOUND)
			break;
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
	}
	if (ret == FLIPC2_SUCCESS) {
		made++;
		ret = flipc2_endpoint_connect(MT_PAIR_EP, 0, 0, &fwd, &rev);
		if (ret == FLIPC2_SUCCESS)
			made++;
	}
	if (made == 2)
		printf("mount_test (die): two connections to " MT_PAIR_EP
		       "\n");
	else
		printf("mount_test (die): WRONG — %d of 2 connections to "
		       MT_PAIR_EP ", the last answered %d\n", made, ret);
	return made;
}

/*
 * `mount_test die' (#574): check a name and a mount in, both signed, wait for
 * the main run to say it has seen the mount, and terminate this task with both
 * still checked in -- no exit path and no cleanup, as a server that faults.
 * Since #911 it also connects twice to the main run's pair endpoint first, and
 * dies with both connections open.
 */
static int
mt_die(void)
{
	mach_port_t	port = MACH_PORT_NULL, sig = MACH_PORT_NULL, seen;
	struct uros_cap	tok;
	char		blob[CAP_TOKEN_MAX];
	kern_return_t	km = KERN_FAILURE, kn = KERN_FAILURE;
	unsigned int	step;

	printf("mount_test (die): started (#574)\n");
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &port) == KERN_SUCCESS &&
	    mach_port_insert_right(mach_task_self(), port, port,
				   MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS &&
	    urmach_netname_signature(&sig) == KERN_SUCCESS) {
		km = cap_request(RESOURCE_MOUNT_POINT,
				 cap_name_hash(MT_DEAD_PREFIX),
				 CAP_OP_MOUNT_REGISTER, 0, &tok);
		if (km == KERN_SUCCESS) {
			memcpy(blob, &tok, sizeof tok);
			km = netname_check_in_mount(name_server_port,
						    MT_DEAD_PREFIX, sig, port,
						    blob,
						    (mach_msg_type_number_t)
						    sizeof tok);
		}
		kn = netname_check_in(name_server_port, MT_DEAD_NAME, sig,
				      port);
	}
	if (km == KERN_SUCCESS && kn == KERN_SUCCESS)
		printf("mount_test (die): " MT_DEAD_PREFIX " and \""
		       MT_DEAD_NAME "\" checked in\n");
	else
		printf("mount_test (die): WRONG — the mount: %d, the name: %d\n",
		       km, kn);

	(void)mt_die_connect();			/* [30], #911 */

	for (step = 0; step < MT_WAIT_STEPS; step++) {
		seen = MACH_PORT_NULL;
		if (netname_look_up(name_server_port, "", MT_SEEN_NAME, &seen)
		    == NETNAME_SUCCESS) {
			(void)mach_port_deallocate(mach_task_self(), seen);
			break;
		}
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
	}
	if (step == MT_WAIT_STEPS)
		printf("mount_test (die): WRONG — the main run never said it "
		       "had seen the mount, after %u s\n", MT_WAIT_STEPS / 10);
	printf("mount_test (die): dying with both still checked in\n");
	(void)task_terminate(mach_task_self());
	return 1;
}

/*
 * [21] to [24] (#574), with this run's signature and the spare port it mounts
 * with.  See the top of this file.
 */
static void
mt_death_arms(mach_port_t sig, mach_port_t other)
{
	netname_name_t	matched;
	mach_port_t	dead = MACH_PORT_NULL, got;
	mach_port_type_t type;
	struct uros_cap	tok;
	char		blob[CAP_TOKEN_MAX];
	kern_return_t	kr = KERN_FAILURE;
	unsigned int	step;
	int		seen = 0, signalled = 0, died = 0;

	/* [21] The mount, then its server's death. */
	for (step = 0; step < MT_WAIT_STEPS; step++) {
		dead = MACH_PORT_NULL;
		matched[0] = '\0';
		kr = netname_look_up_mount(name_server_port,
					   MT_DEAD_PREFIX "/x", &dead, matched);
		if (kr == NETNAME_SUCCESS && MACH_PORT_VALID(dead) &&
		    strcmp(matched, MT_DEAD_PREFIX) == 0) {
			seen = 1;
			break;
		}
		if (kr == NETNAME_SUCCESS && MACH_PORT_VALID(dead))
			(void)mach_port_deallocate(mach_task_self(), dead);
		dead = MACH_PORT_NULL;
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
	}
	if (seen)
		signalled = (netname_check_in(name_server_port, MT_SEEN_NAME,
					      sig, other) == NETNAME_SUCCESS);
	for (step = 0; signalled && step < MT_WAIT_STEPS; step++) {
		if (mach_port_type(mach_task_self(), dead, &type)
		    == KERN_SUCCESS && (type & MACH_PORT_TYPE_DEAD_NAME)) {
			died = 1;
			break;
		}
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
	}
	mt_result(died);
	if (died)
		printf("mount_test: [21] " MT_DEAD_PREFIX " was mounted by "
		       "`mount_test die', which then terminated with it "
		       "checked in: this task's right to its port is dead\n");
	else
		printf("mount_test: [21] WRONG — %s\n",
		       !seen ? "`mount_test die' never mounted " MT_DEAD_PREFIX
		       : !signalled ? "could not check \"" MT_SEEN_NAME "\" in "
		       "to let it die" : "its port never died");

	/* [22] The mount went with its server, and the name server answers. */
	if (!died) {
		printf("mount_test: [22] WRONG — not asked: no death\n");
		mt_result(0);
	} else {
		for (step = 0; step < 50; step++) {
			kr = mt_look_up(MT_DEAD_PREFIX "/x", &got, matched);
			if (kr != NETNAME_SUCCESS ||
			    strcmp(matched, MT_DEAD_PREFIX) != 0)
				break;
			thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
		}
		if (kr == NETNAME_SUCCESS && strcmp(matched, "/") == 0) {
			printf("mount_test: [22] after its server's death "
			       MT_DEAD_PREFIX "/x resolves to \"/\": the mount "
			       "went with it, and the name server answers\n");
			mt_result(1);
		} else {
			printf("mount_test: [22] WRONG — after its server's death "
			       "a look-up under " MT_DEAD_PREFIX ": %d, matched "
			       "\"%s\"%s\n", kr, matched,
			       kr == MIG_SERVER_DIED ? ": the name server died "
			       "answering it" : "");
			mt_result(0);
		}
	}

	/* [23] The name went with it too. */
	if (!died) {
		printf("mount_test: [23] WRONG — not asked: no death\n");
		mt_result(0);
	} else {
		got = MACH_PORT_NULL;
		kr = netname_look_up(name_server_port, "", MT_DEAD_NAME, &got);
		if (kr == NETNAME_SUCCESS && MACH_PORT_VALID(got))
			(void)mach_port_deallocate(mach_task_self(), got);
		if (kr == NETNAME_NOT_CHECKED_IN) {
			printf("mount_test: [23] \"" MT_DEAD_NAME "\" is gone "
			       "with its server: NETNAME_NOT_CHECKED_IN\n");
			mt_result(1);
		} else {
			printf("mount_test: [23] WRONG — \"" MT_DEAD_NAME "\" "
			       "after its server's death: %d, not "
			       "NETNAME_NOT_CHECKED_IN (%d)\n", kr,
			       NETNAME_NOT_CHECKED_IN);
			mt_result(0);
		}
	}

	/* [24] And the prefix is free: this run mounts it, and takes it out. */
	if (!died) {
		printf("mount_test: [24] WRONG — not asked: no death\n");
		mt_result(0);
	} else {
		kr = cap_request(RESOURCE_MOUNT_POINT,
				 cap_name_hash(MT_DEAD_PREFIX),
				 CAP_OP_MOUNT_REGISTER, 0, &tok);
		if (kr == KERN_SUCCESS) {
			memcpy(blob, &tok, sizeof tok);
			kr = netname_check_in_mount(name_server_port,
						    MT_DEAD_PREFIX, sig, other,
						    blob,
						    (mach_msg_type_number_t)
						    sizeof tok);
		}
		if (kr == NETNAME_SUCCESS &&
		    netname_check_out_mount(name_server_port, MT_DEAD_PREFIX,
					    sig) == NETNAME_SUCCESS) {
			printf("mount_test: [24] " MT_DEAD_PREFIX " mounted again "
			       "by this task, and checked out\n");
			mt_result(1);
		} else {
			printf("mount_test: [24] WRONG — " MT_DEAD_PREFIX " "
			       "mounted again by this task: %d%s\n", kr,
			       kr == NETNAME_MOUNT_EXISTS ? ", the dead server's "
			       "mount still in the way" : "");
			mt_result(0);
		}
	}

	if (signalled)
		(void)netname_check_out(name_server_port, MT_SEEN_NAME, sig);
	if (MACH_PORT_VALID(dead))
		(void)mach_port_deallocate(mach_task_self(), dead);
}

/*
 * #911 [31]: whether a no-senders notification is waiting on `notify', within
 * `tenths' tenths of a second.
 */
static int
mt_no_senders(mach_port_t notify, unsigned int tenths)
{
	union {
		mach_msg_header_t	h;
		char			bytes[256];
	} m;
	mach_msg_return_t	mr;

	mr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m,
		      notify, tenths * 100, MACH_PORT_NULL);
	return mr == MACH_MSG_SUCCESS &&
	       m.h.msgh_id == MACH_NOTIFY_NO_SENDERS;
}

/*
 * [27] to [31] (#911), with the liar's port, "/"'s when there is one, and why
 * the two endpoints did not start when they did not.  See the top of this
 * file.
 */
static void
mt_rights_arms(mach_port_t liar, mach_port_t root, int have_root,
	       const char *eps_why)
{
	uint32_t		opens = liar_opens;
	uint32_t		tasks = liar_opens_with_a_task;
	mach_port_t		ep = MACH_PORT_NULL;
	mach_port_t		fe = MACH_PORT_NULL, re = MACH_PORT_NULL;
	mach_port_t		token = MACH_PORT_NULL, notify = MACH_PORT_NULL;
	mach_port_t		prev = MACH_PORT_NULL;
	flipc2_channel_t	f1, r1, f2, r2;
	flipc2_return_t		first, again, a, b;
	kern_return_t		full;
	vfs_u64_t		handle = 0, absent = 0;
	vfs_u32_t		type = 0;
	unsigned32		so = 0, eo = 0;
	kern_return_t		raw = KERN_FAILURE, kr, kn = KERN_FAILURE;
	kern_return_t		closed = KERN_FAILURE;
	int			control, early = 0, late = 0, ok;

	/*
	 * [27] fs_open hands the liar no task port.  Every open [13] to [19]
	 * made of /mount_test reached it, and it asked the right each one came
	 * with; [20] has unmounted it since, so the offer by hand goes to its
	 * port, which it still serves.  The control is the probe asked of this
	 * task's own port: if it could not see a task port where there is one,
	 * "none" would say nothing.
	 */
	control = mt_is_task(mach_task_self());
	raw = fs_open(liar, mach_task_self(), "/honest", VFS_O_RDONLY, 0,
		      &handle, &type);
	if (raw == KERN_SUCCESS)
		(void)fs_close(liar, handle);
	ok = control && opens > 0 && tasks == 0 &&
	     raw == MACH_SEND_INVALID_RIGHT;
	mt_result(ok);
	if (ok)
		printf("mount_test: [27] %u opens handed the liar a right that "
		       "is no task port, and this task's port offered by hand is "
		       "refused by the kernel: MACH_SEND_INVALID_RIGHT\n",
		       (unsigned)opens);
	else
		printf("mount_test: [27] WRONG — %u open(s) answered, %u with a "
		       "task port; this task's port offered by hand: %d, not "
		       "MACH_SEND_INVALID_RIGHT (%d)%s\n", (unsigned)opens,
		       (unsigned)tasks, raw, MACH_SEND_INVALID_RIGHT,
		       control ? "" : "; and the probe does not see this "
		       "task's own port as a task");

	/*
	 * [28] FLIPC's connect: the same offer, to [29]'s endpoint.  Not the
	 * liar's: that one accepts once, for libvfs in [17], and is served by
	 * nobody after, so a request that got through would wait for its answer
	 * for good.  This one is pumped for as long as this task lives; a
	 * request that got through would be answered, and take its free slot.
	 */
	raw = KERN_FAILURE;
	kr = netname_look_up(name_server_port, "", MT_OWN_EP, &ep);
	if (kr == NETNAME_SUCCESS && MACH_PORT_VALID(ep)) {
		raw = flipc2_endpoint_connect_rpc(ep, mach_task_self(), 0, 0,
						  &fe, &re, &so, &eo);
		if (raw == KERN_SUCCESS) {
			(void)mach_port_deallocate(mach_task_self(), fe);
			(void)mach_port_deallocate(mach_task_self(), re);
		}
		(void)mach_port_deallocate(mach_task_self(), ep);
	}
	mt_result(raw == MACH_SEND_INVALID_RIGHT);
	if (raw == MACH_SEND_INVALID_RIGHT)
		printf("mount_test: [28] this task's port offered to a FLIPC "
		       "endpoint as a connection's token is refused by the "
		       "kernel: MACH_SEND_INVALID_RIGHT\n");
	else
		printf("mount_test: [28] WRONG — this task's port offered to a "
		       "FLIPC endpoint as a connection's token: %d (look-up %d), "
		       "not MACH_SEND_INVALID_RIGHT (%d)\n", raw, kr,
		       MACH_SEND_INVALID_RIGHT);

	/*
	 * [29] A connection ends with its token.  The endpoint holds one; the
	 * control is a second connect refused while the first is held, without
	 * which a reconnect would show nothing.  That refusal is asked by hand,
	 * with a token this arm keeps: a refused request is destroyed with the
	 * right it brought, so the token's no-senders notification must come
	 * the moment it is asked for -- the endpoint's pump used to keep the
	 * right of every connect it refused.
	 */
	if (eps_why != NULL) {
		printf("mount_test: [29] WRONG — not asked: %s\n", eps_why);
		mt_result(0);
	} else {
		int	left = 0;

		first = flipc2_endpoint_connect(MT_OWN_EP, 0, 0, &f1, &r1);
		full = KERN_FAILURE;
		token = notify = ep = MACH_PORT_NULL;
		if (netname_look_up(name_server_port, "", MT_OWN_EP, &ep)
		    == NETNAME_SUCCESS &&
		    mach_port_allocate(mach_task_self(),
				       MACH_PORT_RIGHT_RECEIVE, &token)
		    == KERN_SUCCESS &&
		    mach_port_allocate(mach_task_self(),
				       MACH_PORT_RIGHT_RECEIVE, &notify)
		    == KERN_SUCCESS) {
			full = flipc2_endpoint_connect_rpc(ep, token, 0, 0,
							   &fe, &re, &so, &eo);
			if (full == KERN_SUCCESS) {
				(void)mach_port_deallocate(mach_task_self(),
							   fe);
				(void)mach_port_deallocate(mach_task_self(),
							   re);
			} else if (mach_port_request_notification(
					   mach_task_self(), token,
					   MACH_NOTIFY_NO_SENDERS, 1, notify,
					   MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev)
				   == KERN_SUCCESS) {
				left = !mt_no_senders(notify, 20);
			}
		}
		if (MACH_PORT_VALID(token))
			(void)mach_port_mod_refs(mach_task_self(), token,
						 MACH_PORT_RIGHT_RECEIVE, -1);
		if (MACH_PORT_VALID(notify))
			(void)mach_port_mod_refs(mach_task_self(), notify,
						 MACH_PORT_RIGHT_RECEIVE, -1);
		if (MACH_PORT_VALID(ep))
			(void)mach_port_deallocate(mach_task_self(), ep);
		token = notify = MACH_PORT_NULL;
		if (first == FLIPC2_SUCCESS)
			(void)flipc2_endpoint_disconnect(f1, r1);
		ok = mt_reaches(&mt_own.deads, 1, 50);
		again = flipc2_endpoint_connect(MT_OWN_EP, 0, 0, &f2, &r2);
		if (again == FLIPC2_SUCCESS)
			(void)flipc2_endpoint_disconnect(f2, r2);
		ok = ok && first == FLIPC2_SUCCESS &&
		     full == KERN_RESOURCE_SHORTAGE && !left &&
		     again == FLIPC2_SUCCESS;
		mt_result(ok);
		if (ok)
			printf("mount_test: [29] an endpoint of one slot, held: "
			       "a second connect refused with nothing of it "
			       "kept, and once the first let its token go the "
			       "endpoint saw it end and took a new one\n");
		else
			printf("mount_test: [29] WRONG — a connect: %d; another "
			       "while it held the slot: %d "
			       "(KERN_RESOURCE_SHORTAGE is %d)%s; ended seen %u "
			       "time(s); a connect after: %d\n", first, full,
			       KERN_RESOURCE_SHORTAGE,
			       left ? ", and its right kept" : "",
			       (unsigned)mt_own.deads, again);
	}

	/*
	 * [30] `mount_test die' connected twice and died: both connections
	 * end, and both slots take a new one.
	 */
	if (eps_why != NULL) {
		printf("mount_test: [30] WRONG — not asked: %s\n", eps_why);
		mt_result(0);
	} else {
		uint32_t	die_news, die_deads;

		ok = mt_reaches(&mt_pair.deads, 2, 100);
		die_news = mt_pair.news;	/* before this arm's own */
		die_deads = mt_pair.deads;
		a = flipc2_endpoint_connect(MT_PAIR_EP, 0, 0, &f1, &r1);
		b = flipc2_endpoint_connect(MT_PAIR_EP, 0, 0, &f2, &r2);
		if (a == FLIPC2_SUCCESS)
			(void)flipc2_endpoint_disconnect(f1, r1);
		if (b == FLIPC2_SUCCESS)
			(void)flipc2_endpoint_disconnect(f2, r2);
		ok = ok && die_news == 2 && a == FLIPC2_SUCCESS &&
		     b == FLIPC2_SUCCESS;
		mt_result(ok);
		if (ok)
			printf("mount_test: [30] `mount_test die' connected twice "
			       "and died: the endpoint saw both connections end, "
			       "and both slots took a new one\n");
		else
			printf("mount_test: [30] WRONG — `mount_test die' made %u "
			       "connection(s), %u seen to end; two new ones: %d "
			       "and %d\n", (unsigned)die_news,
			       (unsigned)die_deads, a, b);
	}

	/*
	 * [31] ext_server keeps a client's right through a failed open.  The
	 * token is this arm's own, so its only send rights are the ones
	 * ext_server holds: an open of a directory every "/" has, the
	 * notification asked for, a failed open, and no notification -- then
	 * the close lets the last right go, and the notification that comes is
	 * the control.
	 */
	if (!have_root) {
		printf("mount_test: [31] WRONG — not asked: no \"/\"\n");
		mt_result(0);
	} else {
		kr = mach_port_allocate(mach_task_self(),
					MACH_PORT_RIGHT_RECEIVE, &token);
		if (kr == KERN_SUCCESS)
			kr = mach_port_allocate(mach_task_self(),
						MACH_PORT_RIGHT_RECEIVE,
						&notify);
		if (kr == KERN_SUCCESS)
			kr = fs_open(root, token, "/mach_servers",
				     VFS_O_RDONLY, 0, &handle, &type);
		if (kr == KERN_SUCCESS)
			kr = mach_port_request_notification(mach_task_self(),
				token, MACH_NOTIFY_NO_SENDERS, 1, notify,
				MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
		if (kr == KERN_SUCCESS) {
			kn = fs_open(root, token, "/mount_test_911_absent",
				     VFS_O_RDONLY, 0, &absent, &type);
			early = mt_no_senders(notify, 2);
		}
		if (kr == KERN_SUCCESS) {
			closed = fs_close(root, handle);
			late = mt_no_senders(notify, 20);
		}
		if (MACH_PORT_VALID(token))
			(void)mach_port_mod_refs(mach_task_self(), token,
						 MACH_PORT_RIGHT_RECEIVE, -1);
		if (MACH_PORT_VALID(notify))
			(void)mach_port_mod_refs(mach_task_self(), notify,
						 MACH_PORT_RIGHT_RECEIVE, -1);
		ok = kr == KERN_SUCCESS && kn != KERN_SUCCESS && !early &&
		     closed == KERN_SUCCESS && late;
		mt_result(ok);
		if (ok)
			printf("mount_test: [31] ext_server held a client's right "
			       "through a failed open (%d) and let it go at the "
			       "close\n", kn);
		else if (kr != KERN_SUCCESS)
			printf("mount_test: [31] WRONG — not asked: the open of "
			       "/mach_servers or the notification failed (%d)\n",
			       kr);
		else
			printf("mount_test: [31] WRONG — after a failed open "
			       "(%d) ext_server held %s of the client's right; "
			       "the close: %d, %s\n", kn,
			       early ? "NONE" : "some",
			       closed, late ? "and then none"
			       : "and still some -- the control failed");
	}
}

/*
 * #964 [32]: one load by exec_server, on a thread of its own, so that two can
 * be in flight at once.  The program never runs: its task goes with the arm.
 * Static, and written once `done' is set: a load that never comes back leaves
 * its thread blocked here for the rest of the run.
 */
#define	MT_POOL_STEPS	300		/* x 100 ms: each wait of [32] */

struct mt_load {
	const char		*path;
	mach_port_t		exec_port;
	mach_port_t		task;
	kern_return_t		kr;
	int			rc;
	int			started;
	volatile uint32_t	done;
};

static struct mt_load	mt_held, mt_second;

static void *
mt_load(void *arg)
{
	static char	argv_blob[] = "mount_test_load\0";
	static char	envp_blob[] = "";
	struct mt_load	*l = arg;
	mach_port_t	thread = MACH_PORT_NULL;
	int		rc = -1;

	l->kr = exec_load(l->exec_port, l->task, mach_cap_port, (char *)l->path,
			  (pointer_t)argv_blob,
			  (mach_msg_type_number_t)sizeof argv_blob,
			  (pointer_t)envp_blob,
			  (mach_msg_type_number_t)sizeof envp_blob,
			  &thread, &rc);
	l->rc = rc;
	if (MACH_PORT_VALID(thread))
		(void)mach_port_deallocate(mach_task_self(), thread);
	__atomic_store_n(&l->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static int
mt_load_done(const struct mt_load *l)
{
	return __atomic_load_n(&l->done, __ATOMIC_ACQUIRE) != 0;
}

/* Wait up to MT_POOL_STEPS for `l' to come back; the steps it took. */
static unsigned int
mt_load_wait(const struct mt_load *l)
{
	unsigned int step;

	for (step = 0; step < MT_POOL_STEPS && !mt_load_done(l); step++)
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
	return step;
}

static int
mt_load_start(struct mt_load *l, const char *path, mach_port_t exec_port)
{
	pthread_t t;

	l->path = path;
	l->exec_port = exec_port;
	l->kr = KERN_FAILURE;
	l->rc = -1;
	if (task_create(mach_task_self(), NULL, 0, FALSE, &l->task)
	    != KERN_SUCCESS) {
		l->task = MACH_PORT_NULL;
		return 0;
	}
	if (pthread_create(&t, NULL, mt_load, l) != 0)
		return 0;
	(void)pthread_detach(t);
	l->started = 1;
	return 1;
}

static void
mt_load_end(struct mt_load *l)
{
	if (!MACH_PORT_VALID(l->task))
		return;
	(void)task_terminate(l->task);
	(void)mach_port_deallocate(mach_task_self(), l->task);
	l->task = MACH_PORT_NULL;
}

/*
 * [32] exec_server's file loads are served by more than one thread (#964).
 * A load of MT_PREFIX "/" LIAR_STALL is held at the liar's open, with the
 * thread of exec_server that asked it waiting for the answer; a load of
 * /hello_exec, from "/", must come back while it is held.  Then the first is
 * let go, and comes back as a name the liar does not have.
 */
static void
mt_pool_arm(mach_port_t mine, mach_port_t sig, char *tok_blob,
	    mach_msg_type_number_t tok_len, int have_tok, int have_root)
{
	mach_port_t	exec_port = MACH_PORT_NULL;
	char		why[128];
	unsigned int	step, second_steps = 0;
	int		mounted = 0, second_back = 0, first_back = 0;
	kern_return_t	kr;

	why[0] = '\0';
	if (!have_root)
		(void)snprintf(why, sizeof why, "no \"/\", where /hello_exec is");
	else if (!have_tok)
		(void)snprintf(why, sizeof why, "no capability for " MT_PREFIX);
	if (why[0] == '\0') {
		for (step = 0; step < MT_POOL_STEPS; step++) {
			if (netname_look_up(name_server_port, "",
					    (char *)"exec_server", &exec_port)
			    == NETNAME_SUCCESS && MACH_PORT_VALID(exec_port))
				break;
			exec_port = MACH_PORT_NULL;
			thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
		}
		if (!MACH_PORT_VALID(exec_port))
			(void)snprintf(why, sizeof why, "exec_server's name did "
				       "not come in %u s", MT_POOL_STEPS / 10);
	}
	if (why[0] == '\0') {
		kr = netname_check_in_mount(name_server_port, MT_PREFIX, sig,
					    mine, tok_blob, tok_len);
		mounted = (kr == NETNAME_SUCCESS);
		if (!mounted)
			(void)snprintf(why, sizeof why, MT_PREFIX " not mounted "
				       "again: %d", kr);
	}
	if (why[0] == '\0' &&
	    !mt_load_start(&mt_held, MT_PREFIX "/" LIAR_STALL, exec_port))
		(void)snprintf(why, sizeof why, "no task or no thread for the "
			       "first load");
	if (why[0] == '\0') {
		for (step = 0; step < MT_POOL_STEPS && !mt_load_done(&mt_held) &&
		     __atomic_load_n(&liar_stall_held, __ATOMIC_ACQUIRE) == 0;
		     step++)
			thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
		if (__atomic_load_n(&liar_stall_held, __ATOMIC_ACQUIRE) == 0)
			(void)snprintf(why, sizeof why, "the load of " MT_PREFIX
				       "/" LIAR_STALL " %s the liar's open",
				       mt_load_done(&mt_held)
				       ? "came back without reaching"
				       : "did not reach, in 30 s,");
	}
	if (why[0] == '\0') {
		if (!mt_load_start(&mt_second, "/hello_exec", exec_port))
			(void)snprintf(why, sizeof why, "no task or no thread for "
				       "the second load");
		else {
			second_steps = mt_load_wait(&mt_second);
			second_back = mt_load_done(&mt_second);
			first_back = mt_load_done(&mt_held);
		}
	}

	/* Whatever came of it, the liar lets go, and both loads are waited. */
	liar_stall_let_go();
	if (mt_held.started)
		(void)mt_load_wait(&mt_held);
	if (mt_second.started)
		(void)mt_load_wait(&mt_second);

	if (why[0] != '\0') {
		printf("mount_test: [32] WRONG — not asked: %s\n", why);
		mt_result(0);
	} else if (!second_back) {
		printf("mount_test: [32] WRONG — a load of /hello_exec not back "
		       "in %u s, one of " MT_PREFIX "/" LIAR_STALL " held at this "
		       "mount's open: exec_server's file loads wait for each "
		       "other; let go, the first %s (%d), the second %s (%d)\n",
		       MT_POOL_STEPS / 10,
		       mt_load_done(&mt_held) ? "came back" : "did not",
		       mt_held.rc, mt_load_done(&mt_second) ? "came back"
		       : "did not", mt_second.rc);
		mt_result(0);
	} else if (first_back) {
		printf("mount_test: [32] WRONG — the load of " MT_PREFIX "/"
		       LIAR_STALL " came back before it was let go: kr 0x%x, "
		       "result %d, and the liar holds its open\n", mt_held.kr,
		       mt_held.rc);
		mt_result(0);
	} else if (mt_second.kr == KERN_SUCCESS && mt_second.rc == EXEC_OK &&
		   mt_load_done(&mt_held) && mt_held.kr == KERN_SUCCESS &&
		   mt_held.rc == EXEC_ERR_NOT_FOUND) {
		printf("mount_test: [32] a load of " MT_PREFIX "/" LIAR_STALL
		       " held at this mount's open, and a load of /hello_exec "
		       "came back in under %u ms, EXEC_OK, the first still held; "
		       "let go, the first came back EXEC_ERR_NOT_FOUND\n",
		       (second_steps + 1) * 100);
		mt_result(1);
	} else {
		printf("mount_test: [32] WRONG — a load of /hello_exec, the "
		       "first held: kr 0x%x, result %d, not EXEC_OK (%d); let "
		       "go, the first: %s, kr 0x%x, result %d, not "
		       "EXEC_ERR_NOT_FOUND (%d)\n", mt_second.kr, mt_second.rc,
		       EXEC_OK, mt_load_done(&mt_held) ? "came back"
		       : "did not come back", mt_held.kr, mt_held.rc,
		       EXEC_ERR_NOT_FOUND);
		mt_result(0);
	}

	mt_load_end(&mt_held);
	mt_load_end(&mt_second);
	if (mounted)
		(void)netname_check_out_mount(name_server_port, MT_PREFIX, sig);
	if (MACH_PORT_VALID(exec_port))
		(void)mach_port_deallocate(mach_task_self(), exec_port);
}

/*
 * One notification of a mount, if one is waiting on `recv' now: the name
 * server sends it before it answers the request that caused it -- the
 * watcher's for a prefix that is mounted, the check-in's for one that was not
 * -- so a receive that does not wait is enough, and a notification that came
 * later would be a defect.  Whether it carried `want', and the receive's answer.
 */
static kern_return_t
mt_mount_told(mach_port_t recv, mach_port_t want, int *told)
{
	netname_notify_msg_t	m;
	kern_return_t		kr;

	*told = 0;
	memset(&m, 0, sizeof m);
	kr = mach_msg(&m.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m,
		      recv, 0, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS)
		return kr;
	*told = (m.head.msgh_id == NETNAME_NOTIFY_MOUNT_MSID &&
		 (m.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0 &&
		 m.body.msgh_descriptor_count == 1 &&
		 m.service.type == MACH_MSG_PORT_DESCRIPTOR &&
		 m.service.name == want);
	mach_msg_destroy(&m.head);
	return kr;
}

/* A watcher of `prefix' on a receive right of its own, or MACH_PORT_NULL. */
static mach_port_t
mt_watch_mount(const char *prefix, kern_return_t *kr)
{
	mach_port_t recv = MACH_PORT_NULL;

	*kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				 &recv);
	if (*kr != KERN_SUCCESS)
		return MACH_PORT_NULL;
	*kr = netname_notify_mount(name_server_port, (char *)prefix, recv);
	if (*kr != KERN_SUCCESS) {
		(void)mach_port_mod_refs(mach_task_self(), recv,
					 MACH_PORT_RIGHT_RECEIVE, -1);
		return MACH_PORT_NULL;
	}
	return recv;
}

static void
mt_unwatch(mach_port_t recv)
{
	if (MACH_PORT_VALID(recv))
		(void)mach_port_mod_refs(mach_task_self(), recv,
					 MACH_PORT_RIGHT_RECEIVE, -1);
}

/*
 * [33] netname_notify_mount() (#964).  A watcher of "/", which is mounted, is
 * told at once; a watcher of MT_PREFIX, which is not, is told nothing until
 * the arm checks the mount in, and then the mount's port.  Last,
 * netname_wait_mount() of "/", asked only once "/" has been told at once, so
 * that it cannot wait for good.
 */
static void
mt_notify_arm(mach_port_t mine, mach_port_t sig, char *tok_blob,
	      mach_msg_type_number_t tok_len, int have_tok, mach_port_t root,
	      int have_root)
{
	mach_port_t	got = MACH_PORT_NULL, recv;
	kern_return_t	kr, root_kr, early = KERN_FAILURE, late = KERN_FAILURE;
	kern_return_t	wait_kr = KERN_FAILURE;
	int		root_told = 0, early_told = 0, told = 0, waited = 0;
	int		mounted = 0;

	if (!have_root || !have_tok) {
		printf("mount_test: [33] WRONG — not asked: %s\n", !have_root
		       ? "no \"/\"" : "no capability for " MT_PREFIX);
		mt_result(0);
		return;
	}

	/* "/" is mounted: told at once. */
	recv = mt_watch_mount("/", &kr);
	root_kr = MACH_PORT_VALID(recv) ? mt_mount_told(recv, root, &root_told)
					: kr;
	mt_unwatch(recv);

	/* MT_PREFIX is not: told nothing, until the check-in. */
	recv = mt_watch_mount(MT_PREFIX, &kr);
	if (MACH_PORT_VALID(recv)) {
		early = mt_mount_told(recv, mine, &early_told);
		mounted = (netname_check_in_mount(name_server_port, MT_PREFIX,
						  sig, mine, tok_blob, tok_len)
			   == NETNAME_SUCCESS);
		if (mounted) {
			late = mt_mount_told(recv, mine, &told);
			(void)netname_check_out_mount(name_server_port,
						      MT_PREFIX, sig);
		}
		mt_unwatch(recv);
	} else
		early = kr;

	/* libnetname's wait, where it is known not to wait. */
	if (root_told) {
		wait_kr = netname_wait_mount(name_server_port, "/", &got);
		waited = (wait_kr == KERN_SUCCESS && got == root);
		if (MACH_PORT_VALID(got))
			(void)mach_port_deallocate(mach_task_self(), got);
	}

	if (root_told && early == MACH_RCV_TIMED_OUT && told && waited) {
		printf("mount_test: [33] a watcher of \"/\" told at once, with "
		       "\"/\"'s port, and netname_wait_mount() too; one of "
		       MT_PREFIX " told nothing before the mount, and its port "
		       "at the check-in\n");
		mt_result(1);
	} else {
		printf("mount_test: [33] WRONG — a watcher of \"/\": 0x%x, %s; "
		       "one of " MT_PREFIX ": before the mount 0x%x%s (nothing "
		       "is 0x%x), %s, at the check-in 0x%x, %s; "
		       "netname_wait_mount(\"/\"): %s\n", root_kr,
		       root_told ? "its port" : "not told its port", early,
		       early_told ? ", its port" : "", MACH_RCV_TIMED_OUT,
		       /* not judged here (#839) */
		       mounted ? "mounted" : "NOT mounted again", late,
		       told ? "its port" : "not told its port",
		       !root_told ? "not asked" : waited ? "its port"
		       : "not its port");
		mt_result(0);
	}
}

/*
 * [42] netname_wait_mount_for() (#1153): run out on a prefix nobody mounts,
 * and "/"'s port at once.  The watcher the first leaves with the name server
 * is taken off its list, which it says (#1157).
 */
#define	MT_ABSENT	"/mount_test_absent"
#define	MT_ABSENT_MS	50

static void
mt_wait_for_arm(mach_port_t root, int have_root)
{
	mach_port_t	none = MACH_PORT_NULL, got = MACH_PORT_NULL;
	kern_return_t	none_kr, kr;

	if (!have_root) {
		printf("mount_test: [42] WRONG — not asked: no \"/\"\n");
		mt_result(0);
		return;
	}
	none_kr = netname_wait_mount_for(name_server_port, MT_ABSENT,
					 MT_ABSENT_MS, &none);
	kr = netname_wait_mount_for(name_server_port, "/", 0, &got);
	if (none_kr == MACH_RCV_TIMED_OUT && none == MACH_PORT_NULL &&
	    kr == KERN_SUCCESS && got == root) {
		printf("mount_test: [42] a wait of %u ms for a mount at "
		       MT_ABSENT ", where nobody mounts, ran out with no port, "
		       "and one of 0 ms for \"/\" had its port (#1153)\n",
		       MT_ABSENT_MS);
		mt_result(1);
	} else {
		printf("mount_test: [42] WRONG — a wait of %u ms for a mount at "
		       MT_ABSENT ", where nobody mounts: 0x%x (run out is 0x%x), "
		       "port 0x%x; one of 0 ms for \"/\": 0x%x, port 0x%x "
		       "(\"/\"'s is 0x%x) (#1153)\n", MT_ABSENT_MS, none_kr,
		       MACH_RCV_TIMED_OUT, (unsigned)none, kr, (unsigned)got,
		       (unsigned)root);
		mt_result(0);
	}
	if (MACH_PORT_VALID(none))
		(void)mach_port_deallocate(mach_task_self(), none);
	if (MACH_PORT_VALID(got))
		(void)mach_port_deallocate(mach_task_self(), got);
}

/*
 * [34] to [38] (#715): what ext_server's FLIPC endpoint takes from a client,
 * asked of "/"'s on a channel of 4 KiB.  See the top of this file.
 */
#define	MT715_CHANNEL	4096u		/* FLIPC2_CHANNEL_SIZE_MIN */
#define	MT715_RING	16u		/* FLIPC2_RING_ENTRIES_MIN: what fits it */
#define	MT715_READ	8192u		/* more than such a channel's data */
#define	MT715_FILE	"/hello_world"	/* every "/" has it: make-disk-x86_64.sh */
#define	MT715_DIR	"/mach_servers"	/* and this, as [31] asks */
#define	MT715_OLD_NAME	"flipc.ext_server"	/* the name the endpoint had */
#define	MT715_WAIT	500		/* x 10 ms: an answer's time */
#define	MT715_PLACE	1000		/* x 10 ms: a place's, at the endpoint */
#define	MT715_FAR	(1ULL << 44)	/* block 2^32 of 4 KiB: block 0 as an int */

/*
 * One request on `rev', and its answer from `fwd' into *answer: 1 if it came
 * within MT715_WAIT steps.  Peeked at, not waited on: a server that died
 * would leave a wait for good, and these arms are to say WRONG of it.
 */
static int
mt715_ask(flipc2_channel_t fwd, flipc2_channel_t rev, uint32_t op,
	  uint64_t handle, uint64_t offset, uint64_t data_off,
	  uint64_t data_len, struct flipc2_desc *answer)
{
	static uint64_t		seq;
	struct flipc2_desc	*req, *rep = NULL;
	unsigned int		step;

	memset(answer, 0, sizeof *answer);
	req = flipc2_produce_wait(rev, FLIPC2_SPIN_DEFAULT);
	if (req == NULL)
		return 0;
	req->opcode      = op;
	req->flags       = 0;
	req->cookie      = ++seq;
	req->data_offset = data_off;
	req->data_length = data_len;
	req->param[0]    = 0;
	req->param[1]    = handle;
	req->param[2]    = offset;
	flipc2_produce_commit(rev);
	for (step = 0; step < MT715_WAIT && rep == NULL; step++) {
		rep = flipc2_consume_peek(fwd);
		if (rep == NULL)
			thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
	}
	if (rep == NULL)
		return 0;
	*answer = *rep;
	flipc2_consume_release(fwd);
	return answer->cookie == seq;
}

/* Whether ext_server still answers on the Mach path: a stat of MT715_FILE. */
static int
mt715_alive(mach_port_t root)
{
	vfs_stat_t st;

	return fs_stat(root, MT715_FILE, &st) == KERN_SUCCESS;
}

static void
mt_flipc_bounds_arms(mach_port_t root, int have_root)
{
	mach_port_t		ep = MACH_PORT_NULL, named = MACH_PORT_NULL;
	mach_port_t		token = MACH_PORT_NULL;
	flipc2_channel_t	fwd = 0, rev = 0;
	flipc2_return_t		con = FLIPC2_ERR_KERNEL;
	struct flipc2_desc	a, b;
	vfs_u64_t		dir = 0, file = 0;
	vfs_u32_t		type = 0;
	kern_return_t		kr = KERN_FAILURE, kd = KERN_FAILURE;
	kern_return_t		kf = KERN_FAILURE, look = KERN_FAILURE;
	kern_return_t		far = KERN_FAILURE;
	pointer_t		mach = 0;
	mach_msg_type_number_t	machn = 0;
	uint32_t		region = 0;
	unsigned int		full;
	int			res = -1, ok, got_a, got_b, same = 0, i;

	if (!have_root) {
		for (i = 34; i <= 38; i++) {
			printf("mount_test: [%d] WRONG — not asked: no \"/\"\n", i);
			mt_result(0);
		}
		return;
	}

	/*
	 * [34] Who may connect: a task that holds the mount's port.  The name
	 * the endpoint had is not in the name server, and the mount's port
	 * hands out the endpoint's.
	 */
	look = netname_look_up(name_server_port, "", MT715_OLD_NAME, &named);
	if (look == NETNAME_SUCCESS && MACH_PORT_VALID(named))
		(void)mach_port_deallocate(mach_task_self(), named);
	kr = fs_flipc_endpoint(root, &ep, &res);
	ok = look != NETNAME_SUCCESS && kr == KERN_SUCCESS && res == 0 &&
	     MACH_PORT_VALID(ep);
	mt_result(ok);
	if (ok)
		printf("mount_test: [34] \"/\"'s FLIPC endpoint has no name -- \""
		       MT715_OLD_NAME "\" answered %d -- and the mount's port "
		       "hands its port out (#715)\n", look);
	else
		printf("mount_test: [34] WRONG — \"" MT715_OLD_NAME "\" in the "
		       "name server: %d, where it must be none; the mount's port "
		       "handed out %s (%d, result %d) (#715)\n", look,
		       MACH_PORT_VALID(ep) ? "a port" : "none", kr, res);

	if (kr == KERN_SUCCESS && MACH_PORT_VALID(ep)) {
		/*
		 * The endpoint takes four clients, each for as long as it
		 * lives.  hal_server, exec_server and musl_test have three of
		 * the places by now, and a child of musl_test's that reads a
		 * file has the fourth until it ends: it is waited for (#1123).
		 */
		for (full = 0; full < MT715_PLACE; full++) {
			con = flipc2_endpoint_connect_port(ep, MT715_CHANNEL,
							   MT715_RING, &fwd,
							   &rev);
			if (con != FLIPC2_ERR_MAX_CLIENTS)
				break;
			thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
		}
		if (full != 0)
			printf("mount_test: [35] \"/\"'s FLIPC endpoint had no "
			       "place for one more, %u times 10 ms apart, and "
			       "then answered %d (#1123)\n", full, con);
		(void)mach_port_deallocate(mach_task_self(), ep);
	}
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&token);
	if (kr == KERN_SUCCESS) {
		kd = fs_open(root, token, MT715_DIR, VFS_O_RDONLY, 0, &dir,
			     &type);
		kf = fs_open(root, token, MT715_FILE, VFS_O_RDONLY, 0, &file,
			     &type);
	}
	if (con != FLIPC2_SUCCESS || kd != KERN_SUCCESS || kf != KERN_SUCCESS) {
		for (i = 35; i <= 38; i++) {
			printf("mount_test: [%d] WRONG — not asked: the connect "
			       "%d, the opens of " MT715_DIR " %d and of " MT715_FILE
			       " %d\n", i, con, kd, kf);
			mt_result(0);
		}
	} else {
		region = rev->data_size;

		/*
		 * [35] Two writes whose data lie outside the reverse channel's
		 * region -- one byte past its end, and one byte longer than
		 * it -- its header saying the region is as large as can be.
		 * On MT715_DIR, a directory: no file is written, whatever is
		 * answered.
		 */
		rev->hdr->data_size = 0xFFFFFFFFu;
		got_a = mt715_ask(fwd, rev, VFS_FLIPC_OP_WRITE, dir, 0,
				  (uint64_t)region + 1, 0, &a);
		got_b = mt715_ask(fwd, rev, VFS_FLIPC_OP_WRITE, dir, 0, 0,
				  (uint64_t)region + 1, &b);
		ok = got_a && got_b && a.status == VFS_FLIPC_ERR_INVAL &&
		     b.status == VFS_FLIPC_ERR_INVAL && mt715_alive(root);
		mt_result(ok);
		if (ok)
			printf("mount_test: [35] two FLIPC writes whose data lie "
			       "outside a 4 KiB channel's region of %u bytes, its "
			       "header saying 0xFFFFFFFF, were refused "
			       "VFS_FLIPC_ERR_INVAL, and ext_server answers after "
			       "them (#715)\n", (unsigned)region);
		else
			printf("mount_test: [35] WRONG — two FLIPC writes outside a "
			       "4 KiB channel's region of %u bytes: %s %d and %s "
			       "%d, where both must be VFS_FLIPC_ERR_INVAL (%d); "
			       "ext_server %s (#715)\n", (unsigned)region,
			       got_a ? "answered" : "no answer", (int)a.status,
			       got_b ? "answered" : "no answer", (int)b.status,
			       VFS_FLIPC_ERR_INVAL,
			       mt715_alive(root) ? "answers" : "does not answer");

		/*
		 * [36] A read longer than the forward channel's region, its
		 * header saying the region is as large as can be: the answer
		 * must fit the region, and be what the Mach path reads.
		 */
		region = fwd->data_size;
		fwd->hdr->data_size = 0xFFFFFFFFu;
		got_a = mt715_ask(fwd, rev, VFS_FLIPC_OP_READ, file, 0, 0,
				  MT715_READ, &a);
		ok = got_a && a.status == VFS_FLIPC_OK && a.data_offset == 0 &&
		     a.data_length == region;
		if (ok && fs_read(root, file, 0, region, &mach, &machn) ==
		    KERN_SUCCESS) {
			same = machn == region &&
			       memcmp(flipc2_data_ptr(fwd, 0), (void *)mach,
				      region) == 0;
			(void)vm_deallocate(mach_task_self(), mach, machn);
		}
		ok = ok && same && mt715_alive(root);
		mt_result(ok);
		if (ok)
			printf("mount_test: [36] a FLIPC read of %u bytes on a 4 "
			       "KiB channel, its header saying 0xFFFFFFFF, was "
			       "answered %u, the region's, the same bytes the Mach "
			       "path reads, and ext_server answers after it "
			       "(#715)\n", MT715_READ, (unsigned)region);
		else
			printf("mount_test: [36] WRONG — a FLIPC read of %u bytes on "
			       "a 4 KiB channel, its header saying 0xFFFFFFFF: %s, "
			       "status %d, %llu bytes at %llu, where it must be the "
			       "region's %u at 0%s; ext_server %s (#715)\n",
			       MT715_READ, got_a ? "answered" : "no answer",
			       (int)a.status, (unsigned long long)a.data_length,
			       (unsigned long long)a.data_offset, (unsigned)region,
			       got_a && !same ? ", and the bytes the Mach path "
			       "reads" : "",
			       mt715_alive(root) ? "answers" : "does not answer");

		/*
		 * [37] A handle at its full width: this task's fid with bit 32
		 * set is no handle, where the fid itself reads.
		 */
		got_a = mt715_ask(fwd, rev, VFS_FLIPC_OP_READ,
				  (1ULL << 32) + file, 0, 0, 64, &a);
		got_b = mt715_ask(fwd, rev, VFS_FLIPC_OP_READ, file, 0, 0, 64,
				  &b);
		ok = got_a && a.status == VFS_FLIPC_ERR_BADHANDLE && got_b &&
		     b.status == VFS_FLIPC_OK && b.data_length == 64 &&
		     mt715_alive(root);
		mt_result(ok);
		if (ok)
			printf("mount_test: [37] a FLIPC read naming handle 0x%llx, "
			       "fid %llu with bit 32 set, was refused "
			       "VFS_FLIPC_ERR_BADHANDLE, where fid %llu read 64 "
			       "bytes (#715)\n",
			       (unsigned long long)((1ULL << 32) + file),
			       (unsigned long long)file, (unsigned long long)file);
		else
			printf("mount_test: [37] WRONG — a FLIPC read naming handle "
			       "0x%llx: %s %d, where it must be "
			       "VFS_FLIPC_ERR_BADHANDLE (%d); fid %llu itself: %s "
			       "%d, %llu bytes; ext_server %s (#715)\n",
			       (unsigned long long)((1ULL << 32) + file),
			       got_a ? "answered" : "no answer", (int)a.status,
			       VFS_FLIPC_ERR_BADHANDLE, (unsigned long long)file,
			       got_b ? "answered" : "no answer", (int)b.status,
			       (unsigned long long)b.data_length,
			       mt715_alive(root) ? "answers" : "does not answer");

		/*
		 * [38] An offset past the 4 GiB the backend takes: a read of
		 * the file and a write on the directory at 2^44, which
		 * bext2_lblkno() would make block 0, refused as the Mach path
		 * refuses a read there -- one limit, fs_offset_ok(), asked of
		 * both paths.
		 */
		got_a = mt715_ask(fwd, rev, VFS_FLIPC_OP_READ, file, MT715_FAR,
				  0, 64, &a);
		got_b = mt715_ask(fwd, rev, VFS_FLIPC_OP_WRITE, dir, MT715_FAR,
				  0, 64, &b);
		far = fs_read(root, file, MT715_FAR, 64, &mach, &machn);
		if (far == KERN_SUCCESS)
			(void)vm_deallocate(mach_task_self(), mach, machn);
		ok = got_a && a.status == VFS_FLIPC_ERR_INVAL && got_b &&
		     b.status == VFS_FLIPC_ERR_INVAL &&
		     far == KERN_INVALID_ARGUMENT && mt715_alive(root);
		mt_result(ok);
		if (ok)
			printf("mount_test: [38] a FLIPC read and write at offset "
			       "0x%llx, past the 4 GiB the backend takes, were "
			       "refused VFS_FLIPC_ERR_INVAL, as the Mach path "
			       "refuses a read there: KERN_INVALID_ARGUMENT "
			       "(#715)\n", (unsigned long long)MT715_FAR);
		else
			printf("mount_test: [38] WRONG — a FLIPC read and write at "
			       "offset 0x%llx: %s %d and %s %d, where both must be "
			       "VFS_FLIPC_ERR_INVAL (%d); the Mach path's read %d, "
			       "where it must be KERN_INVALID_ARGUMENT (%d) "
			       "(#715)\n", (unsigned long long)MT715_FAR,
			       got_a ? "answered" : "no answer", (int)a.status,
			       got_b ? "answered" : "no answer", (int)b.status,
			       VFS_FLIPC_ERR_INVAL, far, KERN_INVALID_ARGUMENT);
	}
	if (kd == KERN_SUCCESS)
		(void)fs_close(root, dir);
	if (kf == KERN_SUCCESS)
		(void)fs_close(root, file);
	if (con == FLIPC2_SUCCESS)
		(void)flipc2_endpoint_disconnect(fwd, rev);
	if (MACH_PORT_VALID(token))
		(void)mach_port_mod_refs(mach_task_self(), token,
					 MACH_PORT_RIGHT_RECEIVE, -1);
}

/*
 * [39] to [41] (#714): what ext_server's Mach path takes from a client, asked
 * of "/".  See the top of this file.
 */
#define	MT714_PAST(h)	((1ULL << 32) + (h))	/* bit 32 over a handle */
#define	MT714_ALL	0xFFFFFFFFu		/* a count ending past 2^32 */
#define	MT714_PROT	1u			/* fs_mmap's: hints, vfs_mmap */

/*
 * [41] A stat of `file' sent to the file's pager instead of its mount, in the
 * VFS protocol and in ext_server's own, and a truncate to the size the file
 * has, which would change nothing wherever it landed: no routine of that
 * port's.  The VFS stat and the truncate reach the two VFS handlers that
 * pinned the slot before they asked for the mount, the ext2 stat the third.
 */
static void
mt714_pager_arm(mach_port_t root, mach_port_t pager, kern_return_t kmap,
		vfs_u64_t file, uint64_t file_size)
{
	vfs_stat_t	st;
	natural_t	size = 0;
	kern_return_t	kvfs = KERN_FAILURE, kext2 = KERN_FAILURE;
	kern_return_t	ktrunc = KERN_FAILURE;
	int		ok, alive;

	if (kmap == KERN_SUCCESS && MACH_PORT_VALID(pager)) {
		kvfs = fs_fstat(pager, file, &st);
		ktrunc = fs_truncate(pager, file, file_size);
		kext2 = ext2_stat(pager, (natural_t)file, &size);
	}
	alive = mt715_alive(root);
	ok = kmap == KERN_SUCCESS && kvfs == MIG_BAD_ID &&
	     ktrunc == MIG_BAD_ID && kext2 == MIG_BAD_ID && alive;
	mt_result(ok);
	if (ok)
		printf("mount_test: [41] a stat and a truncate of fid %llu sent "
		       "to the file's pager, and a stat in ext_server's own "
		       "protocol, were no routine of that port's, MIG_BAD_ID "
		       "each, and ext_server answers after them (#714)\n",
		       (unsigned long long)file);
	else
		printf("mount_test: [41] WRONG — a stat of fid %llu sent to the "
		       "file's pager: VFS %d and ext2 %d, and a truncate %d, "
		       "where each must be MIG_BAD_ID (%d); the map %d; "
		       "ext_server %s (#714)\n", (unsigned long long)file, kvfs,
		       kext2, ktrunc, MIG_BAD_ID, kmap,
		       alive ? "answers" : "does not answer");
}

static void
mt_client_input_arms(mach_port_t root, int have_root)
{
	mach_port_t		token = MACH_PORT_NULL, pager = MACH_PORT_NULL;
	vfs_u64_t		dir = 0, file = 0, own = 0;
	vfs_u32_t		type = 0, wrote = 0;
	vfs_stat_t		st;
	kern_return_t		kr = KERN_FAILURE, kd = KERN_FAILURE;
	kern_return_t		kf = KERN_FAILURE, ko = KERN_FAILURE;
	kern_return_t		ks = KERN_FAILURE, kmap = KERN_FAILURE;
	kern_return_t		kread, kwrite, kclose, kself, kall, kpart;
	pointer_t		data = 0, part = 0;
	mach_msg_type_number_t	n = 0, alln = 0, partn = 0;
	uint64_t		size = 0;
	char			byte = 'x';
	int			ok, same, i;

	if (!have_root) {
		for (i = 39; i <= 41; i++) {
			printf("mount_test: [%d] WRONG — not asked: no \"/\"\n", i);
			mt_result(0);
		}
		return;
	}
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&token);
	if (kr == KERN_SUCCESS) {
		kd = fs_open(root, token, MT715_DIR, VFS_O_RDONLY, 0, &dir,
			     &type);
		kf = fs_open(root, token, MT715_FILE, VFS_O_RDONLY, 0, &file,
			     &type);
		ko = fs_open(root, token, MT715_FILE, VFS_O_RDONLY, 0, &own,
			     &type);
	}
	if (kf == KERN_SUCCESS)
		ks = fs_fstat(root, file, &st);
	if (ks == KERN_SUCCESS)
		size = st.st_size;
	if (kd != KERN_SUCCESS || kf != KERN_SUCCESS || ko != KERN_SUCCESS ||
	    size <= 64) {
		for (i = 39; i <= 41; i++) {
			printf("mount_test: [%d] WRONG — not asked: the opens of "
			       MT715_DIR " %d and of " MT715_FILE " %d and %d, "
			       "its stat %d, %llu bytes\n", i, kd, kf, ko, ks,
			       (unsigned long long)size);
			mt_result(0);
		}
	} else {
		/*
		 * [39] A handle at its full width on the Mach path, as [37]
		 * asks it of FLIPC.  `own' is a fid of this arm's alone: a
		 * close that reached it closes no fid the next arms read.
		 */
		kread = fs_read(root, MT714_PAST(own), 0, 64, &data, &n);
		if (kread == KERN_SUCCESS)
			(void)vm_deallocate(mach_task_self(), data, n);
		kwrite = fs_write(root, MT714_PAST(dir), 0, (pointer_t)&byte, 1,
				  &wrote);
		kclose = fs_close(root, MT714_PAST(own));
		n = 0;
		kself = fs_read(root, own, 0, 64, &data, &n);
		if (kself == KERN_SUCCESS)
			(void)vm_deallocate(mach_task_self(), data, n);
		ok = kread == KERN_INVALID_ARGUMENT &&
		     kwrite == KERN_INVALID_ARGUMENT &&
		     kclose == KERN_INVALID_ARGUMENT && kself == KERN_SUCCESS &&
		     n == 64 && mt715_alive(root);
		mt_result(ok);
		if (ok)
			printf("mount_test: [39] a read, a write and a close naming "
			       "handle 0x%llx, fid %llu with bit 32 set, were each "
			       "refused KERN_INVALID_ARGUMENT on the Mach path, and "
			       "fid %llu read 64 bytes after them (#714)\n",
			       (unsigned long long)MT714_PAST(own),
			       (unsigned long long)own, (unsigned long long)own);
		else
			printf("mount_test: [39] WRONG — a read, a write and a "
			       "close naming fid %llu with bit 32 set: %d, %d and "
			       "%d, where each must be KERN_INVALID_ARGUMENT (%d); "
			       "fid %llu itself after them: %d, %u bytes; "
			       "ext_server %s (#714)\n", (unsigned long long)own,
			       kread, kwrite, kclose, KERN_INVALID_ARGUMENT,
			       (unsigned long long)own, kself, (unsigned)n,
			       mt715_alive(root) ? "answers" : "does not answer");

		/*
		 * [40] A read whose end is past 2^32: offset 1, 0xFFFFFFFF
		 * bytes.  It must answer the file's bytes from offset 1, as
		 * many as a read of exactly those, and the same.
		 */
		kall = fs_read(root, file, 1, MT714_ALL, &data, &alln);
		kpart = fs_read(root, file, 1, (vfs_u32_t)(size - 1), &part,
				&partn);
		same = kall == KERN_SUCCESS && kpart == KERN_SUCCESS &&
		       alln == size - 1 && partn == size - 1 &&
		       memcmp((void *)data, (void *)part, partn) == 0;
		if (kall == KERN_SUCCESS)
			(void)vm_deallocate(mach_task_self(), data, alln);
		if (kpart == KERN_SUCCESS)
			(void)vm_deallocate(mach_task_self(), part, partn);
		ok = same && mt715_alive(root);
		mt_result(ok);
		if (ok)
			printf("mount_test: [40] a read at offset 1 of 0x%x bytes "
			       "of a file of %llu answered its %llu bytes from 1, "
			       "the ones a read of exactly those answers (#714)\n",
			       MT714_ALL, (unsigned long long)size,
			       (unsigned long long)(size - 1));
		else
			printf("mount_test: [40] WRONG — a read at offset 1 of 0x%x "
			       "bytes of a file of %llu: %d, %u bytes, where it must "
			       "be the %llu from 1 that a read of exactly those "
			       "answers (%d, %u bytes)%s; ext_server %s (#714)\n",
			       MT714_ALL, (unsigned long long)size, kall,
			       (unsigned)alln, (unsigned long long)(size - 1),
			       kpart, (unsigned)partn,
			       kall == KERN_SUCCESS && alln == size - 1 ?
			       ", and other bytes" : "",
			       mt715_alive(root) ? "answers" : "does not answer");

		/*
		 * [41] Last: where a request is taken on any port, this is
		 * the one that kills ext_server.  The pager is the file's,
		 * from a map of it.
		 */
		kmap = fs_mmap(root, file, MT714_PROT, 0, &pager);
		mt714_pager_arm(root, pager, kmap, file, size);
	}
	if (MACH_PORT_VALID(pager))
		(void)mach_port_deallocate(mach_task_self(), pager);
	if (kd == KERN_SUCCESS)
		(void)fs_close(root, dir);
	if (kf == KERN_SUCCESS)
		(void)fs_close(root, file);
	if (ko == KERN_SUCCESS)
		(void)fs_close(root, own);
	if (MACH_PORT_VALID(token))
		(void)mach_port_mod_refs(mach_task_self(), token,
					 MACH_PORT_RIGHT_RECEIVE, -1);
}

int
main(int argc, char **argv)
{
	netname_name_t	matched;
	mach_port_t	root = MACH_PORT_NULL, mine = MACH_PORT_NULL;
	mach_port_t	sig = MACH_PORT_NULL, other = MACH_PORT_NULL, got;
	struct uros_cap	tok;
	char		tok_blob[CAP_TOKEN_MAX];
	int		have_root = 0, have_tok = 0, mounted = 0;
	const char	*why, *eps_why;
	kern_return_t	kr;
	unsigned int	step;
	char		shown[LIAR_SIZE + 1];

	if (argc > 1 && argv != NULL && argv[1] != NULL &&
	    strcmp(argv[1], "die") == 0)
		return mt_die();
	printf("mount_test: started (#716)\n");
	memset(tok_blob, 0, sizeof tok_blob);

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &mine) != KERN_SUCCESS ||
	    mach_port_insert_right(mach_task_self(), mine, mine,
				   MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS ||
	    urmach_netname_signature(&sig) != KERN_SUCCESS ||
	    (other = another_port()) == MACH_PORT_NULL) {
		printf("mount_test: WRONG — no port or no signature\n");
		printf("mount_test: 0 of %d arms passed -- WRONG\n", MT_ARMS);
		return 1;
	}
	why = liar_start(mine);
	if (why != NULL) {
		printf("mount_test: WRONG — the mount's server did not start: "
		       "%s\n", why);
		printf("mount_test: 0 of %d arms passed -- WRONG\n", MT_ARMS);
		return 1;
	}

	/* #911: [29]'s and [30]'s endpoints, early -- `mount_test die' looks
	 * for the second from the moment it starts. */
	eps_why = mt_ep_start(&mt_own);
	if (eps_why == NULL)
		eps_why = mt_ep_start(&mt_pair);

	/*
	 * [1] "/" is ext_server's.  The presence every arm about "/" stands on:
	 * a refusal to take over a mount that is not there shows nothing.
	 */
	for (step = 0; step < MT_WAIT_STEPS; step++) {
		root = MACH_PORT_NULL;
		matched[0] = '\0';
		kr = netname_look_up_mount(name_server_port, "/", &root,
					   matched);
		if (kr == NETNAME_SUCCESS && MACH_PORT_VALID(root))
			break;
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
	}
	have_root = (step < MT_WAIT_STEPS && strcmp(matched, "/") == 0);
	mt_result(have_root);
	if (have_root)
		printf("mount_test: [1] \"/\" is mounted, port 0x%x\n",
		       (unsigned)root);
	else
		printf("mount_test: [1] WRONG — no \"/\" mount after %u s "
		       "(kr=%d, matched \"%s\")\n", MT_WAIT_STEPS / 10, kr,
		       matched);

	/* [2] "/" checked out with no signature. */
	if (!have_root) {
		printf("mount_test: [2] WRONG — not asked: no \"/\"\n");
		mt_result(0);
	} else {
		kr = netname_check_out_mount(name_server_port, "/",
					     MACH_PORT_NULL);
		if (kr == NETNAME_INVALID_PORT && mt_resolves("/", root, "/")) {
			printf("mount_test: [2] \"/\" checked out with no "
			       "signature: NETNAME_INVALID_PORT, and \"/\" is "
			       "still 0x%x's\n", (unsigned)root);
			mt_result(1);
		} else {
			printf("mount_test: [2] WRONG — \"/\" checked out with "
			       "no signature: %d, not NETNAME_INVALID_PORT "
			       "(%d)%s\n", kr, NETNAME_INVALID_PORT,
			       mt_resolves("/", root, "/") ? ""
			       : ", and \"/\" is no longer ext_server's");
			mt_result(0);
		}
	}

	/* [3] "/" checked out with a signature that is not its owner's. */
	if (!have_root) {
		printf("mount_test: [3] WRONG — not asked: no \"/\"\n");
		mt_result(0);
	} else {
		kr = netname_check_out_mount(name_server_port, "/", sig);
		if (kr == NETNAME_NOT_YOURS && mt_resolves("/", root, "/")) {
			printf("mount_test: [3] \"/\" checked out with this "
			       "task's signature: NETNAME_NOT_YOURS, and \"/\" "
			       "is still 0x%x's\n", (unsigned)root);
			mt_result(1);
		} else {
			printf("mount_test: [3] WRONG — \"/\" checked out with "
			       "this task's signature: %d, not "
			       "NETNAME_NOT_YOURS (%d)%s\n", kr,
			       NETNAME_NOT_YOURS,
			       mt_resolves("/", root, "/") ? ""
			       : ", and \"/\" is no longer ext_server's");
			mt_result(0);
		}
	}

	/*
	 * [4] "/etc" checked in with no capability.  An empty token: what a
	 * task that never asked cap_server for one has to send.
	 */
	kr = netname_check_in_mount(name_server_port, "/etc", sig, mine,
				    tok_blob, 0);
	if (kr == CAP_ERR_INVALID_TOKEN &&
	    (!have_root || mt_resolves("/etc/passwd", root, "/"))) {
		printf("mount_test: [4] \"/etc\" checked in with no "
		       "capability: CAP_ERR_INVALID_TOKEN, and /etc/passwd "
		       "is still \"/\"'s\n");
		mt_result(1);
	} else {
		printf("mount_test: [4] WRONG — \"/etc\" checked in with no "
		       "capability: %d, not CAP_ERR_INVALID_TOKEN (%d)\n", kr,
		       CAP_ERR_INVALID_TOKEN);
		if (kr == NETNAME_SUCCESS)
			(void)netname_check_out_mount(name_server_port, "/etc",
						      sig);
		mt_result(0);
	}

	/* [5] A capability for "/etc", asked of cap_server: not this task's. */
	kr = cap_request(RESOURCE_MOUNT_POINT, cap_name_hash("/etc"),
			 CAP_OP_MOUNT_REGISTER, 0, &tok);
	if (kr == CAP_ERR_NOT_IN_MANIFEST) {
		printf("mount_test: [5] a capability for \"/etc\" is refused by "
		       "cap_server: CAP_ERR_NOT_IN_MANIFEST\n");
		mt_result(1);
	} else {
		printf("mount_test: [5] WRONG — a capability for \"/etc\": %d, "
		       "not CAP_ERR_NOT_IN_MANIFEST (%d)\n", kr,
		       CAP_ERR_NOT_IN_MANIFEST);
		mt_result(0);
	}

	/*
	 * [6] "/etc" checked in with this task's own capability, which is for
	 * /mount_test.  The token is valid -- only its prefix is not this one.
	 */
	kr = cap_request(RESOURCE_MOUNT_POINT, cap_name_hash(MT_PREFIX),
			 CAP_OP_MOUNT_REGISTER, 0, &tok);
	have_tok = (kr == KERN_SUCCESS);
	if (have_tok)
		memcpy(tok_blob, &tok, sizeof tok);
	else
		printf("mount_test: WRONG — this task's manifest grants "
		       MT_PREFIX ", and cap_server refused it: %d\n", kr);
	if (!have_tok) {
		printf("mount_test: [6] WRONG — not asked: no capability\n");
		mt_result(0);
	} else {
		kr = netname_check_in_mount(name_server_port, "/etc", sig,
					    mine, tok_blob,
					    (mach_msg_type_number_t)sizeof tok);
		if (kr == CAP_ERR_RESOURCE_MISMATCH &&
		    (!have_root || mt_resolves("/etc/passwd", root, "/"))) {
			printf("mount_test: [6] \"/etc\" checked in with the "
			       "capability for " MT_PREFIX ": "
			       "CAP_ERR_RESOURCE_MISMATCH, and /etc/passwd is "
			       "still \"/\"'s\n");
			mt_result(1);
		} else {
			printf("mount_test: [6] WRONG — \"/etc\" checked in "
			       "with the capability for " MT_PREFIX ": %d, not "
			       "CAP_ERR_RESOURCE_MISMATCH (%d)\n", kr,
			       CAP_ERR_RESOURCE_MISMATCH);
			if (kr == NETNAME_SUCCESS)
				(void)netname_check_out_mount(
					name_server_port, "/etc", sig);
			mt_result(0);
		}
	}

	/* [7] Its own prefix, with the right capability and no signature. */
	if (!have_tok) {
		printf("mount_test: [7] WRONG — not asked: no capability\n");
		mt_result(0);
	} else {
		kr = netname_check_in_mount(name_server_port, MT_PREFIX,
					    MACH_PORT_NULL, mine, tok_blob,
					    (mach_msg_type_number_t)sizeof tok);
		if (kr == NETNAME_INVALID_PORT &&
		    mt_look_up(MT_PREFIX "/honest", &got, matched)
		    == NETNAME_SUCCESS && strcmp(matched, MT_PREFIX) != 0) {
			printf("mount_test: [7] " MT_PREFIX " checked in with no "
			       "signature: NETNAME_INVALID_PORT\n");
			mt_result(1);
		} else {
			printf("mount_test: [7] WRONG — " MT_PREFIX " checked in "
			       "with no signature: %d, not "
			       "NETNAME_INVALID_PORT (%d)\n", kr,
			       NETNAME_INVALID_PORT);
			if (kr == NETNAME_SUCCESS)
				(void)netname_check_out_mount(
					name_server_port, MT_PREFIX,
					MACH_PORT_NULL);
			mt_result(0);
		}
	}

	/*
	 * [8] Signed by the port being mounted, which every task that looks
	 * the mount up holds a send right to.
	 */
	if (!have_tok) {
		printf("mount_test: [8] WRONG — not asked: no capability\n");
		mt_result(0);
	} else {
		kr = netname_check_in_mount(name_server_port, MT_PREFIX, mine,
					    mine, tok_blob,
					    (mach_msg_type_number_t)sizeof tok);
		if (kr == NETNAME_INVALID_PORT) {
			printf("mount_test: [8] " MT_PREFIX " checked in signed "
			       "by the port being mounted: "
			       "NETNAME_INVALID_PORT\n");
			mt_result(1);
		} else {
			printf("mount_test: [8] WRONG — " MT_PREFIX " checked in "
			       "signed by the port being mounted: %d, not "
			       "NETNAME_INVALID_PORT (%d)\n", kr,
			       NETNAME_INVALID_PORT);
			if (kr == NETNAME_SUCCESS)
				(void)netname_check_out_mount(
					name_server_port, MT_PREFIX, mine);
			mt_result(0);
		}
	}

	/* [9] The control for [7] and [8]: signature and capability both. */
	if (!have_tok) {
		printf("mount_test: [9] WRONG — not asked: no capability\n");
		mt_result(0);
	} else {
		kr = netname_check_in_mount(name_server_port, MT_PREFIX, sig,
					    mine, tok_blob,
					    (mach_msg_type_number_t)sizeof tok);
		mounted = (kr == NETNAME_SUCCESS);
		if (mounted &&
		    mt_resolves(MT_PREFIX "/honest", mine, MT_PREFIX)) {
			printf("mount_test: [9] " MT_PREFIX " checked in with "
			       "this task's signature and capability, and "
			       MT_PREFIX "/honest resolves to it\n");
			mt_result(1);
		} else {
			printf("mount_test: [9] WRONG — " MT_PREFIX " checked in "
			       "with this task's signature and capability: "
			       "%d%s\n", kr, mounted
			       ? ", and a look-up under it does not reach it"
			       : "");
			mt_result(0);
		}
	}

	/* [10] A second mount of a prefix that has one, capability or not. */
	if (!mounted) {
		printf("mount_test: [10] WRONG — not asked: [9] did not "
		       "mount\n");
		mt_result(0);
	} else {
		kr = netname_check_in_mount(name_server_port, MT_PREFIX, sig,
					    other, tok_blob,
					    (mach_msg_type_number_t)sizeof tok);
		if (kr == NETNAME_MOUNT_EXISTS &&
		    mt_resolves(MT_PREFIX "/honest", mine, MT_PREFIX)) {
			printf("mount_test: [10] " MT_PREFIX " checked in again "
			       "for another port: NETNAME_MOUNT_EXISTS\n");
			mt_result(1);
		} else {
			printf("mount_test: [10] WRONG — " MT_PREFIX " checked "
			       "in again for another port: %d, not "
			       "NETNAME_MOUNT_EXISTS (%d)\n", kr,
			       NETNAME_MOUNT_EXISTS);
			mt_result(0);
		}
	}

	/* [11] Its own mount checked out with no signature, and another. */
	if (!mounted) {
		printf("mount_test: [11] WRONG — not asked: [9] did not "
		       "mount\n");
		mt_result(0);
	} else {
		kern_return_t kr2;

		kr = netname_check_out_mount(name_server_port, MT_PREFIX,
					     MACH_PORT_NULL);
		kr2 = netname_check_out_mount(name_server_port, MT_PREFIX,
					      other);
		if (kr == NETNAME_INVALID_PORT && kr2 == NETNAME_NOT_YOURS &&
		    mt_resolves(MT_PREFIX "/honest", mine, MT_PREFIX)) {
			printf("mount_test: [11] " MT_PREFIX " checked out with "
			       "no signature: NETNAME_INVALID_PORT; with "
			       "another: NETNAME_NOT_YOURS; and it is still "
			       "mounted\n");
			mt_result(1);
		} else {
			printf("mount_test: [11] WRONG — " MT_PREFIX " checked "
			       "out with no signature: %d (not %d), with "
			       "another: %d (not %d)\n", kr,
			       NETNAME_INVALID_PORT, kr2, NETNAME_NOT_YOURS);
			mounted = mt_resolves(MT_PREFIX "/honest", mine,
					      MT_PREFIX);
			mt_result(0);
		}
	}

	/*
	 * [12] A path as long as netname_look_up_mount takes.  The name server
	 * received into 256 bytes, and the kernel destroyed a longer request
	 * unread: MIG_SERVER_DIED, from a server that was alive.
	 */
	{
		static char	path[NETNAME_PATH_MAX];
		size_t		len = sizeof MT_PREFIX "/" - 1;

		memcpy(path, MT_PREFIX "/", len);
		memset(path + len, 'a', sizeof path - 1 - len);
		path[sizeof path - 1] = '\0';
		kr = mt_look_up(path, &got, matched);
		if (kr == NETNAME_SUCCESS &&
		    (!mounted || (got == mine &&
				  strcmp(matched, MT_PREFIX) == 0))) {
			printf("mount_test: [12] a look-up of a %u-byte path is "
			       "answered, by \"%s\"\n",
			       (unsigned)(sizeof path - 1), matched);
			mt_result(1);
		} else {
			printf("mount_test: [12] WRONG — a look-up of a %u-byte "
			       "path: %d, matched \"%s\"\n",
			       (unsigned)(sizeof path - 1), kr, matched);
			mt_result(0);
		}
	}

	/* ── The reader: the Mach path first. ── */
	vfs_flipc_set_enabled(0);

	/* [13] The control: a read of an honest file, answered on Mach. */
	if (!mounted) {
		printf("mount_test: [13] WRONG — not asked: not mounted\n");
		mt_result(0);
	} else {
		vfs_fd_t fd = vfs_open(MT_PREFIX "/honest", VFS_O_RDONLY, 0);
		ssize_t	 n = -1;

		mt_read_reset();
		if (fd >= 0) {
			n = vfs_read(fd, mt_read.buf, LIAR_SIZE);
			(void)vfs_close(fd);
		}
		mt_print_buf(shown, sizeof shown);
		if (n == LIAR_SIZE && mt_all(mt_read.buf, 'M', LIAR_SIZE) &&
		    liar_mach_reads[LIAR_HONEST] > 0) {
			printf("mount_test: [13] %d bytes of an honest file read "
			       "on the Mach path: \"%s\"\n", (int)n, shown);
			mt_result(1);
		} else {
			printf("mount_test: [13] WRONG — an honest file on the "
			       "Mach path: fd %d, %ld bytes \"%s\", %u Mach "
			       "reads\n", fd, (long)n, shown,
			       liar_mach_reads[LIAR_HONEST]);
			mt_result(0);
		}
	}

	/* [14] A Mach read answered LIAR_MORE_BY bytes longer than asked. */
	if (!mounted) {
		printf("mount_test: [14] WRONG — not asked: not mounted\n");
		mt_result(0);
	} else {
		vfs_fd_t fd = vfs_open(MT_PREFIX "/more", VFS_O_RDONLY, 0);
		ssize_t	 n = 0;

		mt_read_reset();
		if (fd >= 0) {
			n = vfs_read(fd, mt_read.buf, LIAR_SIZE);
			(void)vfs_close(fd);
		}
		if (fd >= 0 && n == -1 && mt_guard_intact() &&
		    liar_mach_reads[LIAR_MORE] > 0) {
			printf("mount_test: [14] a read of %d bytes answered "
			       "with %d: refused, and nothing written past the "
			       "buffer\n", LIAR_SIZE, LIAR_SIZE + LIAR_MORE_BY);
			mt_result(1);
		} else {
			printf("mount_test: [14] WRONG — a read of %d bytes "
			       "answered with %d: returned %ld, %s, fd %d\n",
			       LIAR_SIZE, LIAR_SIZE + LIAR_MORE_BY, (long)n,
			       mt_guard_intact() ? "the guard after the buffer "
			       "intact" : "the guard after the buffer written",
			       fd);
			mt_result(0);
		}
	}

	/* [15] A Mach write answered as one byte more than was sent. */
	if (!mounted) {
		printf("mount_test: [15] WRONG — not asked: not mounted\n");
		mt_result(0);
	} else {
		vfs_fd_t fd = vfs_open(MT_PREFIX "/write_more", VFS_O_RDWR, 0);
		ssize_t	 n = 0;
		off_t	 at = -1;

		if (fd >= 0) {
			n = vfs_write(fd, "12345678", 8);
			at = vfs_lseek(fd, 0, VFS_SEEK_CUR);
			(void)vfs_close(fd);
		}
		if (fd >= 0 && n == -1 && at == 0) {
			printf("mount_test: [15] a write of 8 bytes answered as "
			       "9: refused, and the offset is still 0\n");
			mt_result(1);
		} else {
			printf("mount_test: [15] WRONG — a write of 8 bytes "
			       "answered as 9: returned %ld, offset %ld, fd "
			       "%d\n", (long)n, (long)at, fd);
			mt_result(0);
		}
	}

	/*
	 * [16] A read of 4 GiB, of a LIAR_SIZE-byte file.  The count went to
	 * the server in 32 bits, as zero, and zero bytes back read as the end
	 * of the file.
	 */
	if (!mounted) {
		printf("mount_test: [16] WRONG — not asked: not mounted\n");
		mt_result(0);
	} else {
		vfs_fd_t fd = vfs_open(MT_PREFIX "/honest", VFS_O_RDONLY, 0);
		ssize_t	 n = -1;

		mt_read_reset();
		if (fd >= 0) {
			n = vfs_read(fd, mt_read.buf, (size_t)1 << 32);
			(void)vfs_close(fd);
		}
		if (n == LIAR_SIZE && mt_all(mt_read.buf, 'M', LIAR_SIZE)) {
			printf("mount_test: [16] a read of 4 GiB of a %d-byte "
			       "file returns its %d bytes\n", LIAR_SIZE,
			       LIAR_SIZE);
			mt_result(1);
		} else {
			printf("mount_test: [16] WRONG — a read of 4 GiB of a "
			       "%d-byte file returned %ld, fd %d\n", LIAR_SIZE,
			       (long)n, fd);
			mt_result(0);
		}
	}

	/* ── The FLIPC path. ── */
	why = mounted ? liar_flipc_start() : "not mounted";
	if (why != NULL)
		printf("mount_test: WRONG — no FLIPC endpoint: %s\n", why);
	vfs_flipc_set_enabled(1);

	/* [17] The control: a read of an honest file, answered on FLIPC. */
	if (why != NULL) {
		printf("mount_test: [17] WRONG — not asked: no endpoint\n");
		mt_result(0);
	} else {
		vfs_fd_t fd = vfs_open(MT_PREFIX "/flipc_honest",
				       VFS_O_RDONLY, 0);
		ssize_t	 n = -1;

		mt_read_reset();
		if (fd >= 0) {
			n = vfs_read(fd, mt_read.buf, LIAR_SIZE);
			(void)vfs_close(fd);
		}
		mt_print_buf(shown, sizeof shown);
		if (n == LIAR_SIZE && mt_all(mt_read.buf, 'F', LIAR_SIZE) &&
		    liar_flipc_reads[LIAR_FLIPC_HONEST] > 0 &&
		    liar_mach_reads[LIAR_FLIPC_HONEST] == 0) {
			printf("mount_test: [17] %d bytes of an honest file read "
			       "through FLIPC: \"%s\"\n", (int)n, shown);
			mt_result(1);
		} else {
			printf("mount_test: [17] WRONG — an honest file through "
			       "FLIPC: fd %d, %ld bytes \"%s\", %u FLIPC and %u "
			       "Mach reads\n", fd, (long)n, shown,
			       liar_flipc_reads[LIAR_FLIPC_HONEST],
			       liar_mach_reads[LIAR_FLIPC_HONEST]);
			mt_result(0);
		}
	}

	/*
	 * [18] A FLIPC read answered LIAR_FLIPC_MORE_BY bytes longer than
	 * asked, from inside the region.  libvfs reads through a window of
	 * VFS_FLIPC_MAX_READ bytes it allocates on the fd's first read, and
	 * the extra bytes land past it.
	 *
	 * ⚠️ So a guard page is put where they land, or the arm would turn on
	 * what this task happens to have mapped there: the window is allocated
	 * first-fit, and a probe of its size, allocated and given back, finds
	 * the hole it will take.  Nothing in this task allocates between the
	 * probe and the read.  If the page cannot be placed the arm says so
	 * and judges by what the read returned.
	 */
	if (why != NULL) {
		printf("mount_test: [18] WRONG — not asked: no endpoint\n");
		mt_result(0);
	} else {
		vm_address_t	probe = 0, guard = 0;
		vfs_fd_t	fd;
		ssize_t		n = -1;
		int		guard_ok = 1;

		if (vm_allocate(mach_task_self(), &probe, VFS_FLIPC_MAX_READ,
				TRUE) == KERN_SUCCESS) {
			(void)vm_deallocate(mach_task_self(), probe,
					    VFS_FLIPC_MAX_READ);
			guard = probe + VFS_FLIPC_MAX_READ;
			if (vm_allocate(mach_task_self(), &guard, vm_page_size,
					FALSE) == KERN_SUCCESS)
				memset((void *)guard, 0xA5, vm_page_size);
			else
				guard = 0;
		}
		fd = vfs_open(MT_PREFIX "/flipc_more", VFS_O_RDONLY, 0);
		mt_read_reset();
		if (fd >= 0) {
			n = vfs_read(fd, mt_read.buf, LIAR_SIZE);
			(void)vfs_close(fd);
		}
		if (guard != 0) {
			guard_ok = mt_all((const char *)guard, (char)0xA5,
					  vm_page_size);
			(void)vm_deallocate(mach_task_self(), guard,
					    vm_page_size);
		}
		mt_print_buf(shown, sizeof shown);
		if (n == LIAR_SIZE && mt_all(mt_read.buf, 'M', LIAR_SIZE) &&
		    guard_ok && liar_flipc_reads[LIAR_FLIPC_MORE] > 0 &&
		    liar_mach_reads[LIAR_FLIPC_MORE] > 0) {
			printf("mount_test: [18] a FLIPC read answered %d bytes "
			       "longer than asked: refused, read again on the "
			       "Mach path (\"%s\")%s\n", LIAR_FLIPC_MORE_BY,
			       shown, guard ? ", nothing written past the "
			       "window" : ", no guard page could be placed");
			mt_result(1);
		} else {
			printf("mount_test: [18] WRONG — a FLIPC read answered "
			       "%d bytes longer than asked: %ld bytes \"%s\", "
			       "%u FLIPC and %u Mach reads, %s\n",
			       LIAR_FLIPC_MORE_BY, (long)n, shown,
			       liar_flipc_reads[LIAR_FLIPC_MORE],
			       liar_mach_reads[LIAR_FLIPC_MORE],
			       guard == 0 ? "no guard page placed" : guard_ok
			       ? "the page past the window intact"
			       : "the page past the window written");
			mt_result(0);
		}
	}

	/*
	 * [19] A FLIPC read answered from an offset that wraps to just before
	 * the data region, for a length that would fit.
	 */
	if (why != NULL) {
		printf("mount_test: [19] WRONG — not asked: no endpoint\n");
		mt_result(0);
	} else {
		vfs_fd_t fd = vfs_open(MT_PREFIX "/flipc_outside",
				       VFS_O_RDONLY, 0);
		ssize_t	 n = -1;

		mt_read_reset();
		if (fd >= 0) {
			n = vfs_read(fd, mt_read.buf, LIAR_SIZE);
			(void)vfs_close(fd);
		}
		mt_print_buf(shown, sizeof shown);
		if (n == LIAR_SIZE && mt_all(mt_read.buf, 'M', LIAR_SIZE) &&
		    liar_flipc_reads[LIAR_FLIPC_OUTSIDE] > 0 &&
		    liar_mach_reads[LIAR_FLIPC_OUTSIDE] > 0) {
			printf("mount_test: [19] a FLIPC read answered from "
			       "outside the data region: refused, read again on "
			       "the Mach path (\"%s\")\n", shown);
			mt_result(1);
		} else {
			printf("mount_test: [19] WRONG — a FLIPC read answered "
			       "from outside the data region: %ld bytes \"%s\", "
			       "%u FLIPC and %u Mach reads\n", (long)n, shown,
			       liar_flipc_reads[LIAR_FLIPC_OUTSIDE],
			       liar_mach_reads[LIAR_FLIPC_OUTSIDE]);
			mt_result(0);
		}
	}

	/* [20] The control for [11]: the mount's own signature checks it out. */
	if (!mounted) {
		printf("mount_test: [20] WRONG — not asked: not mounted\n");
		mt_result(0);
	} else {
		kr = netname_check_out_mount(name_server_port, MT_PREFIX, sig);
		if (kr == NETNAME_SUCCESS &&
		    mt_look_up(MT_PREFIX "/honest", &got, matched)
		    == NETNAME_SUCCESS && strcmp(matched, MT_PREFIX) != 0) {
			printf("mount_test: [20] " MT_PREFIX " checked out with "
			       "its own signature, and " MT_PREFIX "/honest "
			       "resolves to \"%s\" again\n", matched);
			mt_result(1);
		} else {
			printf("mount_test: [20] WRONG — " MT_PREFIX " checked "
			       "out with its own signature: %d, a look-up under "
			       "it now matches \"%s\"\n", kr, matched);
			mt_result(0);
		}
	}

	mt_death_arms(sig, other);

	/*
	 * [25] The notification that brings a dead server's receive right back
	 * to whoever lent it, through the stub that receives it (mount_notify.c).
	 */
	{
		mach_msg_id_t	id;
		mach_msg_size_t	size;

		why = mt_port_destroyed(&id, &size);
		mt_result(why == NULL);
		if (why == NULL)
			printf("mount_test: [25] a port-destroyed notification "
			       "(id %d, %u bytes) reached its MIG handler with "
			       "the receive right\n", (int)id, (unsigned)size);
		else
			printf("mount_test: [25] WRONG — a port-destroyed "
			       "notification (id %d, %u bytes): %s\n", (int)id,
			       (unsigned)size, why);
	}

	/*
	 * [26] A bootstrap request as long as bootstrap.defs allows: two module
	 * names of 63 characters, 176 bytes.  bootstrap received into 128, and a
	 * longer request was destroyed unread -- MIG_SERVER_DIED -- where the
	 * answer for a module that is not there is KERN_INVALID_ARGUMENT.
	 */
	{
		char			class[64], name[64];
		vm_offset_t		data = 0;
		mach_msg_type_number_t	count = 0;

		memset(class, 'c', sizeof class - 1);
		class[sizeof class - 1] = '\0';
		memset(name, 'n', sizeof name - 1);
		name[sizeof name - 1] = '\0';
		kr = bootstrap_get_module(bootstrap_port, class, name, &data,
					  &count);
		if (kr == KERN_SUCCESS && count > 0)
			(void)vm_deallocate(mach_task_self(), data, count);
		mt_result(kr == KERN_INVALID_ARGUMENT);
		if (kr == KERN_INVALID_ARGUMENT)
			printf("mount_test: [26] a bootstrap request as long as "
			       "its interface takes, two names of %u "
			       "characters, is answered: KERN_INVALID_ARGUMENT, "
			       "no such module\n", (unsigned)(sizeof class - 1));
		else
			printf("mount_test: [26] WRONG — a bootstrap request as "
			       "long as its interface takes: %d, not "
			       "KERN_INVALID_ARGUMENT (%d)%s\n", kr,
			       KERN_INVALID_ARGUMENT, kr == MIG_SERVER_DIED ?
			       ": bootstrap never saw it" : "");
	}

	mt_rights_arms(mine, root, have_root, eps_why);	/* [27] to [31], #911 */
	mt_pool_arm(mine, sig, tok_blob, (mach_msg_type_number_t)sizeof tok,
		    have_tok, have_root);			/* [32], #964 */
	mt_notify_arm(mine, sig, tok_blob, (mach_msg_type_number_t)sizeof tok,
		      have_tok, root, have_root);		/* [33], #964 */
	mt_wait_for_arm(root, have_root);		/* [42], #1153 */
	mt_flipc_bounds_arms(root, have_root);		/* [34] to [38], #715 */
	mt_client_input_arms(root, have_root);		/* [39] to [41], #714 */

	if (have_root)
		(void)mach_port_deallocate(mach_task_self(), root);
	/* #1106: of MT_ARMS, as the exit status asks -- an arm that never came
	 * to mt_result() is one the count must not leave out. */
	printf("mount_test: %d of %d arms passed%s\n", passed, MT_ARMS,
	       passed == arms && arms == MT_ARMS ? "" : " -- WRONG");
	return (passed == arms && arms == MT_ARMS) ? 0 : 1;
}
