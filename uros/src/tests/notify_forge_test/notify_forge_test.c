/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * notify_forge_test -- a message with a notification's id, sent by a task, is
 * refused where the kernel's is taken (#981).
 *
 * The kernel sends a notification through the send-once right that
 * mach_port_request_notification() made for it, so it arrives with a send-once
 * right in its local bits.  This test holds a send right to three ports that
 * receive notifications -- the HAL's, a token of a pipe it registers with
 * pipe_server, the port of a libflipc2 endpoint it serves itself -- and sends
 * each a message with a notification's id and size through that send right,
 * with a reply port of its own, and right after it a probe the receiver
 * answers in order (forge()).  What comes back says what it made of it:
 *
 *   refused   an error reply: MIG_BAD_ID from a demux that does not know the
 *             id, MIG_BAD_ARGUMENTS from a notify stub's check;
 *   believed  no reply, the probe's answer first, which is what a
 *             notification gets from the HAL and from an endpoint, or
 *             KERN_SUCCESS, which a notify stub answers once its handler has
 *             run -- and what it named has ended: the pipe's token is dead,
 *             the endpoint reported its live client dead.
 *
 * [4] asks the other half: a client of the endpoint that really goes is still
 * reported dead, from the kernel's own notification.
 *
 * [5] asks the same of a bit only the kernel may set in a header it delivers:
 * MACH_MSGH_BITS_PROTECTED_PAYLOAD, which says the local port field holds the
 * port's payload.  A task that set it itself had it handed on to a port with
 * no payload, beside the port's name (#1063).
 *
 * [6] asks that the kernel sets it where it must: on a send-once message -- a
 * reply, a reply with a port in it, a no-senders notification -- to a port
 * with a payload, received both by a thread waiting in its reply-and-receive
 * trap and by a plain receive.  The first is copied out by the hot path, whose
 * two send-once cases, the simple and the complex, gave the port's name and
 * no bit (#1089).
 *
 * Every line ends in "-- WRONG" when the arm fails; the last line counts the
 * arms that passed.
 */

#include <mach.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <mach/ndr.h>
#include <mach/notify.h>
#include <mach/thread_switch.h>
#include <sys/timers.h>		/* #1009: getclock(), wait_for()'s ms */
#include <mach_init.h>			/* name_server_port */

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <servers/netname_wait.h>

#include <flipc2.h>

#include "pipe_types.h"
#include "pipe_user.h"

#define ARMS		6
#define FORGE_WAIT_MS	20000		/* a slice of the wait for the first answer */
#define FORGE_STUCK_MS	120000		/* no answer to either in this: stuck (#1039) */
#define EVENT_WAIT_MS	2000		/* for the endpoint's pump to say a thing */
#define FORGED_NAME	0x981		/* a name the HAL is not asked to hold */
#define PROBE_ID	981981		/* an id no server asked here knows */

static int passed;

/* A notification's request as MIG lays it out: a dead-name's port name, or a
 * no-senders' make-send count, after the header and the NDR record. */
struct forged {
	mach_msg_header_t	h;
	NDR_record_t		ndr;
	natural_t		word;
};
_Static_assert(sizeof(struct forged) == 36,
	       "a dead-name or no-senders request is 36 bytes, as the notify "
	       "stub checks");

struct answer {
	mach_msg_header_t	h;
	NDR_record_t		ndr;
	kern_return_t		ret;
	mach_msg_format_0_trailer_t trailer;
	char			spare[64];	/* room for any trailer */
};

#define FORGE_SENT	0		/* answered: *ret holds its code */
#define FORGE_SILENT	1		/* no answer, the probe after it answered */
#define FORGE_STUCK	2		/* no answer to either in FORGE_STUCK_MS */
#define FORGE_FAILED	3		/* it could not be sent or read */

/* What say_answer() writes in the two longer cases, and its buffer. */
#define SAID_SILENT	"no answer to it, where the message sent after it " \
			"got one"
#define SAID_STUCK	"no answer to it or to the message after it in " \
			"%d ms"
#define SAID_LATE	" after more than %d ms"
#define SAID_MAX	160
_Static_assert(sizeof SAID_SILENT <= SAID_MAX &&
	       sizeof SAID_STUCK + 11 <= SAID_MAX &&
	       sizeof "answered -2147483648" + sizeof SAID_LATE + 11 <= SAID_MAX,
	       "a text of say_answer() would be cut");

/*
 * Every line of the test, whole: the console keeps a line whole up to 256
 * bytes (#578), and past that another task's output can land inside it,
 * where ablate.sh, reading the raw log, misses its end (#943) -- as it
 * missed [3]'s WRONG at 299 bytes.  A longer line is said, as a WRONG.
 */
static void	verdict(const char *fmt, ...)
	__attribute__((format(printf, 1, 2)));

static void
verdict(const char *fmt, ...)
{
	char	line[256];
	va_list	ap;
	int	n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= sizeof line)
		printf("notify_forge_test: a line of %d bytes, past the %u the "
		       "console keeps whole, begins \"%.48s\" -- WRONG\n", n,
		       (unsigned)(sizeof line - 1), line);
	else
		printf("%s", line);
}

static kern_return_t
send_one(mach_port_t to, mach_msg_type_name_t disp, mach_port_t reply,
	 mach_msg_id_t id, natural_t word)
{
	struct forged	m;

	memset(&m, 0, sizeof m);
	m.h.msgh_bits = MACH_MSGH_BITS(disp, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.h.msgh_size = sizeof m;
	m.h.msgh_remote_port = to;
	m.h.msgh_local_port = reply;
	m.h.msgh_id = id;
	m.ndr = NDR_record;
	m.word = word;
	return mach_msg(&m.h, MACH_SEND_MSG, sizeof m, 0, MACH_PORT_NULL,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

/*
 * Sends `to' a message with the id and word given, through a right of
 * disposition `disp' -- a send right, never a send-once -- and right after it,
 * on the same port and with the same reply port, a probe with an id no server
 * asked here knows.  Each receiver asked serves that port from one thread, so
 * it answers the two in order: an answer to the forged message, if it gives
 * one, comes before the probe's MIG_BAD_ID.  So the first answer says what the
 * receiver made of it, however loaded the boot: the forged message's own (its
 * id + 100), or the probe's, and then the forged message got none.  A wait for
 * the forged message's answer alone could not tell: on 22/11, in a loaded boot,
 * the HAL refused one more than two seconds after it was sent.  A send-once
 * notification, for a reply right destroyed unanswered, is passed over.
 *
 * #1039: and no answer to either in a slice is no answer yet, for the order
 * of the two decides, not the time: in a development boot under load the HAL
 * was in a rescan hal_bar had asked for, its one loop taking nothing else for
 * more than 20 s, and it refused the forged message once the rescan was
 * over, after the arm had said it took it for the kernel's.  The wait goes on
 * up to FORGE_STUCK_MS, much longer than a rescan, and a receiver that
 * answers neither in that is stuck; *late says how many ms went by in slices
 * with no answer.
 */
static int
forge(mach_port_t to, mach_msg_type_name_t disp, mach_msg_id_t id,
      natural_t word, kern_return_t *ret, int *late)
{
	struct answer	a;
	mach_port_t	reply = MACH_PORT_NULL;
	kern_return_t	kr;
	int		r = FORGE_FAILED;

	*late = 0;

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &reply) != KERN_SUCCESS)
		return FORGE_FAILED;
	kr = send_one(to, disp, reply, id, word);
	if (kr != MACH_MSG_SUCCESS)
		verdict("notify_forge_test: the forged message was not sent: "
		        "0x%x\n", kr);
	else {
		/* The probe may find the port gone, if the forged message was
		 * believed already and ended it: its own answer then says so. */
		(void)send_one(to, disp, reply, PROBE_ID, 0);
		for (;;) {
			memset(&a, 0, sizeof a);
			kr = mach_msg(&a.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
				      sizeof a, reply, FORGE_WAIT_MS,
				      MACH_PORT_NULL);
			if (kr == MACH_RCV_TIMED_OUT) {
				*late += FORGE_WAIT_MS;
				if (*late < FORGE_STUCK_MS)
					continue;
				r = FORGE_STUCK;
				break;
			}
			if (kr != MACH_MSG_SUCCESS)
				break;
			if (a.h.msgh_id == MACH_NOTIFY_SEND_ONCE)
				continue;
			if (a.h.msgh_id == id + 100) {
				*ret = a.ret;
				r = FORGE_SENT;
			} else if (a.h.msgh_id == PROBE_ID + 100)
				r = FORGE_SILENT;
			break;
		}
	}
	(void)mach_port_mod_refs(mach_task_self(), reply,
				 MACH_PORT_RIGHT_RECEIVE, -1);
	return r;
}

static void
say_answer(char *buf, size_t n, int r, kern_return_t ret, int late)
{
	if (r == FORGE_SILENT)
		snprintf(buf, n, "%s", SAID_SILENT);
	else if (r == FORGE_SENT && late > 0)
		snprintf(buf, n, "answered %d" SAID_LATE, (int)ret, late);
	else if (r == FORGE_SENT)
		snprintf(buf, n, "answered %d", (int)ret);
	else if (r == FORGE_STUCK)
		snprintf(buf, n, SAID_STUCK, late);	/* what it waited */
	else
		snprintf(buf, n, "the exchange failed");
}

/*
 * #1039: what a receiver that did not refuse did, by how the exchange went:
 * only an answer to the probe and none to the forged message says it took
 * the message for the kernel's.  One that answered neither in
 * FORGE_STUCK_MS is stuck, and one never asked was never asked.
 */
static const char *
took_it(int r)
{
	return r == FORGE_STUCK ? "answered neither (#1039)"
	     : r == FORGE_FAILED ? "was not asked: the exchange failed"
	     : "took it for the kernel's";
}

/* ------------------------------------------------------------------ */
/*  [1] the HAL                                                        */
/* ------------------------------------------------------------------ */

static void
arm_hal(void)
{
	mach_port_t	hal = MACH_PORT_NULL;
	kern_return_t	ret = KERN_SUCCESS;
	int		late = 0;
	char		said[SAID_MAX];
	int		r;

	if (netname_wait(name_server_port, "hal", &hal) != KERN_SUCCESS ||
	    hal == MACH_PORT_NULL) {
		verdict("notify_forge_test: [1] the HAL's name could not be "
		        "had -- WRONG\n");
		return;
	}
	r = forge(hal, MACH_MSG_TYPE_COPY_SEND, MACH_NOTIFY_DEAD_NAME,
		  FORGED_NAME, &ret, &late);
	say_answer(said, sizeof said, r, ret, late);
	if (r == FORGE_SENT && ret == MIG_BAD_ID) {
		verdict("notify_forge_test: [1] the HAL refused a message with "
		        "a dead-name notification's id from a task: %s, "
		        "MIG_BAD_ID\n", said);
		passed++;
	} else
		verdict("notify_forge_test: [1] a message with a dead-name "
		        "notification's id from a task: %s -- WRONG, the HAL "
		        "%s\n", said, took_it(r));
	(void)mach_port_deallocate(mach_task_self(), hal);
}

/* ------------------------------------------------------------------ */
/*  [2] pipe_server                                                    */
/* ------------------------------------------------------------------ */

static void
arm_pipe(void)
{
	mach_port_t		service = MACH_PORT_NULL, entry = MACH_PORT_NULL;
	mach_port_t		pipe = MACH_PORT_NULL, sem = MACH_PORT_NULL;
	mach_port_t		tok[2] = { MACH_PORT_NULL, MACH_PORT_NULL };
	mach_port_type_t	type = 0;
	flipc2_channel_t	ch = 0;
	kern_return_t		kr, ret = KERN_SUCCESS;
	int			late = 0;
	char			said[SAID_MAX];
	int			r, alive;

	if (netname_wait(name_server_port, "pipe_server", &service)
	    != KERN_SUCCESS || service == MACH_PORT_NULL) {
		verdict("notify_forge_test: [2] pipe_server's name could not "
		        "be had -- WRONG\n");
		return;
	}
	/* A pipe of this task's, as pipe() registers one (posix_pipe.c). */
	if (flipc2_channel_create_ex(PIPE_CHANNEL_SIZE, PIPE_SLOTS,
				     FLIPC2_CREATE_FLAT, &ch, &sem)
	    != FLIPC2_SUCCESS ||
	    flipc2_channel_make_entry(ch, PIPE_CHANNEL_SIZE,
				      FLIPC2_ROLE_PRODUCER, &entry)
	    != FLIPC2_SUCCESS) {
		verdict("notify_forge_test: [2] no channel for a pipe -- "
		        "WRONG\n");
		return;
	}
	kr = pipe_register(service, entry, PIPE_CHANNEL_SIZE, &pipe);
	if (kr == KERN_SUCCESS)
		kr = pipe_token(pipe, PIPE_END_READ, FORGED_NAME,
				&tok[PIPE_END_READ]);
	if (kr == KERN_SUCCESS)
		kr = pipe_token(pipe, PIPE_END_WRITE, FORGED_NAME,
				&tok[PIPE_END_WRITE]);
	if (kr != KERN_SUCCESS) {
		verdict("notify_forge_test: [2] pipe_server would not register "
		        "a pipe and its tokens: 0x%x -- WRONG\n", kr);
		return;
	}

	r = forge(tok[PIPE_END_READ], MACH_MSG_TYPE_COPY_SEND,
		  MACH_NOTIFY_NO_SENDERS, 1, &ret, &late);
	say_answer(said, sizeof said, r, ret, late);
	(void)mach_port_type(mach_task_self(), tok[PIPE_END_READ], &type);
	alive = (type & MACH_PORT_TYPE_SEND) != 0;
	if (r == FORGE_SENT && ret == MIG_BAD_ARGUMENTS && alive) {
		verdict("notify_forge_test: [2] pipe_server refused a message "
		        "with a no-senders notification's id from a task, on a "
		        "token it holds: %s, MIG_BAD_ARGUMENTS, and the token is "
		        "still a send right\n", said);
		passed++;
	} else
		verdict("notify_forge_test: [2] a message with a no-senders "
		        "notification's id from a task, on a token: %s, and the "
		        "token is %s -- WRONG, pipe_server %s\n", said,
		        alive ? "still a send right" : "dead", took_it(r));

	/* The pipe goes with its tokens' and its port's last senders. */
	(void)mach_port_deallocate(mach_task_self(), tok[PIPE_END_READ]);
	(void)mach_port_deallocate(mach_task_self(), tok[PIPE_END_WRITE]);
	(void)mach_port_deallocate(mach_task_self(), pipe);
	(void)mach_port_deallocate(mach_task_self(), service);
}

/* ------------------------------------------------------------------ */
/*  [3] and [4] a libflipc2 endpoint this task serves                  */
/* ------------------------------------------------------------------ */

static flipc2_endpoint_t	ep;
static volatile int		ep_new, ep_dead, ep_stop;

/* The endpoint's one thread, as a reactor server has it: every event is
 * counted, and a dead client's channels freed, which the pump leaves to it. */
static void *
pump(void *arg)
{
	flipc2_ep_event_t	ev;

	(void)arg;
	while (!ep_stop) {
		if (flipc2_endpoint_pump(ep, 100, &ev) != FLIPC2_SUCCESS)
			continue;
		if (ev.type == FLIPC2_EP_EVENT_NEW)
			ep_new++;
		else if (ev.type == FLIPC2_EP_EVENT_DEAD) {
			ep_dead++;
			flipc2_channel_destroy(ev.fwd_ch);
			flipc2_channel_destroy(ev.rev_ch);
		}
	}
	return NULL;
}

/*
 * Waits for *counter to reach want; whether it did, the milliseconds it took
 * in *took.  #1009: a window -- [3]'s, in which nothing may come -- is read
 * by the clock, ms of it.  A patience -- for the endpoint's pump to say a
 * thing, which it can say only when the processor comes back to it -- is a
 * number of chances, not a time: it gives up after ms / 10 waits of 10 ms,
 * as they were counted before, and the clock only says how long they took.
 * Bounded by a second of the clock, act_test's rpc_pair_start() lost its
 * thread at one processor under TCG (27/11).  A clock refused counts the
 * waits for the window too, as before.
 */
#define WAIT_WINDOW	1
#define WAIT_PATIENCE	0

static int
wait_for(volatile int *counter, int want, int ms, int window, int *took)
{
	struct timespec	t0, t;
	int		clocked, waited = 0, waits;

	clocked = getclock(TIMEOFDAY, &t0) == 0;
	for (waits = 0;; waits++) {
		if (clocked && getclock(TIMEOFDAY, &t) == 0)
			waited = (int)((t.tv_sec - t0.tv_sec) * 1000 +
				       (t.tv_nsec - t0.tv_nsec) / 1000000);
		else
			waited = waits * 10;
		if (took != NULL)
			*took = waited;
		if (*counter >= want)
			return 1;
		if (window ? waited >= ms : waits >= ms / 10)
			return *counter >= want;
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
	}
}

static void
arm_endpoint(void)
{
	flipc2_channel_t	fwd = 0, rev = 0;
	pthread_t		t;
	kern_return_t		ret = KERN_SUCCESS;
	int			late = 0;
	char			said[SAID_MAX];
	int			r, dead, took = 0;

	if (flipc2_endpoint_create("notify_forge_test", 2,
				   FLIPC2_CHANNEL_SIZE_MIN,
				   FLIPC2_RING_ENTRIES_MIN, 0, &ep)
	    != FLIPC2_SUCCESS) {
		verdict("notify_forge_test: [3] no endpoint -- WRONG\n");
		verdict("notify_forge_test: [4] no endpoint -- WRONG\n");
		return;
	}
	if (pthread_create(&t, NULL, pump, NULL) != 0) {
		verdict("notify_forge_test: [3] no thread for the endpoint -- "
		        "WRONG\n");
		verdict("notify_forge_test: [4] no thread for the endpoint -- "
		        "WRONG\n");
		return;
	}
	if (flipc2_endpoint_connect_port(flipc2_endpoint_port(ep),
					 FLIPC2_CHANNEL_SIZE_MIN,
					 FLIPC2_RING_ENTRIES_MIN, &fwd, &rev)
	    != FLIPC2_SUCCESS ||
	    !wait_for(&ep_new, 1, EVENT_WAIT_MS, WAIT_PATIENCE, NULL)) {
		verdict("notify_forge_test: [3] the client did not connect -- "
		        "WRONG\n");
		verdict("notify_forge_test: [4] the client did not connect -- "
		        "WRONG\n");
		ep_stop = 1;
		return;
	}

	/*
	 * [3] In this task the endpoint knows the client's token by the name
	 * the client made it with: a send right received for a port a task
	 * already holds a right to keeps that right's name.
	 */
	r = forge(flipc2_endpoint_port(ep), MACH_MSG_TYPE_MAKE_SEND,
		  MACH_NOTIFY_DEAD_NAME, fwd->conn_token, &ret, &late);
	say_answer(said, sizeof said, r, ret, late);
	dead = wait_for(&ep_dead, 1, EVENT_WAIT_MS / 4, WAIT_WINDOW, NULL);
	if (r == FORGE_SENT && ret == MIG_BAD_ID && !dead) {
		verdict("notify_forge_test: [3] the endpoint refused a message "
		        "with a dead-name notification's id from a task, naming "
		        "a live client's token: %s, MIG_BAD_ID, and the client is "
		        "still connected\n", said);
		passed++;
	} else
		verdict("notify_forge_test: [3] a message with a dead-name "
		        "notification's id from a task, naming a live client's "
		        "token: %s, and the endpoint %s -- WRONG, it %s\n", said,
		        dead ? "reported the client dead" :
		        "said nothing of it", took_it(r));

	/* [4] The client really goes: its token's receive right with it. */
	if (dead)
		verdict("notify_forge_test: [4] the client was given up by [3]'s "
		        "message, so its real going cannot be asked -- WRONG\n");
	else {
		(void)flipc2_endpoint_disconnect(fwd, rev);
		if (wait_for(&ep_dead, 1, EVENT_WAIT_MS, WAIT_PATIENCE, &took)) {
			verdict("notify_forge_test: [4] a client that went was "
			        "reported dead, from the kernel's dead-name "
			        "notification\n");
			passed++;
		} else
			verdict("notify_forge_test: [4] a client that went was "
			        "not reported dead within %d ms -- WRONG, the "
			        "kernel's own notification was refused\n",
			        took);
	}
	ep_stop = 1;
	(void)pthread_join(t, NULL);
	(void)flipc2_endpoint_destroy(ep);
}

/* ------------------------------------------------------------------ */
/*  [5] the protected payload's bit (#1063)                            */
/* ------------------------------------------------------------------ */

/* MIG stub, from mach_port.defs, as ext_server declares it. */
extern kern_return_t mach_port_set_protected_payload(
	mach_port_t task, mach_port_t name, unsigned payload);

#define PP_ID		1063		/* the arm's own message id */
#define PP_PAYLOAD	0x1063u		/* the paid port's payload */

struct pp_in {
	mach_msg_header_t	h;
	mach_msg_format_0_trailer_t trailer;
	char			spare[64];	/* room for any trailer */
};

/*
 * One message to `port', `extra' beside the port types in its bits, received
 * back with nobody waiting for it, so that its header is copied out on the
 * slow path: the fast one builds the bits afresh.  Returns the first code that
 * is not MACH_MSG_SUCCESS, or that.
 */
static mach_msg_return_t
pp_round(mach_port_t port, mach_msg_bits_t extra, struct pp_in *got)
{
	mach_msg_header_t	h;
	mach_msg_return_t	mr;

	memset(&h, 0, sizeof h);
	h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0) | extra;
	h.msgh_size = sizeof h;
	h.msgh_remote_port = port;
	h.msgh_local_port = MACH_PORT_NULL;
	h.msgh_id = PP_ID;
	mr = mach_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof h, 0,
		      MACH_PORT_NULL, 1000, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS)
		return mr;
	memset(got, 0, sizeof *got);
	return mach_msg(&got->h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			sizeof *got, port, 1000, MACH_PORT_NULL);
}

/*
 * MACH_MSGH_BITS_PROTECTED_PAYLOAD says that the receiver's local port field
 * holds the port's payload, not its name, and only the kernel knows which.
 * A message this task sends with the bit to a port with no payload must
 * arrive without it, the port's name in the field; one sent without it to a
 * port with a payload must arrive with it and the payload.
 */
static void
arm_payload_bit(void)
{
	mach_port_t		plain = MACH_PORT_NULL, paid = MACH_PORT_NULL;
	struct pp_in		a, b;
	mach_msg_return_t	ma = KERN_FAILURE, mb = KERN_FAILURE;
	kern_return_t		kr;

	memset(&a, 0, sizeof a);
	memset(&b, 0, sizeof b);
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&plain);
	if (kr == KERN_SUCCESS)
		kr = mach_port_allocate(mach_task_self(),
					MACH_PORT_RIGHT_RECEIVE, &paid);
	if (kr == KERN_SUCCESS)
		kr = mach_port_set_protected_payload(mach_task_self(), paid,
						     PP_PAYLOAD);
	if (kr != KERN_SUCCESS)
		verdict("notify_forge_test: [5] no ports to ask: %d -- WRONG\n",
			kr);
	else {
		ma = pp_round(plain, MACH_MSGH_BITS_PROTECTED_PAYLOAD, &a);
		mb = pp_round(paid, 0, &b);
		if (ma == MACH_MSG_SUCCESS && mb == MACH_MSG_SUCCESS &&
		    (a.h.msgh_bits & MACH_MSGH_BITS_PROTECTED_PAYLOAD) == 0 &&
		    a.h.msgh_local_port == plain &&
		    (b.h.msgh_bits & MACH_MSGH_BITS_PROTECTED_PAYLOAD) != 0 &&
		    b.h.msgh_local_port == (mach_port_t)PP_PAYLOAD) {
			passed++;
			verdict("notify_forge_test: [5] the payload's bit a task "
				"sent to a port with no payload arrived cleared, "
				"beside the port's name; the kernel set it with "
				"payload 0x%x (#1063)\n", PP_PAYLOAD);
		} else
			verdict("notify_forge_test: [5] the payload's bit sent to "
				"a port with no payload: %d, bits 0x%x, local 0x%x; "
				"a paid port: %d, bits 0x%x, local 0x%x (#1063) -- "
				"WRONG\n", ma, a.h.msgh_bits, a.h.msgh_local_port,
				mb, b.h.msgh_bits, b.h.msgh_local_port);
	}
	if (MACH_PORT_VALID(plain))
		(void)mach_port_mod_refs(mach_task_self(), plain,
					 MACH_PORT_RIGHT_RECEIVE, -1);
	if (MACH_PORT_VALID(paid))
		(void)mach_port_mod_refs(mach_task_self(), paid,
					 MACH_PORT_RIGHT_RECEIVE, -1);
}

/* ------------------------------------------------------------------ */
/*  [6] the payload on a send-once delivery (#1089)                    */
/* ------------------------------------------------------------------ */

#define PP6_PAYLOAD	0x1089u		/* the waiting port's payload */
#define PP6_REPLY	10891		/* the server answers */
#define PP6_NOTIFY	10892		/* it drops the port's send right, then answers */
#define PP6_STOP	10893		/* it ends */
#define PP6_COMPLEX	10894		/* it answers with a port in the reply */

/* A complex reply: one send right, to the server's own port. */
struct pp6_complex {
	mach_msg_header_t		h;
	mach_msg_body_t			body;
	mach_msg_port_descriptor_t	port;
};

static mach_port_t	pp6_srv, pp6_paid;
static volatile int	pp6_waiting;	/* the server is about to wait */

/*
 * The other end, a thread of this task: it takes a request on pp6_srv and
 * answers it through the send-once right the request carried.  For
 * PP6_NOTIFY it first drops this task's send right to pp6_paid, the last one,
 * so that the kernel sends the no-senders notification asked for on it.
 */
static void *
pp6_server(void *arg)
{
	struct pp_in		in;
	struct pp6_complex	r;

	(void)arg;
	for (;;) {
		memset(&in, 0, sizeof in);
		pp6_waiting = 1;
		if (mach_msg(&in.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof in,
			     pp6_srv, 30000, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
			return NULL;
		pp6_waiting = 0;
		if (in.h.msgh_id == PP6_STOP)
			return NULL;
		if (in.h.msgh_id == PP6_NOTIFY)
			(void)mach_port_mod_refs(mach_task_self(), pp6_paid,
						 MACH_PORT_RIGHT_SEND, -1);
		memset(&r, 0, sizeof r);
		r.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
		r.h.msgh_size = sizeof r.h;
		r.h.msgh_remote_port = in.h.msgh_remote_port;
		r.h.msgh_id = in.h.msgh_id + 100;
		if (in.h.msgh_id == PP6_COMPLEX) {
			r.h.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
			r.h.msgh_size = sizeof r;
			r.body.msgh_descriptor_count = 1;
			r.port.name = pp6_srv;
			r.port.disposition = MACH_MSG_TYPE_MAKE_SEND;
			r.port.type = MACH_MSG_PORT_DESCRIPTOR;
		}
		(void)mach_msg(&r.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
			       r.h.msgh_size, 0, MACH_PORT_NULL, 1000,
			       MACH_PORT_NULL);
	}
}

/*
 * `id' sent to the server, and pp6_paid received in the same trap, with no
 * timeout: a timeout takes a trap off the hot path (mach_msg.c:1431), and
 * this one must stay on it, so that what comes is copied out by
 * fast_copyout.  The server is waiting first, or the hand-off is not made.
 */
static mach_msg_return_t
pp6_ask_waiting(mach_msg_id_t id, struct pp_in *got)
{
	int	i;

	for (i = 0; i < 100 && !pp6_waiting; i++)
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
	(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
	memset(got, 0, sizeof *got);
	got->h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					  MACH_MSG_TYPE_MAKE_SEND_ONCE);
	got->h.msgh_size = sizeof got->h;
	got->h.msgh_remote_port = pp6_srv;
	got->h.msgh_local_port = pp6_paid;
	got->h.msgh_id = id;
	return mach_msg(&got->h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof got->h,
			sizeof *got, pp6_paid, MACH_MSG_TIMEOUT_NONE,
			MACH_PORT_NULL);
}

/* What waits on pp6_paid, by a plain receive: the slow path's copyout. */
static mach_msg_return_t
pp6_take(struct pp_in *got)
{
	memset(got, 0, sizeof *got);
	return mach_msg(&got->h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof *got,
			pp6_paid, 2000, MACH_PORT_NULL);
}

/* A send right to pp6_paid, and a no-senders notification asked for on it. */
static kern_return_t
pp6_arm_no_senders(void)
{
	mach_port_t	prev = MACH_PORT_NULL;
	kern_return_t	kr;

	kr = mach_port_insert_right(mach_task_self(), pp6_paid, pp6_paid,
				    MACH_MSG_TYPE_MAKE_SEND);
	if (kr == KERN_SUCCESS)
		kr = mach_port_request_notification(mach_task_self(), pp6_paid,
						    MACH_NOTIFY_NO_SENDERS, 1,
						    pp6_paid,
						    MACH_MSG_TYPE_MAKE_SEND_ONCE,
						    &prev);
	if (kr == KERN_SUCCESS && MACH_PORT_VALID(prev))
		(void)mach_port_deallocate(mach_task_self(), prev);
	return kr;
}

static int
pp6_paid_says(const struct pp_in *m, mach_msg_return_t mr, mach_msg_id_t id)
{
	return mr == MACH_MSG_SUCCESS && m->h.msgh_id == id &&
	       (m->h.msgh_bits & MACH_MSGH_BITS_PROTECTED_PAYLOAD) != 0 &&
	       m->h.msgh_local_port == (mach_port_t)PP6_PAYLOAD;
}

/*
 * A send-once message -- a reply, a reply with a port in it, a kernel
 * notification -- to a port with a payload must arrive with the payload and
 * its bit, as every message to such a port: received by a thread waiting in
 * its reply-and-receive trap, which fast_copyout copies out, and by a plain
 * receive, which the slow path does.  fast_copyout's two send-once cases, the
 * simple one and the complex one, gave the port's name (#1089).
 */
static void
arm_payload_send_once(void)
{
	pthread_t		t;
	struct pp_in		hr, hc, hn, sr, sn;
	mach_msg_header_t	stop;
	mach_msg_return_t	m1 = KERN_FAILURE, m2 = KERN_FAILURE;
	mach_msg_return_t	m3 = KERN_FAILURE, m4 = KERN_FAILURE;
	mach_msg_return_t	m5 = KERN_FAILURE;
	mach_port_t		given;
	kern_return_t		kr;
	int			ok;

	memset(&hc, 0, sizeof hc);
	memset(&hr, 0, sizeof hr);
	memset(&hn, 0, sizeof hn);
	memset(&sr, 0, sizeof sr);
	memset(&sn, 0, sizeof sn);
	pp6_srv = pp6_paid = MACH_PORT_NULL;
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&pp6_srv);
	if (kr == KERN_SUCCESS)
		kr = mach_port_insert_right(mach_task_self(), pp6_srv, pp6_srv,
					    MACH_MSG_TYPE_MAKE_SEND);
	if (kr == KERN_SUCCESS)
		kr = mach_port_allocate(mach_task_self(),
					MACH_PORT_RIGHT_RECEIVE, &pp6_paid);
	if (kr == KERN_SUCCESS)
		kr = mach_port_set_protected_payload(mach_task_self(), pp6_paid,
						     PP6_PAYLOAD);
	if (kr != KERN_SUCCESS || pthread_create(&t, NULL, pp6_server, NULL)) {
		verdict("notify_forge_test: [6] no ports or no server thread to "
			"ask with: %d (#1089) -- WRONG\n", kr);
	} else {
		/* A reply, the receiver waiting. */
		m1 = pp6_ask_waiting(PP6_REPLY, &hr);

		/* A complex one, the hot path's other send-once case. */
		m5 = pp6_ask_waiting(PP6_COMPLEX, &hc);
		given = ((struct pp6_complex *)&hc)->port.name;
		if (m5 == MACH_MSG_SUCCESS && MACH_PORT_VALID(given))
			(void)mach_port_deallocate(mach_task_self(), given);

		/* A notification, the receiver waiting; its reply, taken. */
		if (pp6_arm_no_senders() == KERN_SUCCESS) {
			m2 = pp6_ask_waiting(PP6_NOTIFY, &hn);
			m3 = pp6_take(&sr);
		}

		/* A notification sent with nobody waiting, taken. */
		if (pp6_arm_no_senders() == KERN_SUCCESS &&
		    mach_port_mod_refs(mach_task_self(), pp6_paid,
				       MACH_PORT_RIGHT_SEND, -1) == KERN_SUCCESS)
			m4 = pp6_take(&sn);

		memset(&stop, 0, sizeof stop);
		stop.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		stop.msgh_size = sizeof stop;
		stop.msgh_remote_port = pp6_srv;
		stop.msgh_id = PP6_STOP;
		(void)mach_msg(&stop, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof stop,
			       0, MACH_PORT_NULL, 1000, MACH_PORT_NULL);
		(void)pthread_join(t, NULL);

		ok = pp6_paid_says(&hr, m1, PP6_REPLY + 100) &&
		     pp6_paid_says(&hc, m5, PP6_COMPLEX + 100) &&
		     (hc.h.msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0 &&
		     pp6_paid_says(&hn, m2, MACH_NOTIFY_NO_SENDERS) &&
		     pp6_paid_says(&sr, m3, PP6_NOTIFY + 100) &&
		     pp6_paid_says(&sn, m4, MACH_NOTIFY_NO_SENDERS);
		if (ok)
			passed++;
		verdict("notify_forge_test: [6] payload 0x%x, waiting in the "
			"reply-and-receive trap: a reply came with bits 0x%x, local "
			"0x%x; a complex reply with 0x%x, 0x%x; a no-senders "
			"notification with 0x%x, 0x%x (#1089)%s\n", PP6_PAYLOAD,
			hr.h.msgh_bits, hr.h.msgh_local_port, hc.h.msgh_bits,
			hc.h.msgh_local_port, hn.h.msgh_bits, hn.h.msgh_local_port,
			ok ? "" : " -- WRONG");
		verdict("notify_forge_test: [6] by a plain receive: a reply with "
			"0x%x, 0x%x; a no-senders notification with 0x%x, 0x%x "
			"(#1089)%s\n", sr.h.msgh_bits, sr.h.msgh_local_port,
			sn.h.msgh_bits, sn.h.msgh_local_port,
			ok ? "" : " -- WRONG");
		if (!ok)
			verdict("notify_forge_test: [6] the receives answered %d, "
				"%d, %d, %d, %d (#1089) -- WRONG\n", m1, m5, m2, m3,
				m4);
	}
	if (MACH_PORT_VALID(pp6_srv))
		(void)mach_port_mod_refs(mach_task_self(), pp6_srv,
					 MACH_PORT_RIGHT_RECEIVE, -1);
	if (MACH_PORT_VALID(pp6_srv))
		(void)mach_port_deallocate(mach_task_self(), pp6_srv);
	if (MACH_PORT_VALID(pp6_paid))
		(void)mach_port_mod_refs(mach_task_self(), pp6_paid,
					 MACH_PORT_RIGHT_RECEIVE, -1);
}

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;

	verdict("notify_forge_test: started\n");
	arm_hal();
	arm_pipe();
	arm_endpoint();
	arm_payload_bit();
	arm_payload_send_once();
	verdict("notify_forge_test: %d of %d arms passed%s\n", passed, ARMS,
	        passed == ARMS ? "" : " -- WRONG");
	return 0;
}
