/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What a task that dies leaves behind, and whether anybody gets it back (#513).
 *
 * ── The defect ────────────────────────────────────────────────────────
 *
 * device_master recorded a driver's DMA regions and its device claims, and
 * released neither when the driver task died.  The comment beside the claim
 * table said so and called it "the safe direction".  It was not:
 *
 *	the claim's task_t is stored WITHOUT a reference, and is never
 *	dereferenced -- only compared -- so a recycled zone block makes a
 *	later, unrelated task compare EQUAL and inherit the device;
 *
 *	a region holds a task reference, so the task struct could never be
 *	freed at all, and its wired pages never came back.
 *
 * 🔑 Neither is a use-after-free.  Nothing invalid is ever accessed, which is
 * why both sat behind a comment asserting the arrangement was safe.
 *
 * ── Why this program is run TWICE ─────────────────────────────────────
 *
 * 🔴 A RECLAIM CANNOT BE SHOWN BY AN ABSENCE.  "The dead task's regions are
 * gone" and "the dead task never had any" are the same observation, so the
 * only evidence that discriminates is somebody else being GIVEN what it held.
 * That needs two tasks: one that dies holding the table, and one that comes
 * afterwards and finds room.
 *
 * The same binary is both, chosen by argv[1]:
 *
 *	holder  take the region table AND a device, say so, and die still
 *	        holding both, and inside another claim of the device (#1210)
 *	check   wait for them to come back, take them, and report
 *
 * 🔑 It is ONE binary because the two roles must fill the table by exactly
 * the same code.  A checker that allocated differently from the holder would be
 * comparing two measurements instead of taking one twice.
 *
 * ── The synchronisation, which is the hard part ───────────────────────
 *
 * 🔴 THE ORDER TASKS ARE CREATED IS NOT THE ORDER THEY RUN.  bootstrap creates
 * and resumes each entry in turn, but the first instruction of entry N can
 * follow the first instruction of entry N+1 -- see the note on SERVER_SERIALIZE_F
 * in servers/bootstrap/bootstrap.c, where netname_test lost exactly that race
 * in five boots out of five.  A checker that simply ran second could therefore
 * take the table BEFORE the holder and invert the whole experiment.
 *
 * So the two are joined at both ends:
 *
 *  1. each registers a port under a NAME and waits for the other's, so neither
 *     can run past a partner that does not exist yet.  🔥 A one-sided wait was
 *     tried and caught failing: the name server drops a registration when its
 *     port dies, so a checker that looked AFTER the holder was gone found
 *     nothing and measured nothing -- `no holder ever came and went'.  The
 *     holder therefore does not begin taking anything until the checker holds a
 *     right on it, which is what makes the death observable at all.
 *
 *  2. the checker then waits for that port to become a DEAD NAME, which is the
 *     holder's death said by the kernel rather than guessed at -- and, because
 *     device_master_task_terminating() runs above ipc_task_terminate(), a dead
 *     name is delivered only after the reclaim has already happened.
 *
 * ⚠️ The right the checker holds is what survives the name server dropping the
 * entry: a dead name is dead in THIS task's space, and no server has to agree.
 *
 * 🔥 THE `-w' FLAG WAS TRIED FIRST AND HAD TO GO.  It works -- bootstrap holds
 * the checker back until the holder says it is done -- and it makes this pair
 * able to stop the whole boot.  A run was caught where pthread_test hung in its
 * thread-pool arm (#522): the holder was waiting on an RPC to a HAL that was
 * waiting for a processor, bootstrap was waiting on the holder, and
 * block_device_server was never started at all.
 *
 * ⚠️ #522 is not this program's defect, and turning it from one program's hang
 * into a dead boot IS.  An intermittent red that takes the whole suite with it
 * is how a suite stops being read.  Waiting on a name keeps every consequence
 * inside this pair.
 *
 * ⚠️ The wait is BOUNDED.  On a kernel with no reclaim the room never comes,
 * and a test that waited for ever would report a hang instead of a failure.
 *
 * ── Reading the result ────────────────────────────────────────────────
 *
 * With the hook in place the checker takes the whole table.  With it removed
 * the checker takes NOTHING -- the holder still holds all sixteen slots -- so
 * arm [1] is not a threshold that has to be argued about: the two hypotheses
 * predict the full table and zero.
 *
 * ⚠️ Which also means a failure here is loud downstream: on a kernel without
 * the reclaim, block_device_server gets no DMA buffer either and the disk does
 * not come up.  That is deliberate.  A mechanism this one is measuring, that
 * everything else quietly works around, is one nobody would notice losing.
 */

#include <stdio.h>
#include <string.h>
#include <pthread.h>		/* #610: who asks while a claim ends */
#include <mach.h>
#include <mach/bootstrap.h>
#include <mach/mach_traps.h>		/* mach_thread_self */
#include <mach/thread_switch.h>
#include <sys/timers.h>			/* #1009: getclock(), the waits' ms */
#include <sa_mach.h>			/* printf_init -- the header, not an
					 * extern beside the call: see the note
					 * in <device/device_master.h> */
#include <device/device_types.h>	/* DEVICE_DMA_NO_BDF */
#include <device/test_bdf.h>		/* the device the tests may take (#533) */
#include <mach_init.h>			/* name_server_port */
#include <mach/cap_types.h>
#include <libcap.h>			/* cap_request */
#include <hal_device.h>			/* struct hal_device_info, HAL_DEV_* */
#include "device_master.h"		/* the user half of device_master.defs */
#include "hal.h"			/* the user half of hal.defs */
#include <servers/netname.h>
#include <servers/netname_wait.h>	/* #1110: netname_wait() */
#include <mach/notify.h>		/* #1110: the dead-name notification */

/*
 * ⚠️ A CEILING AND NOT THE KERNEL'S NUMBER.  DEVICE_MAX_DMA_REGIONS is private
 * to device_master.c and this program must not learn it: the arms below are
 * written about how many slots came BACK compared with how many were taken,
 * and a test that hardcoded sixteen would start failing for the wrong reason
 * the day the table is resized.  This only bounds the arrays here.
 */
#define MAX_TRIES	64

#define REGION_BYTES	4096

/*
 * How long the checker waits for the holder's slots, and for a name or a
 * death: RECLAIM_MS / RECLAIM_WAIT_MS waits, 500 of 10 ms (#1009).  Each is
 * a patience -- for another task to give back, to name itself, to die --
 * and a patience is a number of chances given it, not a time: a wait ends
 * at a tick, and the waiter looks again only when the processor comes back
 * to it.  Since 963ca2cc a timed wait lasts a tick more, so the 500 waits
 * last 10 s, and "waited %u ms" said half of them: the lines say the clock's
 * milliseconds.  Bounded by a second of the clock, act_test's
 * rpc_pair_start() lost its thread at one processor under TCG (27/11).
 */
#define RECLAIM_MS	5000
#define RECLAIM_WAIT_MS	10

struct reclaim_wait {
	struct timespec	t0;
	int		clocked;
	unsigned	waits;
};

static void
reclaim_wait_start(struct reclaim_wait *w)
{
	w->clocked = getclock(TIMEOFDAY, &w->t0) == 0;
	w->waits = 0;
}

static unsigned
reclaim_wait_ms(struct reclaim_wait *w)
{
	struct timespec	t;

	if (w->clocked && getclock(TIMEOFDAY, &t) == 0)
		return (unsigned)((t.tv_sec - w->t0.tv_sec) * 1000 +
				  (t.tv_nsec - w->t0.tv_nsec) / 1000000);
	return w->waits * RECLAIM_WAIT_MS;
}

static int
reclaim_wait_over(struct reclaim_wait *w)
{
	return w->waits >= RECLAIM_MS / RECLAIM_WAIT_MS;
}

static void
reclaim_wait_pause(struct reclaim_wait *w)
{
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
			     RECLAIM_WAIT_MS);
	w->waits++;
}


/*
 * ── The device this program takes and abandons (#513) ────────────────
 *
 * 🔴 THE HOST BRIDGE, and that is a safety decision rather than a convenience.
 * What is being measured is a claim SURVIVING its owner's death, so the program
 * has to walk away from a device it holds.  Pick the disk controller and a
 * release that did not work takes the boot disk with it -- and a test that
 * breaks the mature suite when it fails is a test nobody keeps reading.
 *
 * 🔑 0:0.0 is on every board either target runs on, because that is where a
 * host bridge goes.  Its class is what the manifest names; the kernel reads the
 * same value out of the device's own configuration space and requires the two
 * to agree, so naming the wrong one here fails loudly rather than claiming
 * something else.
 *
 * 🔴 THIS USED TO SAY "AND NO DRIVER WILL EVER WANT IT" AND STOP THERE (#533).
 * True, and not the question: block_device_server used the same device as the
 * control half of an arm about a device NOBODY claims -- reasoning its way to
 * 0:0.0 from the same two facts, months apart, with neither file mentioning
 * the other.  This program claiming it is exactly what neither sentence
 * considered, and at -smp 4 the overlap failed three boots in twenty.
 *
 * The address now comes from <device/test_bdf.h>, which says what it is
 * reserved for, so the next programme that needs a device nobody wants finds
 * the answer instead of deriving it a third time.
 */
#define BRIDGE_BDF	UROS_TEST_CLAIM_BDF
#define BRIDGE_CLASS	UROS_TEST_CLAIM_CLASS

/* Matches base class 6 -- bridges -- which is what the HAL notifies us about. */
#define BRIDGE_MASK	0xFF000000u
#define BRIDGE_MATCH	0x06000000u

/* Waiting for hal to check in: 100 x 100 ms, as block_device_server does. */
#define HAL_WAIT_TRIES	100
#define HAL_WAIT_MS	100

/*
 * The name the holder puts up when it has taken everything, and that the
 * checker waits for -- first to appear, then to die with its task.
 */
#define HOLDER_NAME	"dma_reclaim_holder"
#define CHECKER_NAME	"dma_reclaim_checker"

static mach_port_t	hal_port;
static mach_port_t	driver_port;

/*
 * ⚠️ A PORT OF ITS OWN for the handshake, and not the one the HAL knows about.
 * The device half can fail -- no HAL, no capability -- and the buffer arms must
 * still be measurable, so what the checker waits on cannot be a port that only
 * exists when the HAL answered.
 */
static mach_port_t	holder_port;

static mach_port_t	device_port;

static int		n_pass;
static int		n_fail;

static void
arm(int n, const char *what, int ok)
{
	printf("dma_reclaim: [%d] %-56s %s\n", n, what, ok ? "PASS" : "FAIL");
	if (ok)
		n_pass++;
	else
		n_fail++;
}

/*
 * 🔴 END THE TASK, RATHER THAN RETURNING FROM main().
 *
 * ⚠️ This is how the defect in libpthreads was found, and the reason survives
 * it.  With `return' here neither role's task ever terminated: crt0 calls
 * _threadlib_exit_routine() before exit(), that is pthread_exit(), and a
 * JOINABLE thread waited there on its own death futex for a joiner that the
 * main thread of a program nobody joins does not have.  The kernel hook this
 * program exists to exercise was never reached and the sixteen regions were
 * still held at the end of the boot.
 *
 * pthread_exit() ends the process when it is the last thread now, so `return'
 * would work.  This stays because it is the right dependency for THIS test:
 * what is being measured is what the KERNEL does when a task dies, and routing
 * that through the thread library's opinion of how a C program ends would put
 * libpthreads inside the experiment -- and this program is the only thing that
 * would notice if it broke again.
 */
static void
die(void)
{
	_exit(0);
}

/*
 * ── The number the checker cannot measure for itself (#530) ───────────
 *
 * 🔴 THE HOLDER'S COUNT WAS PRINTED AND NEVER SENT.  The comment beside
 * fill_table() in the holder said it reported what it took "so the checker's
 * number can be read against a real one" -- and the reading was left to
 * whoever happened to look at the log.  Nobody did, for months: at `-smp 4'
 * the checker was getting thirteen of sixteen and reporting five arms out of
 * five.
 *
 * 🔑 The channel already existed.  The two halves find each other by name to
 * synchronise -- the holder waits for the checker to appear before it takes
 * anything -- so the send right is already in the holder's hands and the
 * receive right already in the checker's.  What was missing was putting the
 * number on it.
 *
 * ⚠️ It has to come from the holder rather than from a constant here.  The
 * table's size is private to device_master.c and this program must not learn
 * it: an arm written against a hardcoded sixteen would start failing for the
 * wrong reason the day the table is resized.  What is compared is what came
 * back against what was taken, which is a fact about this boot.
 *
 * And whether it held the bridge, as the HAL recorded it: a device that nobody
 * ever bound is unclaimed too, and [4] and [5] passed over a holder that had
 * died without it (#1124).
 */
struct reclaim_msg {
	mach_msg_header_t	head;
	NDR_record_t		ndr;
	natural_t		held;
	natural_t		bound;
};

/*
 * Room for the trailer the kernel appends on the receiving side -- and for
 * the larger offer of arm [6] (#599), which comes down the same port and is
 * received here if it arrives late, to be skipped by its id.
 */
struct reclaim_rcv {
	struct reclaim_msg	msg;
	char			room[32];
	mach_msg_trailer_t	trailer;
};

#define RECLAIM_MSG_ID	530

static void
tell_the_checker(mach_port_t peer, unsigned n, int bound)
{
	struct reclaim_msg m;

	memset(&m, 0, sizeof(m));
	m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.head.msgh_size = sizeof(m);
	m.head.msgh_remote_port = peer;
	m.head.msgh_local_port = MACH_PORT_NULL;
	m.head.msgh_id = RECLAIM_MSG_ID;
	m.ndr = NDR_record;
	m.held = (natural_t) n;
	m.bound = (natural_t) bound;

	/*
	 * ⚠️ Reported and not fatal.  This program's job here is to die holding
	 * the table; a checker that never hears the number says so itself and
	 * fails its own arm, which is a better failure than a fixture that
	 * stops before it can die.
	 */
	if (mach_msg(&m.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(m), 0,
		     MACH_PORT_NULL, 1000, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
		printf("dma_reclaim: could not tell the checker how many were "
		       "taken\n");
}

/* Answers zero if the number never arrived, and the arms then say so. */
static int
hear_from_the_holder(mach_port_t mine, unsigned *held, int *bound)
{
	struct reclaim_rcv r;

	if (mine == MACH_PORT_NULL)
		return 0;

	/*
	 * #599: the offer below comes down the same port first, and a late
	 * one would otherwise be read here as a table count of garbage.
	 */
	do {
		memset(&r, 0, sizeof(r));
		if (mach_msg(&r.msg.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			     sizeof(r), mine, 5000, MACH_PORT_NULL)
		    != MACH_MSG_SUCCESS)
			return 0;
	} while (r.msg.head.msgh_id != RECLAIM_MSG_ID);

	*bound = r.msg.bound != 0;
	if (r.msg.held == 0)
		return 0;

	*held = (unsigned) r.msg.held;
	return 1;
}

/*
 * ── [6] Another task's buffer is not this task's to free (#599) ─────────
 *
 * device_dma_free checked no owner: any holder of the master port freed any
 * region it named.  That takes two tasks to show, and these two are already
 * joined: the holder, before it takes the table, offers the checker one of
 * its own regions by address and waits for an answer; the checker frees it
 * and must be told KERN_NO_ACCESS; the holder then frees it itself, as its
 * owner, and carries on exactly as before.
 */
#define VICTIM_MSG_ID	531
#define VICTIM_ACK_ID	532

struct victim_msg {
	mach_msg_header_t	head;
	NDR_record_t		ndr;
	vm_address_t		kva;
	natural_t		kr;	/* in the ack: what the free answered */
	uint64_t		cap_id;	/* [8]: a capability of the holder's */
};

struct victim_rcv {
	struct victim_msg	msg;
	mach_msg_trailer_t	trailer;
};

static kern_return_t	victim_kr = KERN_SUCCESS;
static int		victim_ran;
static kern_return_t	revoke_kr = KERN_SUCCESS;	/* [8] */
static int		revoke_ran;

/*
 * #599 [6] and [8] are asked on the way through the rendezvous and judged
 * here: at the end, and on either early way out, which counted them failed
 * without saying how they had answered (#1106's review).
 */
static void
judge_six_and_eight(void)
{
	if (victim_ran) {
		printf("dma_reclaim: [6] freeing the holder's region from here "
		       "answered %d\n", (int)victim_kr);
		arm(6, "another task's buffer is not this task's to free",
		    victim_kr == KERN_NO_ACCESS);
	} else {
		printf("dma_reclaim: [6] another task's buffer — WRONG, it "
		       "did not run: no offer reached this task\n");
		n_fail++;
	}

	if (revoke_ran) {
		printf("dma_reclaim: [8] revoking the holder's capability from "
		       "here answered %d\n", (int)revoke_kr);
		arm(8, "another task's capability is not this task's to revoke",
		    revoke_kr == CAP_ERR_UNAUTHORIZED);
	} else {
		printf("dma_reclaim: [8] another task's capability — WRONG, "
		       "it did not run: no offer reached this task\n");
		n_fail++;
	}
}

static void
victim_send(mach_port_t to, mach_msg_id_t id, vm_address_t kva,
	    kern_return_t kr, uint64_t cap_id)
{
	struct victim_msg m;

	memset(&m, 0, sizeof(m));
	m.cap_id = cap_id;
	m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.head.msgh_size = sizeof(m);
	m.head.msgh_remote_port = to;
	m.head.msgh_id = id;
	m.ndr = NDR_record;
	m.kva = kva;
	m.kr = (natural_t)kr;
	(void) mach_msg(&m.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(m),
			0, MACH_PORT_NULL, 1000, MACH_PORT_NULL);
}

static int
victim_receive(mach_port_t on, mach_msg_id_t id, struct victim_rcv *r)
{
	memset(r, 0, sizeof(*r));
	return mach_msg(&r->msg.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			sizeof(*r), on, 5000, MACH_PORT_NULL)
		== MACH_MSG_SUCCESS && r->msg.head.msgh_id == id;
}

/* Take one slot.  Answers zero and leaves nothing behind on a refusal. */
static int
take_one(vm_address_t *kva, uint64_t *id)
{
	vm_address_t	v = 0, dma = 0;
	uint64_t	rid = 0;

	if (device_dma_alloc(device_port, DEVICE_DMA_NO_BDF, REGION_BYTES,
			     &v, &dma, &rid) != KERN_SUCCESS)
		return 0;

	*kva = v;
	*id = rid;
	return 1;
}

/*
 * Take slots until the kernel refuses.
 *
 * ⚠️ The refusal is the stop condition and not an error: the table is finite by
 * design, and running into its end is the only way to know it was full.
 */
static unsigned
fill_table(vm_address_t *kva, uint64_t *id, unsigned max)
{
	unsigned n = 0;

	while (n < max && take_one(&kva[n], &id[n]))
		n++;

	return n;
}

static void
free_table(const vm_address_t *kva, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++)
		(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF,
				       kva[i], REGION_BYTES);
}

/*
 * Wait for the holder's slots to come back: 1 when they did, with *ms the
 * milliseconds it took by the clock; 0 when they had not in its waits.
 *
 * 🔑 The slot taken to find out is given straight back, so the count the
 * checker reports afterwards is the whole table and not the whole table minus
 * the one this probe was holding.
 */
static int
wait_for_room(unsigned *ms)
{
	struct reclaim_wait w;

	for (reclaim_wait_start(&w); ; reclaim_wait_pause(&w)) {
		vm_address_t	kva = 0;
		uint64_t	id = 0;

		*ms = reclaim_wait_ms(&w);
		if (take_one(&kva, &id)) {
			(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF,
					       kva, REGION_BYTES);
			return 1;
		}
		if (reclaim_wait_over(&w))
			return 0;
	}
}


/*
 * ── Becoming a driver for long enough to die as one (#513) ───────────
 *
 * 🔑 THE HAL RELEASES A DEVICE WHEN THE PORT THAT BOUND IT DIES, so a witness
 * for that has to be a task that registers, binds, and goes.  block_device_server
 * binds two controllers on every boot and never dies, which is why the release
 * path had no arm before this.
 *
 * ⚠️ Bounded, like block_device_server's own wait: hal is STARTED before this
 * program but starting is not registering, and a lookup that loses that race
 * must report rather than spin (#460).
 */
static int
become_a_driver(void)
{
	kern_return_t	kr;
	int		tries;

	/*
	 * 🔴 EVERY STEP SAYS IT IS ABOUT TO HAPPEN, and that is not decoration.
	 * This program's line carries `-w', so bootstrap does not go on until it
	 * says it is done -- which means any call here that does not return stops
	 * the whole boot.  Three of them are RPCs to other servers, and a MIG RPC
	 * has no timeout.
	 *
	 * ⚠️ A boot was caught stopping exactly here, with the header printed and
	 * nothing after it, and the log could not say which call it was in.  A
	 * fixture whose failure is fatal has to narrate.
	 */
	printf("dma_reclaim: looking the HAL up\n");

	for (tries = 0; ; tries++) {
		kr = netname_look_up(name_server_port, "", "hal", &hal_port);
		if (kr == NETNAME_SUCCESS)
			break;
		if (tries >= HAL_WAIT_TRIES) {
			printf("dma_reclaim: the HAL never checked in\n");
			return 0;
		}
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				     HAL_WAIT_MS);
	}

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &driver_port) != KERN_SUCCESS)
		return 0;

	if (mach_port_insert_right(mach_task_self(), driver_port, driver_port,
				   MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS)
		return 0;

	printf("dma_reclaim: registering with the HAL\n");

	kr = hal_register_driver(hal_port, BRIDGE_MASK, BRIDGE_MATCH,
				 driver_port);
	if (kr != KERN_SUCCESS) {
		printf("dma_reclaim: hal_register_driver failed (kr=%d)\n",
		       (int)kr);
		return 0;
	}

	return 1;
}

/*
 * Take the host bridge from the kernel, the way a driver does: a capability for
 * the CLASS out of this program's manifest, and a claim on the instance.
 */
static uint64_t	bridge_claim_cap;	/* #599 [7]: the claim's capability */

static int
claim_the_bridge(void)
{
	struct uros_cap	tok;
	kern_return_t	kr;

	memset(&tok, 0, sizeof(tok));

	printf("dma_reclaim: asking cap_server for class 0x%06lx\n",
	       (unsigned long)BRIDGE_CLASS);

	kr = cap_request(RESOURCE_PCI_DEVICE, BRIDGE_CLASS,
			 CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP
			 | CAP_OP_PCI_IRQ | CAP_OP_PCI_UNCONFINED, 0, &tok);
	if (kr != KERN_SUCCESS) {
		printf("dma_reclaim: WRONG — cap_server would not issue a "
		       "capability for class 0x%06lx (kr=%d)\n",
		       (unsigned long)BRIDGE_CLASS, (int)kr);
		return 0;
	}

	printf("dma_reclaim: claiming 0:0.0 from the kernel\n");

	kr = device_claim(device_port, BRIDGE_BDF, (char *)&tok, sizeof(tok));
	if (kr != KERN_SUCCESS) {
		printf("dma_reclaim: WRONG — the kernel refused the claim on "
		       "0:0.0 (kr=%d)\n", (int)kr);
		return 0;
	}

	bridge_claim_cap = tok.cap_id;
	return 1;
}

/*
 * ── [23] to [25]: what the HAL records of a driver's word (#513, #533) ──
 *
 * block_device_server asked these of itself, at each boot of this target, until
 * it left it (#968).  This task is a registered driver, so whatever the HAL can
 * check about the REPORTER passes, and what is left to refuse a report is the
 * kernel's answer about the DEVICE.
 *
 * [23] is asked before the claim, of a device that nobody holds.  The refusal is
 * confirmed by a reading, for a call that failed for some other reason returns an
 * error too; and by whose the HAL says that the device is.
 */
static void
the_hal_takes_nobodys_word(void)
{
	unsigned int	state = (unsigned int)-1, mine = 1;
	kern_return_t	kr;

	kr = hal_report_probe(hal_port, 0, 0, 0, driver_port, HAL_DEV_BOUND);
	(void) hal_get_device_state(hal_port, 0, 0, 0, &state);
	(void) hal_is_device_held_by(hal_port, 0, 0, 0, driver_port, &mine);
	printf("dma_reclaim:     0:0.0 reported bound by a driver that has not "
	       "claimed it: kr=%d; the HAL says %u of it, and that it is %s\n",
	       (int)kr, state, mine ? "this task's" : "not this task's");
	arm(23, "the HAL asks the kernel, and takes no driver's word",
	    kr != KERN_SUCCESS && state == HAL_DEV_UNCLAIMED && mine == 0);
}

/* How many of the devices that the HAL knows it says are bound. */
static unsigned int
bound_devices(void)
{
	const struct hal_device_info	*dev;
	vm_offset_t			buf = 0;
	mach_msg_type_number_t		bytes = 0;
	unsigned int			n = 0, i, state, bound = 0;

	if (hal_list_devices(hal_port, &buf, &bytes, &n) != KERN_SUCCESS)
		return 0;
	dev = (const struct hal_device_info *)buf;
	for (i = 0; i < n && (i + 1) * sizeof *dev <= bytes; i++)
		bound += hal_get_device_state(hal_port, dev[i].bus, dev[i].slot,
					      dev[i].func, &state) == KERN_SUCCESS
			 && state == HAL_DEV_BOUND;
	if (bytes != 0)
		(void) vm_deallocate(mach_task_self(), buf, bytes);
	return bound;
}

/*
 * And with the claim held.  [24] is a value that a client set, and all the others
 * as nobody set them, and the device this driver's and not whoever's asks; [25] is
 * a scan, which has no driver to say and must leave the one that it finds: the
 * registry used to be written over whole by each.
 */
static void
the_hal_keeps_what_it_was_told(void)
{
	unsigned int	state = (unsigned int)-1, after = (unsigned int)-1;
	unsigned int	before = bound_devices(), bound, mine = 0, anothers = 1;
	kern_return_t	kr, scan;

	kr = hal_report_probe(hal_port, 0, 0, 0, driver_port, HAL_DEV_BOUND);
	(void) hal_get_device_state(hal_port, 0, 0, 0, &state);
	bound = bound_devices();
	(void) hal_is_device_held_by(hal_port, 0, 0, 0, driver_port, &mine);
	(void) hal_is_device_held_by(hal_port, 0, 0, 0, name_server_port,
				     &anothers);
	printf("dma_reclaim:     0:0.0 reported bound by the task that holds it: "
	       "kr=%d; the HAL says %u of it, that it is %s and %s, and that %u "
	       "devices are bound where %u were\n", (int)kr, state,
	       mine ? "this task's" : "not this task's",
	       anothers ? "another's as well" : "nobody else's", bound, before);
	arm(24, "the HAL says what a driver told it, and of no other device",
	    kr == KERN_SUCCESS && state == HAL_DEV_BOUND && before == 0
	    && bound == 1 && mine == 1 && anothers == 0);
	scan = hal_rescan(hal_port);
	(void) hal_get_device_state(hal_port, 0, 0, 0, &after);
	printf("dma_reclaim:     a rescan: kr=%d; the HAL says %u of 0:0.0\n",
	       (int)scan, after);
	arm(25, "a rescan leaves a bound device bound",
	    scan == KERN_SUCCESS && state == HAL_DEV_BOUND && after == state);
}

/*
 * [26]: how often what is no device was refused is a question about nothing.  It was
 * answered as data, that nothing had been refused and nothing confined it (#599).
 * block_device_server's AHCI module asked it, on every machine, until x86-64 had it no
 * more (#968).
 */
static void
no_device_has_faults(void)
{
	natural_t	confined = 0, count = 0, lost = 0, undrained = 0;
	vm_address_t	at = 0;
	kern_return_t	kr;

	kr = device_dma_faults(device_port, 0x10000, &confined, &count, &at, &lost,
			       &undrained);
	printf("dma_reclaim:     the faults of 0x10000, which is no device's number: "
	       "kr=%d\n", (int)kr);
	arm(26, "what is no device has no faults to be told", kr == KERN_INVALID_ARGUMENT);
}

/* What the bridge reaches now, DEVICE_DMA_*; -1 when the kernel would not say. */
static int
bridge_reaches(void)
{
	natural_t	confined = 0, count = 0, lost = 0, undrained = 0;
	vm_address_t	at = 0;

	if (device_dma_faults(device_port, BRIDGE_BDF, &confined, &count, &at,
			      &lost, &undrained) != KERN_SUCCESS)
		return -1;
	return (int)confined;
}

/* Whether the bridge is in a domain now; -1 when the kernel would not say. */
static int
bridge_confined(void)
{
	int	reaches = bridge_reaches();

	return reaches < 0 ? -1 : reaches == DEVICE_DMA_IN_DOMAIN;
}

/*
 * ── [7] A claim that ends takes its device's grants with it (#599) ───────
 *
 * Holding the bridge, map one page of a buffer for it through
 * device_dma_map_foreign_op, count the devices the buffer is mapped for,
 * revoke the CLAIM's capability, count again: 0.  The grants made for a
 * device outlived its claim, so a restarted driver found stale addresses and
 * the slots leaked until the buffer went.  Where nothing confines the bridge
 * the page is mapped for no device, and the arm says NOT ASKED: the kernel says
 * so of the bridge (device_dma_faults), and a count of 0 beside a bridge in a
 * domain is a FAIL.  It was the count that said it, which is what the arm asks
 * about (#1124).
 *
 * #610: and so it does where the kernel could not take the bridge out of its
 * domain, if the buffer is still counted as mapped for it: what the device may
 * still reach is what the kernel has to go on knowing, so that the buffer's
 * free takes it back or keeps the pages.  Counted as nobody's, with the bridge
 * still in the domain, is a FAIL.
 *
 * And so it does where the kernel refused the mapping and could not take back
 * what it had mapped of it, if it counts the bridge all the same: the page is
 * then freed first, with the bridge in its domain, and the free is what has to
 * take it back.  Refused and counted as nobody's is a FAIL here as before.
 */
static void
a_claim_takes_its_grants(void)
{
	vm_address_t	kva = 0, uva = 0, dma = 0;
	vm_address_t	*pa_list = NULL;
	mach_msg_type_number_t pa_cnt = 0;
	uint64_t	rid = 0;
	struct uros_cap	t;
	kern_return_t	kr, kr_map = KERN_FAILURE, kr_rev = KERN_FAILURE;
	natural_t	u0 = 0, u1 = 0;
	int		in, reaches;

	kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
				 mach_task_self(), &kva, &uva, &pa_list,
				 &pa_cnt, &rid);
	if (kr != KERN_SUCCESS || pa_cnt != 1) {
		/*
		 * KERN_NO_SPACE too: nobody can fill the table but four tasks
		 * together (#535), and the slots given back are waited for
		 * (#1105).
		 */
		printf("dma_reclaim: [7] a claim takes its grants — WRONG, it "
		       "did not run: no buffer (kr=%d)\n", (int)kr);
		n_fail++;
		if (pa_list != NULL)
			(void) vm_deallocate(mach_task_self(),
					     (vm_address_t)pa_list,
					     pa_cnt * sizeof(vm_address_t));
		return;
	}
	memset(&t, 0, sizeof(t));
	kr = cap_request(RESOURCE_DMA_BUFFER, rid,
			 CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0,
			 &t);
	if (kr == KERN_SUCCESS)
		kr_map = device_dma_map_foreign_op(device_port, BRIDGE_BDF,
						   pa_list[0],
						   CAP_OP_DMA_DEVICE_WRITE,
						   (char *)&t, sizeof(t), &dma);
	(void) device_dma_region_users(device_port, rid, &u0);
	reaches = bridge_reaches();
	if (kr == KERN_SUCCESS && kr_map != KERN_SUCCESS && u0 == 1) {
		(void) vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
				     pa_cnt * sizeof(vm_address_t));
		kr = device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
		kr_rev = cap_revoke(bridge_claim_cap);
		printf("dma_reclaim: [7] a claim takes its grants — NOT "
		       "ASKED, the kernel refused the mapping (kr=%d), could "
		       "not take back what it had mapped, and counted it until "
		       "the page was freed (kr=%d), before the claim was "
		       "revoked (kr=%d) (#610)\n", (int)kr_map, (int)kr,
		       (int)kr_rev);
		return;
	}
	if (kr_map == KERN_SUCCESS)
		kr_rev = cap_revoke(bridge_claim_cap);
	(void) device_dma_region_users(device_port, rid, &u1);
	in = bridge_confined();
	(void) vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
			     pa_cnt * sizeof(vm_address_t));
	(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);

	printf("dma_reclaim: [7] a page mapped for 0:0.0 (kr=%d), which "
	       "reaches %s: users %u; the claim revoked (kr=%d): users %u, and "
	       "0:0.0 is in %s\n", (int)kr_map,
	       reaches == DEVICE_DMA_UNCONFINED ? "all of memory"
	       : reaches == DEVICE_DMA_IN_DOMAIN ? "what a domain has in it"
	       : reaches == DEVICE_DMA_CLOSED ? "nothing"
	       : "what the kernel would not say",
	       (unsigned)u0, (int)kr_rev, (unsigned)u1,
	       in < 0 ? "a state the kernel would not say"
	       : in ? "a domain" : "no domain");
	if (kr_map == KERN_SUCCESS && kr_rev == KERN_SUCCESS && u0 == 0
	    && u1 == 0 && reaches == DEVICE_DMA_UNCONFINED)
		printf("dma_reclaim: [7] a claim takes its grants — NOT "
		       "ASKED, nothing confines 0:0.0 here, so the page was "
		       "mapped for no device\n");
	else if (kr_map == KERN_SUCCESS && kr_rev == KERN_SUCCESS && u0 == 1
		 && in > 0 && u1 == 1)
		printf("dma_reclaim: [7] a claim takes its grants — NOT "
		       "ASKED, the kernel could not take 0:0.0 out of its "
		       "domain and counts the page as mapped for it still "
		       "(#610)\n");
	else
		arm(7, "a claim that ends takes its device's grants",
		    kr_map == KERN_SUCCESS && kr_rev == KERN_SUCCESS &&
		    u0 == 1 && u1 == 0 && in == 0);
}

/*
 * ── [9] to [18] What is asked for while a claim ends (#610) ──────────
 *
 * 🔴 A CLAIM ENDS WHILE ITS HOLDER GOES ON RUNNING, when the capability it
 * rests on is revoked, and the holder may be inside a call that has looked at
 * the claim and not yet done what the claim allows.  device_dma_alloc() looked
 * at the top, allocated, and granted: with the revocation in between, the
 * grant opened a new domain for a device nobody held, with this task's buffer
 * in it, for whoever claimed the device next.
 *
 * So a second thread asks while this one revokes, and what is judged is what
 * is left when both are done, whatever order they came in:
 *
 *  [9] to [11]	a buffer, a scatter-gather buffer, or to be programmed with
 *		physical addresses: the bridge must be in no domain;
 *  [12]	the bridge claimed again, with another capability, as soon as
 *		the claim is gone, and a buffer: it must be in a domain of the
 *		new claim's own -- the address every new domain hands out
 *		first, and the bridge still in it once the old claim's end is
 *		over;
 *  [13]	the bridge claimed with the very capability being revoked: no
 *		claim may be left standing on it;
 *  [14]	a buffer lent to the bridge on a capability with a deadline: the
 *		mapping must end with it, and it is the deadline that revokes;
 *  [15]	a buffer asked for under a claim that carries DMA, which this
 *		task takes again without it as soon as it is gone: the bridge
 *		must be in no domain, since the claim that stands allows none;
 *  [16] and [17]	a page of a buffer lent to the bridge, and the whole of
 *		one, as [9] to [11] -- and refused for the claim, not as a
 *		buffer that is gone, on which the block server forgets its
 *		client's capability.
 *
 * And one about a claim that has ended, of a device never given anything:
 *
 *  [18]	the holder claimed the bridge, asked for no buffer for it and
 *		died.  A claim closes its device, so it is closed still: it went
 *		on reaching all of memory, while it was claimed and after.
 *		Asked before anything else claims it, bridge_left, since the end
 *		of a claim that was given a buffer blocks it whatever the claim
 *		did.
 *
 * [9], [10] and [15] ask for buffers and give them back as fast as the kernel
 * answers, and what that does to the others is a question of its own, [19].
 *
 * ⚠️ In most boots the two threads do not meet inside the window, and an arm
 * passes whichever way the kernel does it.  The 610-widen-* patches hold each
 * window open, and what the ablations over them take out is caught here.
 */
#define LENT_MS		300	/* [14]: the capability's life */
static int		bridge_left = -1;	/* [18]: DEVICE_DMA_*, or -1 */

enum late_how {
	LATE_BUFFER, LATE_SG, LATE_PHYSICAL, LATE_CLAIM_AGAIN, LATE_CLAIM,
	LATE_LENT_PAGE, LATE_LENT_WHOLE
};

struct late {
	enum late_how	how;
	struct uros_cap	tok;		/* what [12] and [13] claim with, and
					   what [16] and [17] are lent on */
	vm_address_t	page;		/* the lent page, for [16] */
	volatile int	in;		/* it is asking: see late_starts() */
	volatile mach_port_t thread;	/* itself */
	volatile int	stop;		/* the revocation failed: give up */
	kern_return_t	kr;		/* the answer that ended the asking */
	kern_return_t	kr_claim;
	kern_return_t	kr_buf;		/* [12]: the new claim's buffer */
	vm_address_t	kva, dma;	/* and where it is */
	volatile unsigned given;	/* asks answered yes */
	unsigned	kept;		/* buffers whose free found no claim */
};

/* A buffer of the bridge's, contiguous or not, and given back at once. */
static kern_return_t
late_buffer(struct late *l)
{
	vm_address_t		kva = 0, uva = 0, dma = 0, *list = NULL;
	mach_msg_type_number_t	cnt = 0;
	uint64_t		id = 0;
	kern_return_t		kr;

	if (l->how == LATE_SG) {
		kr = device_dma_alloc_sg(device_port, BRIDGE_BDF, 1,
					 mach_task_self(), &kva, &uva, &list,
					 &cnt, &id);
		if (list != NULL)
			(void) vm_deallocate(mach_task_self(),
					     (vm_address_t)list,
					     cnt * sizeof(vm_address_t));
	} else
		kr = device_dma_alloc(device_port, BRIDGE_BDF, REGION_BYTES,
				      &kva, &dma, &id);
	if (kr != KERN_SUCCESS)
		return kr;
	l->given++;
	l->in = 1;
	/* Refused once the claim is gone: the buffer stays until this dies. */
	if (device_dma_free(device_port, BRIDGE_BDF, kva, REGION_BYTES)
	    != KERN_SUCCESS)
		l->kept++;
	return KERN_SUCCESS;
}

static void *
late_thread(void *arg)
{
	struct late	*l = arg;
	uint64_t	id = 0;

	l->thread = mach_thread_self();
	if (l->how == LATE_CLAIM) {
		l->in = 1;
		l->kr_claim = device_claim(device_port, BRIDGE_BDF,
					   (char *)&l->tok, sizeof(l->tok));
		return NULL;
	}
	if (l->how == LATE_PHYSICAL) {
		l->in = 1;
		l->kr = device_dma_identity(device_port, BRIDGE_BDF);
		return NULL;
	}
	if (l->how == LATE_LENT_PAGE) {
		l->in = 1;
		l->kr = device_dma_map_foreign_op(device_port, BRIDGE_BDF,
						  l->page,
						  CAP_OP_DMA_DEVICE_WRITE,
						  (char *)&l->tok,
						  sizeof(l->tok), &l->dma);
		return NULL;
	}
	if (l->how == LATE_LENT_WHOLE) {
		natural_t		isolated = 0, identity = 0, ops = 0;
		vm_address_t		*pages = NULL;
		mach_msg_type_number_t	cnt = 0;

		l->in = 1;
		l->kr = device_dma_map_foreign_region(device_port, BRIDGE_BDF,
						      (char *)&l->tok,
						      sizeof(l->tok), &isolated,
						      &identity, &l->dma, &ops,
						      &pages, &cnt);
		if (pages != NULL)
			(void) vm_deallocate(mach_task_self(),
					     (vm_address_t)pages,
					     cnt * sizeof(vm_address_t));
		return NULL;
	}
	/*
	 * Until it is refused for want of the claim, and for nothing else.  The
	 * slots that rest for a grace period once given back (#538), its own
	 * ([19]) or another's (#1105), the kernel waits for.
	 */
	while (!l->stop) {
		l->kr = late_buffer(l);
		if (l->kr == KERN_NO_ACCESS)
			break;
		if (l->kr != KERN_SUCCESS)
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_WAIT, 1);
	}
	if (l->how != LATE_CLAIM_AGAIN || l->kr != KERN_NO_ACCESS)
		return NULL;

	l->kr_claim = device_claim(device_port, BRIDGE_BDF, (char *)&l->tok,
				   sizeof(l->tok));
	if (l->kr_claim == KERN_SUCCESS)
		l->kr_buf = device_dma_alloc(device_port, BRIDGE_BDF,
					     REGION_BYTES, &l->kva, &l->dma,
					     &id);
	return NULL;
}

/*
 * The second thread, started, and waited for until it is inside its call: its
 * word that it is asking -- it has been given one buffer and is after the
 * next, or is about to make its one call -- and then the kernel's word that it
 * is blocked, or gone, in three looks running, or a second buffer.  All of it
 * for one patience, and not a time: at one processor, beside the other tests,
 * it did not run at all in the 20 ms this gave it, and its arm passed with
 * nothing asked; nor is its word enough, since it can lose the processor
 * between that and the call for longer than 20 ms.  Zero when there is no
 * thread.
 */
static int
late_starts(struct late *l, pthread_t *th)
{
	struct reclaim_wait	w;
	int			still = 0;

	if (pthread_create(th, NULL, late_thread, l) != 0)
		return 0;
	reclaim_wait_start(&w);
	while (!l->in && !reclaim_wait_over(&w))
		reclaim_wait_pause(&w);
	while (still < 3 && l->given < 2 && !reclaim_wait_over(&w)) {
		thread_basic_info_data_t	info;
		mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;

		if (thread_info(l->thread, THREAD_BASIC_INFO,
				(thread_info_t)&info, &n) != KERN_SUCCESS
		    || info.run_state != TH_STATE_RUNNING)
			still++;
		else
			still = 0;
		reclaim_wait_pause(&w);
	}
	return 1;
}

/*
 * ── And what is asked for while a TASK ends (#1210) ──────────────────
 *
 * 🔴 WHAT A TASK HOLDS IS TAKEN BACK ONCE, WHEN ITS THREADS HAVE STOPPED, and
 * one that is asleep inside a call has stopped too.  It goes on with the call
 * afterwards, and what that recorded for the task was there for good: nobody
 * looks for it again.
 *
 * So the holder dies inside a second claim of the bridge.  The one that stands
 * goes as it dies, and the bridge is free when the second goes on: it was
 * claimed for a task that had ended, and refused to every driver after it.
 * [5] is that driver, and it is told of the death when all of this is over.
 *
 * ⚠️ In most boots the second claim is over before the holder dies, having
 * changed nothing.  1210-widen-a-call-outlives-its-task holds it, and the
 * mappings of [20], for a task of the name given here.
 */
#define ENDING_NAME	"ended as it asks"

static void
claim_as_it_dies(void)
{
	static struct late	l;		/* it outlives this call */
	pthread_t		th;

	l.how = LATE_CLAIM;
	if (cap_request(RESOURCE_PCI_DEVICE, BRIDGE_CLASS,
			CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP
			| CAP_OP_PCI_IRQ | CAP_OP_PCI_UNCONFINED, 0,
			&l.tok) != KERN_SUCCESS
	    || urmach_task_set_name(mach_task_self(), (char *)ENDING_NAME,
				    sizeof(ENDING_NAME)) != KERN_SUCCESS
	    || !late_starts(&l, &th))
		printf("dma_reclaim: the holder has no second claim to die in "
		       "(#1210)\n");
}

/* And joined, its port given back. */
static void
late_ends(struct late *l, pthread_t th)
{
	(void) pthread_join(th, NULL);
	if (l->thread != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), l->thread);
	l->thread = MACH_PORT_NULL;
}

/* An arm whose second thread was never given a buffer asked nothing. */
static int
late_not_asked(int n, const char *what, const struct late *l)
{
	if (l->in)
		return 0;
	printf("dma_reclaim: [%d] %s — NOT ASKED, no buffer was given for 0:0.0 "
	       "in %u ms (kr=%d) (#610)\n", n, what, RECLAIM_MS, (int)l->kr);
	return 1;
}

/* The second thread asks, and the capability `cap_id' is revoked under it. */
static kern_return_t
revoke_under(struct late *l, uint64_t cap_id)
{
	pthread_t	th;
	kern_return_t	kr;

	if (!late_starts(l, &th))
		return KERN_RESOURCE_SHORTAGE;
	kr = cap_revoke(cap_id);
	if (kr != KERN_SUCCESS)
		l->stop = 1;
	late_ends(l, th);
	return kr;
}

/* [9] to [11]. */
static void
asked_as_it_ends(int n, enum late_how how, const char *what)
{
	struct late	l;
	kern_return_t	kr_rev;
	int		in;

	memset(&l, 0, sizeof(l));
	l.how = how;
	if (!claim_the_bridge()) {
		arm(n, what, 0);
		return;
	}
	kr_rev = revoke_under(&l, bridge_claim_cap);
	in = bridge_confined();
	printf("dma_reclaim:     %u asked for and given, then kr=%d; the claim "
	       "revoked (kr=%d), 0:0.0 is in %s (#610)\n", l.given, (int)l.kr,
	       (int)kr_rev, in < 0 ? "a state the kernel would not say"
	       : in ? "a domain" : "no domain");
	if (kr_rev == KERN_SUCCESS && in == 0 && late_not_asked(n, what, &l))
		return;
	arm(n, what, kr_rev == KERN_SUCCESS && in == 0
	    && (how == LATE_PHYSICAL || l.kr == KERN_NO_ACCESS));
}

/* [12]: `first' is the address a new domain hands out first. */
static void
claimed_again_as_it_ends(vm_address_t first)
{
	static const char	what[] =
		"a claim taken as the last one ends has its own domain";
	struct late	l;
	kern_return_t	kr_rev;
	int		in;

	memset(&l, 0, sizeof(l));
	l.how = LATE_CLAIM_AGAIN;
	l.kr_claim = l.kr_buf = KERN_FAILURE;
	if (!claim_the_bridge()
	    || cap_request(RESOURCE_PCI_DEVICE, BRIDGE_CLASS,
			   CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP
			   | CAP_OP_PCI_IRQ | CAP_OP_PCI_UNCONFINED, 0,
			   &l.tok) != KERN_SUCCESS) {
		arm(12, what, 0);
		return;
	}
	kr_rev = revoke_under(&l, bridge_claim_cap);
	in = bridge_confined();
	printf("dma_reclaim:     the claim revoked (kr=%d), 0:0.0 claimed again "
	       "(kr=%d), its first buffer at 0x%lx (kr=%d) where a new domain "
	       "starts at 0x%lx, and 0:0.0 is in %s (#610)\n", (int)kr_rev,
	       (int)l.kr_claim, (unsigned long)l.dma, (int)l.kr_buf,
	       (unsigned long)first, in > 0 ? "a domain" : "no domain");
	if (kr_rev != KERN_SUCCESS || !late_not_asked(12, what, &l))
		arm(12, what,
		    kr_rev == KERN_SUCCESS && l.kr_claim == KERN_SUCCESS
		    && l.kr_buf == KERN_SUCCESS && l.dma == first && in > 0);
	if (l.kr_buf == KERN_SUCCESS)
		(void) device_dma_free(device_port, BRIDGE_BDF, l.kva,
				       REGION_BYTES);
	(void) cap_revoke(l.tok.cap_id);
}

/* [13]. */
static void
claimed_with_what_is_revoked(void)
{
	struct late	l;
	vm_address_t	kva = 0, dma = 0;
	uint64_t	id = 0;
	kern_return_t	kr_rev, kr;

	memset(&l, 0, sizeof(l));
	l.how = LATE_CLAIM;
	l.kr_claim = KERN_FAILURE;
	/* Two operations and not three: a widen knows this claim by that. */
	kr = cap_request(RESOURCE_PCI_DEVICE, BRIDGE_CLASS,
			 CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP
			 | CAP_OP_PCI_UNCONFINED, 0, &l.tok);
	if (kr != KERN_SUCCESS) {
		printf("dma_reclaim:     no capability to revoke (kr=%d)\n",
		       (int)kr);
		arm(13, "no claim stands on a capability that was revoked", 0);
		return;
	}
	kr_rev = revoke_under(&l, l.tok.cap_id);
	kr = device_dma_alloc(device_port, BRIDGE_BDF, REGION_BYTES, &kva, &dma,
			      &id);
	if (kr == KERN_SUCCESS)
		(void) device_dma_free(device_port, BRIDGE_BDF, kva,
				       REGION_BYTES);
	printf("dma_reclaim:     the claim answered kr=%d and its capability's "
	       "revocation kr=%d; a buffer for 0:0.0 then kr=%d (#610)\n",
	       (int)l.kr_claim, (int)kr_rev, (int)kr);
	arm(13, "no claim stands on a capability that was revoked",
	    kr_rev == KERN_SUCCESS && kr == KERN_NO_ACCESS);
}

/* [14]. */
static void
lent_until_a_deadline(void)
{
	static const char	what[] =
		"a buffer lent until a deadline is taken back at it";
	vm_address_t		kva = 0, uva = 0, dma = 0, *list = NULL;
	mach_msg_type_number_t	cnt = 0;
	uint64_t		rid = 0;
	struct uros_cap		t;
	struct reclaim_wait	w;
	natural_t		users = 1;
	kern_return_t		kr, kr_map = KERN_FAILURE, kr_users;

	memset(&t, 0, sizeof(t));
	if (!claim_the_bridge()) {
		arm(14, what, 0);
		return;
	}
	kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
				 mach_task_self(), &kva, &uva, &list, &cnt,
				 &rid);
	if (kr != KERN_SUCCESS || cnt != 1) {
		printf("dma_reclaim:     no buffer to lend (kr=%d)\n", (int)kr);
		arm(14, what, 0);
		if (list != NULL)
			(void) vm_deallocate(mach_task_self(),
					     (vm_address_t)list,
					     cnt * sizeof(vm_address_t));
		(void) cap_revoke(bridge_claim_cap);
		return;
	}
	kr = cap_request(RESOURCE_DMA_BUFFER, rid,
			 CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
			 LENT_MS, &t);
	if (kr == KERN_SUCCESS)
		kr_map = device_dma_map_foreign_op(device_port, BRIDGE_BDF,
						   list[0],
						   CAP_OP_DMA_DEVICE_WRITE,
						   (char *)&t, sizeof(t), &dma);
	/* The deadline, and then what takes the mapping back, which waits its
	 * turn like anybody: looked at until it has, for a patience. */
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, LENT_MS);
	reclaim_wait_start(&w);
	for (;;) {
		users = 1;
		kr_users = device_dma_region_users(device_port, rid, &users);
		if (kr_users != KERN_SUCCESS || users == 0
		    || reclaim_wait_over(&w))
			break;
		reclaim_wait_pause(&w);
	}
	printf("dma_reclaim:     lent on a capability of %u ms (kr=%d), mapped "
	       "for 0:0.0 (kr=%d); %u ms after its end %u device%s may still "
	       "reach it (kr=%d) (#610)\n", LENT_MS, (int)kr, (int)kr_map,
	       reclaim_wait_ms(&w), (unsigned)users, users == 1 ? "" : "s",
	       (int)kr_users);
	arm(14, what, kr == KERN_SUCCESS && t.expires != 0
	    && kr_users == KERN_SUCCESS && users == 0);
	(void) vm_deallocate(mach_task_self(), (vm_address_t)list,
			     cnt * sizeof(vm_address_t));
	(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva,
			       REGION_BYTES);
	(void) cap_revoke(bridge_claim_cap);
}

/* [16] and [17]. */
static void
lent_as_it_ends(int n, enum late_how how, const char *what)
{
	struct late		l;
	vm_address_t		kva = 0, uva = 0, *list = NULL;
	mach_msg_type_number_t	cnt = 0;
	uint64_t		rid = 0;
	natural_t		users = 1;
	kern_return_t		kr, kr_rev;
	int			in;

	memset(&l, 0, sizeof(l));
	l.how = how;
	kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
				 mach_task_self(), &kva, &uva, &list, &cnt,
				 &rid);
	if (kr == KERN_SUCCESS && cnt == 1) {
		l.page = list[0];
		kr = cap_request(RESOURCE_DMA_BUFFER, rid,
				 CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
				 0, &l.tok);
	}
	if (list != NULL)
		(void) vm_deallocate(mach_task_self(), (vm_address_t)list,
				     cnt * sizeof(vm_address_t));
	if (kr != KERN_SUCCESS || l.page == 0 || !claim_the_bridge()) {
		printf("dma_reclaim:     no buffer to lend, or no claim (kr=%d)\n",
		       (int)kr);
		arm(n, what, 0);
		if (kva != 0)
			(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF,
					       kva, REGION_BYTES);
		return;
	}
	kr_rev = revoke_under(&l, bridge_claim_cap);
	in = bridge_confined();
	(void) device_dma_region_users(device_port, rid, &users);
	printf("dma_reclaim:     lent, and asked for (kr=%d); the claim revoked "
	       "(kr=%d), 0:0.0 is in %s and %u device%s may reach it (#610)\n",
	       (int)l.kr, (int)kr_rev, in < 0 ? "a state the kernel would not say"
	       : in ? "a domain" : "no domain", (unsigned)users,
	       users == 1 ? "" : "s");
	arm(n, what, kr_rev == KERN_SUCCESS && in == 0 && users == 0
	    && (l.kr == KERN_SUCCESS || l.kr == KERN_NO_ACCESS));
	(void) cap_revoke(l.tok.cap_id);
	(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva,
			       REGION_BYTES);
}

/* [15]. */
static void
claimed_again_without_dma(void)
{
	static const char	what[] =
		"a buffer is not given under a claim without DMA";
	struct late	l;
	struct uros_cap	again;
	pthread_t	th;
	kern_return_t	kr_rev, kr_again;
	int		in;

	memset(&l, 0, sizeof(l));
	memset(&again, 0, sizeof(again));
	l.how = LATE_BUFFER;
	if (!claim_the_bridge()
	    || cap_request(RESOURCE_PCI_DEVICE, BRIDGE_CLASS,
			   CAP_OP_PCI_MMIO_MAP | CAP_OP_PCI_UNCONFINED, 0,
			   &again) != KERN_SUCCESS
	    || !late_starts(&l, &th)) {
		arm(15, what, 0);
		return;
	}
	kr_rev = cap_revoke(bridge_claim_cap);
	kr_again = device_claim(device_port, BRIDGE_BDF, (char *)&again,
				sizeof(again));
	if (kr_rev != KERN_SUCCESS || kr_again != KERN_SUCCESS)
		l.stop = 1;
	late_ends(&l, th);
	in = bridge_confined();
	printf("dma_reclaim:     %u asked for and given, then kr=%d; the claim "
	       "revoked (kr=%d) and made again without DMA (kr=%d), 0:0.0 is in "
	       "%s (#610)\n", l.given, (int)l.kr, (int)kr_rev, (int)kr_again,
	       in < 0 ? "a state the kernel would not say"
	       : in ? "a domain" : "no domain");
	if (kr_rev != KERN_SUCCESS || kr_again != KERN_SUCCESS || in != 0
	    || !late_not_asked(15, what, &l))
		arm(15, what, kr_rev == KERN_SUCCESS && kr_again == KERN_SUCCESS
		    && l.kr == KERN_NO_ACCESS && in == 0);
	(void) cap_revoke(again.cap_id);
}

/*
 * ── [19] What a task gives back is in its share until it is free (#610) ──
 *
 * The kernel bounds the slots of the table one task may hold, so that no task
 * can leave the others none (#535), and a slot given back rests for a grace
 * period before anyone may take it (#538).  The resting ones were counted in
 * nobody's share.  A task that gave its buffers back as fast as it asked for
 * them had the whole table resting, and whoever asked meanwhile was refused:
 * irq_claim_test's one buffer, beside [9] and [10] above -- or a driver's,
 * and its device with it.
 *
 * So this asks for twice the table, a buffer at a time, and gives each back at
 * once.  The kernel makes it wait for its own slots, and it is never refused.
 * After each it asks how many are in its share, the resting ones too.  Counted
 * in nobody's they fill the table, which refused this task as well until a
 * table full of slots at rest came to be waited for (#1105).
 * Scatter-gather ones, which are the quick ones: a contiguous buffer is looked
 * for, and by the time it is found the last slot may be free.
 *
 * ⚠️ At one processor no slot rests -- there is no other processor to have a
 * reader on -- and the arm passes with nothing to wait for.
 */
static void
its_own_slots_are_its_own(void)
{
	static const char	what[] =
		"a task that gives back takes no more than its share";
	unsigned		total = 0, in_use = 0, ignore = 0, asked = 0;
	unsigned		may = 0, held = 0, resting = 0, most = 0;
	struct reclaim_wait	w;
	kern_return_t		kr;

	kr = device_dma_table(device_port, &total, &in_use, &ignore, &ignore);
	if (kr != KERN_SUCCESS || total == 0) {
		printf("dma_reclaim:     the kernel would not say how big the "
		       "table is (kr=%d)\n", (int)kr);
		arm(19, what, 0);
		return;
	}
	reclaim_wait_start(&w);
	while (kr == KERN_SUCCESS && asked < 2 * total) {
		vm_address_t		kva = 0, uva = 0, *list = NULL;
		mach_msg_type_number_t	cnt = 0;
		uint64_t		id = 0;

		kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
					 mach_task_self(), &kva, &uva, &list,
					 &cnt, &id);
		if (list != NULL)
			(void) vm_deallocate(mach_task_self(),
					     (vm_address_t)list,
					     cnt * sizeof(vm_address_t));
		if (kr != KERN_SUCCESS)
			break;
		asked++;
		kr = device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva,
				     REGION_BYTES);
		if (kr == KERN_SUCCESS)
			kr = device_dma_share(device_port, &may, &held,
					      &resting);
		if (kr == KERN_SUCCESS && held + resting > most)
			most = held + resting;
	}
	printf("dma_reclaim:     %u buffers asked for one at a time and each "
	       "given back at once, in %u ms, then kr=%d, in a table of %u "
	       "slots with %u held before; at the most %u in this task's "
	       "share, of the %u it may have (#610)\n", asked,
	       reclaim_wait_ms(&w), (int)kr, total, in_use, most, may);
	arm(19, what, kr == KERN_SUCCESS && most <= may);
}

/*
 * ── [20] A buffer mapped into a task that is ending (#1210) ──────────
 *
 * A buffer mapped into a task goes when that task ends (#513), by the record of
 * its mapping, which the end looks for once.  And a mapping was recorded
 * whatever had become of the task: one that came after the end had looked kept
 * the task, and its pages were mapped for nobody.
 *
 * So ENDING_BUFFERS of this program's are mapped into a task one after the
 * other, and a second thread ends the task meanwhile: at the first of them in
 * one round, once it is mapped in the next, and so on.  Of each one of two
 * things is true: it was mapped, and is gone with the task; or it was refused
 * to the task, or never offered to it, and is this program's to free.  One that
 * was mapped and can still be freed was recorded after the end had looked.  And
 * of one that is gone the address is nobody's, or another program's buffer has
 * it by now: a driver that starts beside this one is given the next.
 *
 * 🔴 AND TWO WAYS TO FREE PAGES THAT WERE MAPPED STILL, both of which stopped a
 * development kernel here.  The first address that an empty map gives is 0, and
 * a mapping at 0 was read as one that was not made.  And an end that came as a
 * buffer was being mapped took it back in the middle of that.
 *
 * ⚠️ The buffers are there before the thread that ends the task is.  Each was
 * asked for in its turn, and given back for the next: a request takes the
 * kernel half a millisecond and more, hundreds of times what a mapping does,
 * and the end came in one, some milliseconds after the task was made.  In four
 * boots of five no buffer was mapped, nor being mapped, as any of 32 tasks
 * ended, and the arm passed.
 *
 * The end is joined before the question: then it is over.  See
 * claim_as_it_dies() for the name.
 */
#define ENDING_ROUNDS	8
#define ENDING_MOST	32	/* until one has ended inside the call */
#define ENDING_BUFFERS	8	/* half of this program's share */
#define ENDING_MS	500	/* the end waits no longer for the mappings */

struct ending {
	mach_port_t		task;		/* it has no thread */
	unsigned		after;		/* so many mappings it ends */
	volatile unsigned	mapped;
};

static void *
ending_thread(void *arg)
{
	struct ending		*e = arg;
	struct reclaim_wait	w;

	/* Over a widen the first mapping is held until the task has ended; at
	 * one processor the others run first, a slice each. */
	reclaim_wait_start(&w);
	while (e->mapped < e->after && !reclaim_wait_over(&w) &&
	       reclaim_wait_ms(&w) < ENDING_MS) {
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
		if (!w.clocked)
			w.waits++;
	}
	(void) task_terminate(e->task);
	return NULL;
}

/* The buffers of a round, as many as there are: the table can be full of the
 * others' (#535), and then the first is asked for again, for one patience. */
static unsigned
ending_buffers(vm_address_t *kva)
{
	struct reclaim_wait	w;
	vm_address_t		dma = 0;
	uint64_t		id = 0;
	unsigned		n = 0;

	reclaim_wait_start(&w);
	while (n < ENDING_BUFFERS && !reclaim_wait_over(&w)) {
		if (device_dma_alloc(device_port, DEVICE_DMA_NO_BDF,
				     REGION_BYTES, &kva[n], &dma, &id)
		    == KERN_SUCCESS)
			n++;
		else if (n != 0)
			break;
		else
			reclaim_wait_pause(&w);
	}
	return n;
}

/* One task and the buffers mapped into it until it ends.  Zero when one of them
 * was judged wrong, which is said here, and -1 when there was none to map. */
static int
mapped_into_one_that_ends(int round, unsigned *went, unsigned *refused,
			  unsigned *inside)
{
	struct ending	e = { MACH_PORT_NULL, 0, 0 };
	vm_address_t	kva[ENDING_BUFFERS], uva = 0;
	kern_return_t	kr, kr_map = KERN_SUCCESS, kr_free;
	unsigned	n, i, mapped;
	pthread_t	th;
	int		ok = 1;

	n = ending_buffers(kva);
	if (n == 0)
		return -1;
	e.after = round % n;
	kr = task_create(mach_task_self(), NULL, 0, FALSE, &e.task);
	if (kr == KERN_SUCCESS)
		kr = urmach_task_set_name(e.task, (char *)ENDING_NAME,
					  sizeof(ENDING_NAME));
	if (kr == KERN_SUCCESS
	    && pthread_create(&th, NULL, ending_thread, &e) != 0)
		kr = KERN_RESOURCE_SHORTAGE;
	if (kr != KERN_SUCCESS) {
		printf("dma_reclaim: [20] no task to end, or no thread to end "
		       "it with (kr=%d) — WRONG\n", (int)kr);
		while (n-- != 0)
			(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF,
					       kva[n], REGION_BYTES);
		if (e.task != MACH_PORT_NULL) {
			(void) task_terminate(e.task);
			(void) mach_port_deallocate(mach_task_self(), e.task);
		}
		return 0;
	}
	for (mapped = 0; mapped < n; e.mapped = ++mapped) {
		kr_map = device_dma_map_user(device_port, kva[mapped],
					     REGION_BYTES, e.task, &uva);
		if (kr_map != KERN_SUCCESS)
			break;
	}
	(void) pthread_join(th, NULL);
	(void) mach_port_deallocate(mach_task_self(), e.task);

	*went += mapped;
	*refused += mapped < n;
	*inside += kr_map == KERN_TERMINATED;
	/* It had ended, or its port was a dead name by then. */
	if (kr_map != KERN_SUCCESS && kr_map != KERN_TERMINATED &&
	    kr_map != KERN_INVALID_ARGUMENT) {
		printf("dma_reclaim: [20] a buffer was refused to a task as it "
		       "ended (kr=%d) — WRONG (#1210)\n", (int)kr_map);
		ok = 0;
	}
	for (i = 0; i < n; i++) {
		kr = i < mapped ? KERN_SUCCESS : kr_map;
		kr_free = device_dma_free(device_port, DEVICE_DMA_NO_BDF,
					  kva[i], REGION_BYTES);
		if (i < mapped ? kr_free == KERN_INVALID_ADDRESS ||
				 kr_free == KERN_NO_ACCESS
			       : kr_free == KERN_SUCCESS)
			continue;
		if (ok)
			printf("dma_reclaim: [20] a buffer mapped into a task "
			       "as it ended (kr=%d) was freed once the task "
			       "was gone (kr=%d) — WRONG (#1210)\n", (int)kr,
			       (int)kr_free);
		ok = 0;
	}
	return ok;
}

static void
mapped_into_tasks_that_end(void)
{
	unsigned	went = 0, refused = 0, inside = 0;
	int		tasks = 0, ok = 1;

	while (ok > 0 && (tasks < ENDING_ROUNDS ||
			  (inside == 0 && tasks < ENDING_MOST))) {
		ok = mapped_into_one_that_ends(tasks, &went, &refused, &inside);
		tasks += ok >= 0;
	}
	printf("dma_reclaim:     %d tasks ended as buffers were mapped into "
	       "them: %u buffers went with their task and %u were refused to "
	       "it, %u of these inside the call (#1210)\n", tasks, went,
	       refused, inside);
	if (ok != 0 && went + inside == 0)
		printf("dma_reclaim: [20] nothing is mapped into a task that "
		       "has ended — NOT ASKED, no buffer was mapped into any "
		       "before its end (#1210)\n");
	else
		arm(20, "nothing is mapped into a task that has ended",
		    ok != 0);
}

/*
 * ── [21] A buffer freed as it is mapped (#1210) ──────────────────────
 *
 * The owner of a buffer has two threads, and one frees it as the other maps it
 * into a task.  Whichever comes first, the task has nothing of it once both are
 * done: the mapping goes with the buffer, or is refused because the buffer has
 * gone.
 *
 * 🔴 There were two ways to be left with it.  A mapping looked the buffer up by
 * its address and then by its first frame, and where that was nobody's by then
 * the frames were mapped like a device's registers, whoever had them next.  And
 * a free that came as the pages were being entered in the map gave them back in
 * the middle of that.
 *
 * The task has no thread and nothing in its map, so all that vm_region() can
 * find there is what this arm is about.
 *
 * ⚠️ In most boots the two do not meet.  1210-widen-a-buffer-mapped-late and
 * 1210-widen-a-buffer-dropped-as-it-is-mapped hold the mapping at each place,
 * for a task of the name given here.
 */
#define FREEING_ROUNDS	8
#define FREEING_NAME	"freed as it is mapped"

struct freeing {
	vm_address_t	kva;
	volatile int	go;
	kern_return_t	kr;
};

static void *
freeing_thread(void *arg)
{
	struct freeing	*f = arg;

	while (!f->go)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
	f->kr = device_dma_free(device_port, DEVICE_DMA_NO_BDF, f->kva,
				REGION_BYTES);
	return NULL;
}

/* Is anything mapped in `task'? */
static int
something_mapped(mach_port_t task)
{
	vm_address_t			at = 0;
	vm_size_t			size = 0;
	vm_region_basic_info_data_t	info;
	mach_msg_type_number_t		cnt = VM_REGION_BASIC_INFO_COUNT;
	mach_port_t			object = MACH_PORT_NULL;
	kern_return_t			kr;

	kr = vm_region(task, &at, &size, VM_REGION_BASIC_INFO,
		       (vm_region_info_t) &info, &cnt, &object);
	if (object != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), object);
	return kr == KERN_SUCCESS;
}

/* One buffer.  Zero when it was judged wrong, which is said here. */
static int
freed_as_it_is_mapped(mach_port_t task, unsigned *mapped, unsigned *refused)
{
	struct freeing	f = { 0, 0, KERN_FAILURE };
	vm_address_t	dma = 0, uva = 0;
	uint64_t	id = 0;
	kern_return_t	kr;
	pthread_t	th;
	int		left;

	/* The table is full of the others' (#535): nothing asked. */
	if (device_dma_alloc(device_port, DEVICE_DMA_NO_BDF, REGION_BYTES,
			     &f.kva, &dma, &id) != KERN_SUCCESS)
		return 1;
	if (pthread_create(&th, NULL, freeing_thread, &f) != 0) {
		(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF, f.kva,
				       REGION_BYTES);
		printf("dma_reclaim: [21] no thread to free a buffer with — "
		       "WRONG\n");
		return 0;
	}
	f.go = 1;
	kr = device_dma_map_user(device_port, f.kva, REGION_BYTES, task, &uva);
	(void) pthread_join(th, NULL);
	left = something_mapped(task);

	if (kr == KERN_SUCCESS)
		(*mapped)++;
	else
		(*refused)++;
	if (f.kr == KERN_SUCCESS && !left
	    && (kr == KERN_SUCCESS || kr == KERN_NO_ACCESS
		|| kr == KERN_INVALID_ADDRESS))
		return 1;
	printf("dma_reclaim: [21] a buffer freed (kr=%d) as it was mapped "
	       "(kr=%d) %s — WRONG (#1210)\n", (int)f.kr, (int)kr,
	       left ? "is mapped still" : "left nothing behind");
	return 0;
}

static void
buffers_freed_as_they_are_mapped(void)
{
	mach_port_t	task = MACH_PORT_NULL;
	unsigned	mapped = 0, refused = 0;
	kern_return_t	kr;
	int		round, ok = 1;

	kr = task_create(mach_task_self(), NULL, 0, FALSE, &task);
	if (kr == KERN_SUCCESS)
		kr = urmach_task_set_name(task, (char *)FREEING_NAME,
					  sizeof(FREEING_NAME));
	if (kr != KERN_SUCCESS || something_mapped(task)) {
		printf("dma_reclaim: [21] no task with nothing in its map "
		       "(kr=%d) — WRONG\n", (int)kr);
		ok = 0;
	}
	for (round = 0; ok && round < FREEING_ROUNDS; round++)
		ok = freed_as_it_is_mapped(task, &mapped, &refused);
	if (task != MACH_PORT_NULL) {
		(void) task_terminate(task);
		(void) mach_port_deallocate(mach_task_self(), task);
	}
	printf("dma_reclaim:     %u buffers were freed as they were mapped: %u "
	       "after and %u before (#1210)\n", mapped + refused, mapped,
	       refused);
	arm(21, "a buffer freed as it is mapped is mapped nowhere", ok);
}

/*
 * ── [22] A buffer at the address of one that has gone (#1210) ────────
 *
 * A call that allocates a buffer records it before it maps it, and undoes the
 * record where the mapping is refused.  In between the buffer can go by another
 * hand: its owner's task ends, or a thread of its owner frees it, by an address
 * that is not hard to guess.  And the address is given out again, so that what
 * is there when the call undoes its own can be another's.
 *
 * 🔴 The undoing went by the address, and took whatever was there.
 *
 * So a second thread allocates a buffer.  This one frees it by the address that
 * the last one of its size had, and allocates another, which is kept.  Whatever
 * the call has answered, the one that was kept is there at the end, to be freed
 * once.
 *
 * ⚠️ In most boots the call has mapped its buffer before the free, and undoes
 * nothing: 1210-widen-a-buffer-mapped-late holds it, for [21]'s task.
 */
struct allocating {
	mach_port_t	task;		/* that it maps the buffer into */
	volatile int	over;
	kern_return_t	kr;
	vm_address_t	kva;
};

static void *
allocating_thread(void *arg)
{
	struct allocating	*a = arg;
	vm_address_t		uva = 0, *list = NULL;
	mach_msg_type_number_t	cnt = 0;
	uint64_t		id = 0;

	a->kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF,
				    REGION_BYTES / 4096, a->task, &a->kva, &uva,
				    &list, &cnt, &id);
	if (list != NULL)
		(void) vm_deallocate(mach_task_self(), (vm_address_t)list,
				     cnt * sizeof(*list));
	a->over = 1;
	return NULL;
}

/* One call.  Zero when the buffer that was kept had gone, and that is said. */
static int
undone_beside_another(mach_port_t task, unsigned *beside)
{
	struct allocating	a = { task, 0, KERN_FAILURE, 0 };
	vm_address_t		at = 0, kept = 0, dma = 0;
	uint64_t		id = 0;
	kern_return_t		kr;
	pthread_t		th;

	/* The table is full of the others' (#535): nothing asked. */
	if (device_dma_alloc(device_port, DEVICE_DMA_NO_BDF, REGION_BYTES, &at,
			     &dma, &id) != KERN_SUCCESS)
		return 1;
	(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF, at,
			       REGION_BYTES);
	if (pthread_create(&th, NULL, allocating_thread, &a) != 0) {
		printf("dma_reclaim: [22] no thread to allocate a buffer with "
		       "— WRONG\n");
		return 0;
	}
	do {
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
		kr = device_dma_free(device_port, DEVICE_DMA_NO_BDF, at,
				     REGION_BYTES);
	} while (kr != KERN_SUCCESS && !a.over);
	if (kr == KERN_SUCCESS
	    && device_dma_alloc(device_port, DEVICE_DMA_NO_BDF, REGION_BYTES,
				&kept, &dma, &id) != KERN_SUCCESS)
		kept = 0;
	(void) pthread_join(th, NULL);

	if (kr != KERN_SUCCESS && a.kr == KERN_SUCCESS)	/* it was elsewhere */
		(void) device_dma_free(device_port, DEVICE_DMA_NO_BDF, a.kva,
				       REGION_BYTES);
	if (kr != KERN_SUCCESS || kept == 0)
		return 1;
	*beside += kept == at && a.kr != KERN_SUCCESS;
	kr = device_dma_free(device_port, DEVICE_DMA_NO_BDF, kept,
			     REGION_BYTES);
	if (kr == KERN_SUCCESS)
		return 1;
	printf("dma_reclaim: [22] a buffer at the address of one that had gone "
	       "was not there to be freed (kr=%d) after the call that had made "
	       "that one (kr=%d) — WRONG (#1210)\n", (int)kr, (int)a.kr);
	return 0;
}

static void
undone_beside_others(void)
{
	mach_port_t	task = MACH_PORT_NULL;
	unsigned	beside = 0;
	kern_return_t	kr;
	int		round, ok = 1;

	kr = task_create(mach_task_self(), NULL, 0, FALSE, &task);
	if (kr == KERN_SUCCESS)
		kr = urmach_task_set_name(task, (char *)FREEING_NAME,
					  sizeof(FREEING_NAME));
	if (kr != KERN_SUCCESS) {
		printf("dma_reclaim: [22] no task to map a buffer into (kr=%d) "
		       "— WRONG\n", (int)kr);
		ok = 0;
	}
	for (round = 0; ok && round < FREEING_ROUNDS; round++)
		ok = undone_beside_another(task, &beside);
	if (task != MACH_PORT_NULL) {
		(void) task_terminate(task);
		(void) mach_port_deallocate(mach_task_self(), task);
	}
	printf("dma_reclaim:     %d calls were allocating a buffer as it was "
	       "freed: %u undid theirs with another at its address (#1210)\n",
	       round, beside);
	arm(22, "a call that undoes its buffer leaves the one at its address",
	    ok);
}

static void
while_a_claim_ends(void)
{
	vm_address_t	kva = 0, first = 0;
	uint64_t	id = 0;
	kern_return_t	kr;
	int		in;

	/*
	 * What a new domain hands out first, and whether there is a domain at
	 * all: a claim of its own, a buffer, and the bridge asked about.  [7]
	 * may have left its claim standing, and a claim made over one only
	 * narrows it, so that one goes first.
	 */
	(void) cap_revoke(bridge_claim_cap);
	if (!claim_the_bridge()) {
		printf("dma_reclaim: [9] to [18] cannot run — WRONG\n");
		n_fail += 10;
		return;
	}
	kr = device_dma_alloc(device_port, BRIDGE_BDF, REGION_BYTES, &kva,
			      &first, &id);
	in = bridge_confined();
	if (kr == KERN_SUCCESS)
		(void) device_dma_free(device_port, BRIDGE_BDF, kva,
				       REGION_BYTES);
	(void) cap_revoke(bridge_claim_cap);

	if (kr != KERN_SUCCESS || in < 0) {
		printf("dma_reclaim: [9] to [12] cannot run: a buffer for 0:0.0 "
		       "kr=%d — WRONG\n", (int)kr);
		n_fail += 4;
	} else if (!in)
		printf("dma_reclaim: [9] to [12] NOT ASKED — nothing confines "
		       "0:0.0 here, so the end of its claim has no domain to "
		       "release (#610)\n");
	else {
		asked_as_it_ends(9, LATE_BUFFER,
				 "a buffer asked for as its claim ends");
		asked_as_it_ends(10, LATE_SG,
				 "a scatter-gather buffer, the same");
		asked_as_it_ends(11, LATE_PHYSICAL,
				 "physical addresses, the same");
		claimed_again_as_it_ends(first);
	}
	claimed_with_what_is_revoked();
	if (in > 0) {
		lent_until_a_deadline();
		claimed_again_without_dma();
		lent_as_it_ends(16, LATE_LENT_PAGE,
				"a lent page asked for as its claim ends");
		lent_as_it_ends(17, LATE_LENT_WHOLE,
				"a lent buffer asked for whole, the same");
		printf("dma_reclaim:     0:0.0, claimed by the task that died and "
		       "given no buffer, was left reaching %s (#610)\n",
		       bridge_left < 0 ? "what the kernel would not say"
		       : bridge_left == DEVICE_DMA_CLOSED ? "nothing"
		       : bridge_left == DEVICE_DMA_IN_DOMAIN
		       ? "what a domain has in it" : "all of memory");
		arm(18, "a device claimed and given nothing reaches nothing",
		    bridge_left == DEVICE_DMA_CLOSED);
	} else
		printf("dma_reclaim: [14] to [18] NOT ASKED — nothing confines "
		       "0:0.0 here, so nothing is mapped for it (#610)\n");
}

/*
 * ── Waiting for the holder, without holding the boot up (#513) ───────
 *
 * 🔴 TWO EDGES, AND BOTH ARE NEEDED.  The name appearing says the holder has
 * taken everything it is going to take -- it puts the name up last -- so the
 * checker cannot get in front of it.  The name going DEAD says the holder's
 * task is gone, which is the kernel's statement and not an inference from a
 * timer.
 *
 * 🔑 And a dead name arrives only after device_master_task_terminating() has
 * run, because that hook is called from task_terminate() above
 * ipc_task_terminate() -- the call that makes the port dead.  So by the time
 * this returns, the regions and the claim are already back, with no handshake
 * between the two programs at all.
 *
 * 🔴 ON FACTS, NOT ON COUNTS (#1110).  Both edges were 500 waits of 10 ms,
 * and under KVM at one processor the holder, still claiming the bridge
 * through the HAL and cap_server, outlasted the second in 25 of 165 boots:
 * this said "no holder ever came and went" of a holder that died a little
 * later, and the boot passed.  The name is waited for on its check-in
 * (netname_wait(), #696), and the death on the kernel's dead-name
 * notification, which comes at once for a port already dead (sync, as
 * cap_server's watches ask it, #983).  A holder that never comes, or never
 * dies, leaves this waiting, and run-x86_64.sh, which pairs this program's
 * start -- said before this is called -- with its count, says it never
 * answered; a wait that cannot be made says WRONG here.
 */
static int
wait_for_the_holder_to_go(mach_port_t *keep)
{
	mach_port_t	p = MACH_PORT_NULL;
	mach_port_t	mine = MACH_PORT_NULL;
	mach_port_t	sig = MACH_PORT_NULL;
	mach_port_t	death = MACH_PORT_NULL, previous = MACH_PORT_NULL;
	kern_return_t	kr;
	struct {
		mach_dead_name_notification_t	n;
		char					space[64];	/* a trailer */
	} dn;

	/*
	 * ⚠️ The receive right is handed back rather than dropped here (#530).
	 * The holder sends the size of the table it took down this same port on
	 * its way out, and that message has to survive the rendezvous that
	 * carried it.
	 */
	*keep = MACH_PORT_NULL;
	/* The death's WRONG line reads it whichever step failed first. */
	memset(&dn, 0, sizeof(dn));

	/*
	 * Find the holder while it is still alive -- it is waiting for us and
	 * will not begin until it sees our own name below.
	 */
	kr = netname_wait(name_server_port, HOLDER_NAME, &p);
	if (kr != KERN_SUCCESS || p == MACH_PORT_NULL) {
		printf("dma_reclaim: WRONG — the holder's name could not be "
		       "waited for (kr=%d) (#1110)\n", (int)kr);
		return 0;
	}

	/*
	 * 🔑 AND NOW TELL IT TO GO.  The right on `p' is already in this task's
	 * space, so from here the holder may die whenever it likes: a dead name
	 * is dead HERE, and the name server dropping its entry -- which it does
	 * as soon as the port dies -- cannot take the observation away.
	 */
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &mine) != KERN_SUCCESS) {
		printf("dma_reclaim: WRONG — no port to check in with "
		       "(#1110)\n");
		return 0;
	}

	/* #744: the name server refuses a null signature. */
	if (urmach_netname_signature(&sig) != KERN_SUCCESS
	    || netname_check_in(name_server_port, CHECKER_NAME, sig,
				mine) != NETNAME_SUCCESS) {
		printf("dma_reclaim: WRONG — \"%s\" could not be checked "
		       "in (#1110)\n", CHECKER_NAME);
		return 0;
	}

	*keep = mine;

	/* #599 [6]: the holder's offer, while the holder is alive. */
	{
		struct victim_rcv offer;

		if (victim_receive(mine, VICTIM_MSG_ID, &offer)) {
			if (offer.msg.kva != 0) {
				victim_kr = device_dma_free(device_port,
							    DEVICE_DMA_NO_BDF,
							    offer.msg.kva,
							    REGION_BYTES);
				victim_ran = 1;
			}
			/*
			 * #599 [8]: and a capability issued to the holder is
			 * not this task's to revoke.
			 */
			if (offer.msg.cap_id != 0) {
				revoke_kr = cap_revoke(offer.msg.cap_id);
				revoke_ran = 1;
			}
			victim_send(p, VICTIM_ACK_ID, offer.msg.kva, victim_kr, 0);
		}
	}

	/*
	 * #1110: the holder's death, on the kernel's word.  The request asks
	 * for the notification at once if the port is dead already, and the
	 * notification adds a reference to the dead name, which
	 * mach_port_destroy() takes back with the look-up's.
	 */
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&death);
	if (kr == KERN_SUCCESS)
		kr = mach_port_request_notification(mach_task_self(), p,
							    MACH_NOTIFY_DEAD_NAME, TRUE,
							    death,
							    MACH_MSG_TYPE_MAKE_SEND_ONCE,
							    &previous);
	if (kr == KERN_SUCCESS) {
		if (MACH_PORT_VALID(previous))
			(void) mach_port_deallocate(mach_task_self(), previous);
		kr = mach_msg(&dn.n.not_header, MACH_RCV_MSG, 0, sizeof(dn),
			      death, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	}
	if (death != MACH_PORT_NULL)
		(void) mach_port_mod_refs(mach_task_self(), death,
						 MACH_PORT_RIGHT_RECEIVE, -1);
	if (kr != KERN_SUCCESS
	    || dn.n.not_header.msgh_id != MACH_NOTIFY_DEAD_NAME
	    || !urmach_notification_from_kernel(&dn.n.not_header)) {
		printf("dma_reclaim: WRONG — the holder's death could not be "
		       "waited for (kr=%d, id %d) (#1110)\n", (int)kr,
		       (int)dn.n.not_header.msgh_id);
		(void) mach_port_deallocate(mach_task_self(), p);
		return 0;
	}
	(void) mach_port_destroy(mach_task_self(), p);
	return 1;
}

/* Strictly increasing, and therefore also all distinct. */
static int
ids_are_monotonic(const uint64_t *id, unsigned n)
{
	unsigned i;

	for (i = 1; i < n; i++)
		if (id[i] <= id[i - 1])
			return 0;

	return 1;
}

int
main(int argc, char **argv)
{
	vm_address_t	kva[MAX_TRIES];
	uint64_t	id[MAX_TRIES];
	unsigned	n, n2, waited;
	unsigned	held = 0, total = 0, in_use = 0, free_then = 0;
	unsigned	reclaimed = 0, freed = 0;
	int		was_bound = 0;		/* by the holder (#1124) */
	const char	*role;
	kern_return_t	kr;
	mach_port_t	host_port, wired, paged, security;
	mach_port_t	from_holder = MACH_PORT_NULL;
	mach_port_t	sig = MACH_PORT_NULL;

	kr = bootstrap_ports(bootstrap_port, &host_port, &device_port,
			     &wired, &paged, &security);
	if (kr != KERN_SUCCESS)
		_exit(1);	/* no console yet -- nothing to say it with */

	printf_init(device_port);

	role = (argc > 1 && argv[1] != 0) ? argv[1] : "holder";

	if (strcmp(role, "check") != 0) {
		mach_port_t	peer = MACH_PORT_NULL;
		int		claimed, bound = 0;

		/*
		 * 🔴 THE NAME GOES UP FIRST, AND THEN IT WAITS.  Registering
		 * after taking everything is what a one-sided handshake would
		 * do, and it loses the race it exists to settle: the checker
		 * has to be holding a right on this port BEFORE this task dies,
		 * or there is nothing for it to watch die.
		 */
		if (mach_port_allocate(mach_task_self(),
				       MACH_PORT_RIGHT_RECEIVE, &holder_port)
		    != KERN_SUCCESS) {
			printf("dma_reclaim: WRONG — no port to register \"%s\" "
			       "with (#1110)\n", HOLDER_NAME);
			die();
		}

		if (urmach_netname_signature(&sig) != KERN_SUCCESS
		    || netname_check_in(name_server_port, HOLDER_NAME,
					sig, holder_port)
		    != NETNAME_SUCCESS) {
			printf("dma_reclaim: WRONG — could not register \"%s\"\n",
			       HOLDER_NAME);
			die();
		}

		/* #1110: on the checker's check-in, not on a count. */
		kr = netname_wait(name_server_port, CHECKER_NAME, &peer);
		if (kr != KERN_SUCCESS || peer == MACH_PORT_NULL) {
			printf("dma_reclaim: WRONG — the checker's name could not "
			       "be waited for (kr=%d), taking nothing (#1110)\n",
			       (int)kr);
			die();
		}

		/* #599 [6]: one of this task's regions, offered and taken
		 * back.  After the rendezvous, before the table. */
		{
			vm_address_t	vkva = 0;
			uint64_t	vid = 0;
			struct victim_rcv ack;
			struct uros_cap	vtok;

			memset(&vtok, 0, sizeof(vtok));
			if (take_one(&vkva, &vid)) {
				/* [8]: a capability of this task's, offered
				 * for the checker to try to revoke. */
				(void) cap_request(RESOURCE_DMA_BUFFER, vid,
						   CAP_OP_DMA_DEVICE_READ, 0,
						   &vtok);
				victim_send(peer, VICTIM_MSG_ID, vkva, 0, vtok.cap_id);
				if (!victim_receive(holder_port, VICTIM_ACK_ID,
						    &ack))
					printf("dma_reclaim: the checker never "
					       "answered the offer\n");
				printf("dma_reclaim: the holder frees the "
				       "region it offered, as its owner "
				       "(kr=%d)\n",
				       (int)device_dma_free(device_port,
						DEVICE_DMA_NO_BDF, vkva,
						REGION_BYTES));
			} else {
				/* Offered empty, so the checker's first
				 * message is always the offer. */
				victim_send(peer, VICTIM_MSG_ID, 0, 0, 0);
				(void) victim_receive(holder_port,
						      VICTIM_ACK_ID, &ack);
				printf("dma_reclaim: no region to offer the "
				       "checker\n");
			}
		}

		printf("dma_reclaim: the checker is watching; taking "
		       "everything now\n");

		/*
		 * The fixture, not a test.  What it took is SENT to the
		 * checker, not merely printed (#530): the checker cannot
		 * measure the table's size for itself -- that number is
		 * private to device_master.c -- so without this the arms
		 * downstream have nothing to compare their own count against,
		 * and thirteen of sixteen reads as a pass.
		 */
		n = fill_table(kva, id, MAX_TRIES);

		printf("\n=== DMA reclaim (#513): the task that dies ===\n");

		/*
		 * The device half.  A failure at any step is reported and the
		 * program carries on: the buffer arms below do not depend on
		 * it, and half a fixture is better than a boot that stops.
		 */
		claimed = become_a_driver() && claim_the_bridge();
		if (claimed) {
			unsigned int	state = (unsigned int)-1;
			kern_return_t	rkr;

			printf("dma_reclaim: reporting the bind to the HAL\n");

			rkr = hal_report_probe(hal_port, 0, 0, 0, driver_port,
					       HAL_DEV_BOUND);
			/* As [4] reads it, once this task has gone. */
			bound = rkr == KERN_SUCCESS
			    && hal_get_device_state(hal_port, 0, 0, 0, &state)
			       == KERN_SUCCESS && state == HAL_DEV_BOUND;
			printf("dma_reclaim: the holder holds 0:0.0 and told the "
			       "HAL so (kr=%d), which has it as %s — it is "
			       "about to die still holding it\n", (int)rkr,
			       bound ? "bound" : "not bound");
		}

		tell_the_checker(peer, n, bound);
		(void) mach_port_deallocate(mach_task_self(), peer);

		/* not judged here (#839) */
		printf("dma_reclaim: the holder took %u region%s (ids %llu..%llu) "
		       "and is dying WITHOUT freeing them\n",
		       n, n == 1 ? "" : "s",
		       (unsigned long long)(n ? id[0] : 0),
		       (unsigned long long)(n ? id[n - 1] : 0));

		/*
		 * 🔴 RELEASE bootstrap ONLY NOW.  Its `-w' wait is what keeps
		 * the checker from being created while this table is still
		 * being filled -- which would let the checker take slots the
		 * holder was supposed to be holding, and measure the two tasks
		 * racing instead of the kernel reclaiming.
		 */
		printf("dma_reclaim: dying now\n");
		if (claimed)
			claim_as_it_dies();			/* #1210 */
		die();
	}

	printf("\n=== DMA reclaim (#513): the task that comes after ===\n");

	/*
	 * ⚠️ `started' and `N of M arms passed' are what run-x86_64.sh pairs to
	 * decide this program answered at all.  🔑 Only the CHECKER says them:
	 * the holder has no arms, and a `started' with nothing to finish it would
	 * make every boot look like a run that ended early.
	 *
	 * 🔴 SAID BEFORE THE WAITS, NOT AFTER THEM.  The holder's name and its
	 * death are facts, waited for until they come, with no bound of their own
	 * (#1110); this pair is their bound.  A checker still waiting when the run
	 * ends started and never answered, and run-x86_64.sh fails the boot for
	 * it.  Said after the waits, as it was, a holder that never died -- the
	 * class this program exists for -- left no line at all, and the boot
	 * passed (#1106's review).
	 */
	printf("dma_reclaim: started\n");

	if (!wait_for_the_holder_to_go(&from_holder)) {
		printf("dma_reclaim: WRONG — the reclaim was not measured: the "
		       "holder could not be waited for (#1110)\n");
		/*
		 * The reclaim's arms, [1] to [5] and [7], cannot be asked: each
		 * a failure.  [6] and [8] may have been asked on the way, and
		 * say how they answered.
		 */
		n_fail += 6;
		judge_six_and_eight();
		printf("dma_reclaim: %d of %d arms passed%s\n", n_pass,
		       n_pass + n_fail, n_fail == 0 ? "" : " -- WRONG");
		die();
	}

	bridge_left = bridge_reaches();		/* #610 [18] */

	/*
	 * 🔴 THE ARM, AND IT USED TO BE THE WRONG HALF OF IT (#530).
	 *
	 * This task was not created until the holder had filled the table and
	 * said so, and the holder frees nothing.  So room appearing here has
	 * exactly one possible cause: the holder died and the kernel took its
	 * regions back.  That was the whole test -- **room**, not the regions.
	 *
	 * 🔥 At `-smp 4' the checker was getting thirteen of the sixteen the
	 * holder had taken and reporting five arms out of five.  The count was
	 * printed on the next line and compared with nothing.
	 *
	 * So the arm is now `all of them', against the number the holder sends
	 * down the rendezvous it already had.  And when they are not all there
	 * at once the two explanations -- still arriving, or gone -- are made
	 * to predict different things: freeing and refilling after a bounded
	 * wait separates a reclaim that had not finished from one that lost
	 * something.
	 */
	if (!wait_for_room(&waited)) {
		arm(1, "a dead task's DMA regions are all given back", 0);
		/*
		 * ⚠️ Said rather than skipped.  The remaining arms need a
		 * region to work with, so on a kernel without the reclaim they
		 * cannot run -- and a suite that silently printed fewer lines
		 * would be reporting a smaller failure than it found.
		 */
		printf("dma_reclaim:     waited %u ms and the table is still "
		       "the dead task's\n", waited);
		printf("dma_reclaim: [2] and [3] cannot run — WRONG\n");
		n_fail += 2;
		/* [6] and [8] were asked on the way: said, not dropped. */
		judge_six_and_eight();
		printf("dma_reclaim: %d of %d arms passed%s\n",
		       n_pass, n_pass + n_fail, n_fail == 0 ? "" : " -- WRONG");
		die();
	}

	/*
	 * 🔴 HOW MANY THERE WERE TO GET, ASKED BEFORE TAKING ANY (#530).
	 *
	 * The table is SHARED.  This program used to fill it and treat the
	 * count as the whole table, so any other task holding a region made the
	 * count short -- and short was read as the reclaim having lost
	 * something.  At `-smp 4' it read thirteen of sixteen while the kernel
	 * had given back all sixteen and said so, one printed line per region.
	 *
	 * 🔑 The count that means something is not how many this task got, it
	 * is how many were free to get.  With `in_use' the shortfall stops
	 * being a mystery and becomes arithmetic.
	 */
	if (device_dma_table(device_port, &total, &in_use, &reclaimed, &freed)
	    != KERN_SUCCESS) {
		printf("dma_reclaim:     the kernel would not say how big the "
		       "table is, so the count below is a share and not a "
		       "measurement\n");
		total = 0;
		in_use = 0;
		reclaimed = 0;
		freed = 0;
	}

	n = fill_table(kva, id, MAX_TRIES);

	if (!hear_from_the_holder(from_holder, &held, &was_bound))
		printf("dma_reclaim:     the holder never said how many it "
		       "took, so this run can report room and nothing more\n");

	free_then = (total > in_use) ? total - in_use : 0;

	printf("dma_reclaim:     room after %u ms; the holder took %u, the "
	       "kernel took back %u, %u of the %u slots were held by somebody "
	       "else, and this task got %u of the %u that were free\n",
	       waited, held, reclaimed, in_use, total, n,
	       free_then);

	/*
	 * 🔴 THE ARM IS THE KERNEL'S COUNT, AND NOTHING THIS TASK MANAGED TO
	 * ALLOCATE.
	 *
	 * Two earlier versions of this arm were wrong in the same way and it
	 * is worth writing down, because both looked right:
	 *
	 *   `the whole table' -- the table is SHARED, so a slot another task
	 *   legitimately holds and a slot that was never given back look
	 *   identical from here.  Thirteen of sixteen read as a defect for
	 *   months while the kernel was giving back all sixteen.
	 *
	 *   `every slot that was free' -- and then in_use was read as if it
	 *   were a reservation, which the comment beside device_dma_table()
	 *   says in as many words that it is not.  Anything may allocate
	 *   between that answer and the end of the fill, and at -smp 4
	 *   something does: ten taken of eleven free, and the arm failed for
	 *   the table doing exactly what it is for.
	 *
	 * 🔑 What is being tested is what the KERNEL did, so the number has to
	 * come from the kernel.  It is the only side that knows which slots
	 * belonged to the dead task.  `at least as many as the holder held'
	 * rather than `exactly': the count is for the whole boot, and any
	 * other task that died holding a region is entitled to be in it.
	 */
	arm(1, "a dead task's regions are all taken back",
	    held != 0 && reclaimed >= held);

	/*
	 * ⚠️ Reported and NOT armed.  This is the number the shared table makes
	 * meaningless as a verdict, and it stays in the log because it is what
	 * explains a short count to whoever reads one.
	 */
	if (total != 0 && n < free_then)
		printf("dma_reclaim:     %u of the %u free slots went to "
		       "somebody else while this task was filling — the table "
		       "is shared and that is not a defect\n",
		       free_then - n, free_then);

	/*
	 * 🔑 THE SLOTS ARE REUSED AND THE NAMES ARE NOT, which is the property
	 * device_master.c calls "the whole of its safety": a region id that
	 * came round again would inherit every capability ever issued against
	 * the buffer that used to hold it.  The reclaim is exactly the event
	 * that could have got this wrong, because it is the one that frees
	 * slots without anybody asking.
	 *
	 * ⚠️ `id[0] > n' is the cross-task half and it does not need to know
	 * what the holder took: it took a whole table, so the counter has
	 * advanced by at least that many before the first id seen here.
	 */
	arm(2, "the recycled slots did not recycle their ids",
	    ids_are_monotonic(id, n) && id[0] > (uint64_t)n);
	printf("dma_reclaim:     ids %llu..%llu\n",
	       (unsigned long long)id[0], (unsigned long long)id[n - 1]);

	/*
	 * The control group.  If this is green and [1] is red, the table and
	 * its free path are working and the defect is in the death hook alone
	 * -- which is a different finding from "DMA allocation is broken", and
	 * the two are otherwise indistinguishable from one refused call.
	 *
	 * 🔴 AND IT IS THE KERNEL'S COUNT, for the reason arm [1] is (#530).
	 * This used to free n regions, refill, and require n back -- on a
	 * SHARED table, where somebody else's allocation and a slot that never
	 * came back are the same observation from here.  It failed in two
	 * boots out of twenty at -smp 4 for the table being shared, which is
	 * not a defect, and the failure was being read as the control doing
	 * its job.
	 *
	 * 🔴🔴 AND THEN IT MADE THE SAME MISTAKE ONE LINE LOWER (#535).  Taking
	 * the count from the kernel fixed the numerator and left the
	 * comparison exact: `released == freed' on a counter that is GLOBAL,
	 * so any other task freeing a region in the same window makes the
	 * kernel's delta larger than this task's count.  `freed 16, the kernel
	 * says it released 18' -- and the paragraph above, claiming the shared
	 * table had been accounted for, is what made it read as settled.
	 *
	 * 🔑 So the predicate is arm [1]'s: AT LEAST as many as this task
	 * freed, never exactly.
	 *
	 * ⚠️ And `n2' -- how many could be taken again -- is NOT added to it,
	 * however much it looks like the missing strength.  That is the first
	 * version of this arm word for word: on a shared table another task
	 * may take a slot between the free and the refill, and requiring n
	 * back would fail for the table doing what it is for.  The refill is
	 * reported and stays unarmed for the same reason it always did.
	 *
	 * ⚠️ It went unseen until a per-task bound on the table (#535) left
	 * other tasks holding regions during this window.  While one task
	 * could take every slot, nobody else had anything to free here.
	 *
	 * ⚠️ The refill still happens, because the arms after this one need a
	 * full table; what changed is that its count is reported and not
	 * armed.
	 */
	{
		unsigned before = 0, after = 0, ignore = 0;

		(void) device_dma_table(device_port, &ignore, &ignore,
					&ignore, &before);
		free_table(kva, n);
		(void) device_dma_table(device_port, &ignore, &ignore,
					&ignore, &after);

		n2 = fill_table(kva, id, MAX_TRIES);

		printf("dma_reclaim:     freed %u, the kernel says it released "
		       "%u, and %u of them could be taken again\n",
		       n, after - before, n2);

		arm(3, "control: an explicit free gives every slot back",
		    after - before >= n);
	}
	free_table(kva, n2);

	/*
	 * ── The device half, which is the other thing a dead driver held ──
	 *
	 * 🔴 THE HOLDER SAYS THAT IT HELD IT, AND BOTH ARMS LEAN ON THAT.  "The
	 * HAL says 0:0.0 is unclaimed" is also what it says about a device
	 * nobody ever bound, and the kernel gives a device that nobody holds to
	 * whoever asks: on their own the two readings prove nothing.  What
	 * makes them evidence is that the holder read BOUND before it died, by
	 * the call [4] makes, and sent it down the rendezvous with the number
	 * of its buffers.  It was a line of the HAL's in the log, which nothing
	 * read: a holder that had died without the bridge passed both (#1124).
	 */
	if (!was_bound)
		printf("dma_reclaim:     the holder did not say that it had "
		       "0:0.0 bound as it died, so [4] and [5] cannot say that "
		       "it was let go (#1124)\n");
	if (become_a_driver()) {
		unsigned int state = (unsigned int)-1;
		struct reclaim_wait w;

		/*
		 * ⚠️ WAITED FOR, not read once.  The HAL learns of the death
		 * from a dead-name notification, which is a message it handles
		 * when it gets to it -- so a single read here is a race with
		 * the HAL's own message loop, and it passed by luck the first
		 * time it was run.  Bounded, so a HAL that never releases the
		 * device fails the arm instead of hanging the boot.
		 */
		for (reclaim_wait_start(&w); !reclaim_wait_over(&w);
		     reclaim_wait_pause(&w)) {
			if (hal_get_device_state(hal_port, 0, 0, 0, &state)
			    == KERN_SUCCESS && state == HAL_DEV_UNCLAIMED)
				break;
		}

		arm(4, "the HAL released the dead driver's device",
		    was_bound && state == HAL_DEV_UNCLAIMED);
		if (state == HAL_DEV_UNCLAIMED)
			the_hal_takes_nobodys_word();
		else
			printf("dma_reclaim: [23] NOT ASKED — 0:0.0 is "
			       "somebody's\n");
		no_device_has_faults();

		/*
		 * 🔴 [5] IS THREE OBSERVATIONS AND THE FIRST ONE IS THE POINT.
		 *
		 * ⚠️ "Claiming it works" does NOT discriminate, and the
		 * ablation said so: with the release removed the arm still
		 * passed.  ds_master_device_claim answers SUCCESS when the
		 * existing entry's task is the caller -- and the dead holder's
		 * task_t was recycled into this one, so the stale entry
		 * compared EQUAL.  The arm was passing by demonstrating the
		 * defect it was written to catch.
		 *
		 * So ask the question a false match cannot answer the same
		 * way.  check_claim() refuses a DMA buffer for a device this
		 * task does not hold, and refuses one for an UNCLAIMED device
		 * too, so before claiming:
		 *
		 *	released    no entry     -> refused
		 *	inherited   entry == me  -> granted
		 *
		 * Then the claim, and then a buffer the claim makes allowed.
		 * A refusal that turns into a grant across one claim is a
		 * transition this task caused, and neither half alone is.
		 *
		 * #1210: and the holder died inside another claim of it, which
		 * must have come to nothing (claim_as_it_dies()).
		 */
		vm_address_t	kva = 0, dma = 0;
		uint64_t	rid = 0;
		kern_return_t	kr_before, kr_after;
		int		claimed;

		/*
		 * ⚠️ WHICH refusal, not whether there was one.  This used to
		 * read any failure of device_dma_alloc as "refused for want of
		 * a claim" -- and that call also fails for want of a SLOT,
		 * because the region table is shared and finite.  One boot in
		 * twenty at -smp 4 reported "after: refused" with the claim
		 * taken, which is the table being full and not the kernel
		 * withholding the device.
		 *
		 * 🔑 The two answers are already distinct: KERN_NO_ACCESS is
		 * check_claim() refusing, KERN_NO_SPACE is the table.
		 * Reading a coarse answer as a fine one is the mistake this
		 * whole test has been rebuilt to stop making.
		 */
		kr_before = device_dma_alloc(device_port, BRIDGE_BDF,
					     REGION_BYTES, &kva, &dma, &rid);
		if (kr_before == KERN_SUCCESS)
			(void) device_dma_free(device_port, BRIDGE_BDF, kva,
					       REGION_BYTES);

		claimed = claim_the_bridge();

		kr_after = device_dma_alloc(device_port, BRIDGE_BDF,
					    REGION_BYTES, &kva, &dma, &rid);
		if (kr_after == KERN_SUCCESS)
			(void) device_dma_free(device_port, BRIDGE_BDF, kva,
					       REGION_BYTES);

		printf("dma_reclaim:     0:0.0 before the claim: kr=%d; "
		       "claim: %s; after: kr=%d\n",
		       (int)kr_before, claimed ? "taken" : "refused",
		       (int)kr_after);

		if ((kr_before != KERN_NO_ACCESS && kr_before != KERN_SUCCESS)
		    || (kr_after != KERN_SUCCESS
			&& kr_after != KERN_NO_ACCESS))
			printf("dma_reclaim: [5] the kernel let go — NOT "
			       "ASKED: a buffer was refused for something "
			       "other than the claim, and this arm is about "
			       "the claim\n");
		else
			arm(5, "the kernel let go, and this task had not "
			       "inherited it",
			    was_bound && kr_before == KERN_NO_ACCESS && claimed
			    && kr_after == KERN_SUCCESS);

		/* #599 [7]: while the claim is held. */
		if (claimed) {
			the_hal_keeps_what_it_was_told();
			a_claim_takes_its_grants();
			while_a_claim_ends();		/* #610: [9] to [18] */
		} else {
			printf("dma_reclaim: [7] a claim takes its grants — "
			       "NOT ASKED, the bridge was not claimed\n");
			printf("dma_reclaim: [9] to [18] NOT ASKED — nor was it "
			       "to be claimed again (#610)\n");
			printf("dma_reclaim: [24] and [25] NOT ASKED — nor to be "
			       "said bound\n");
		}
	} else {
		printf("dma_reclaim: [4] and [5] cannot run: no HAL — "
		       "WRONG\n");
		n_fail += 2;
	}
	its_own_slots_are_its_own();			/* #610: [19] */
	mapped_into_tasks_that_end();			/* #1210: [20] */
	buffers_freed_as_they_are_mapped();		/* #1210: [21] */
	undone_beside_others();				/* #1210: [22] */

	judge_six_and_eight();

	printf("dma_reclaim: %d of %d arms passed%s\n", n_pass, n_pass + n_fail,
	       n_fail == 0 ? "" : " -- WRONG");
	die();
	return 0;			/* not reached */
}
