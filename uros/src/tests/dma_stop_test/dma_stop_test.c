/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * dma_stop_test -- a device whose claim has ended writes no memory, whatever it
 * had been told to write (#619).
 *
 * A driver tells its device where to write, and the device writes there later,
 * by itself.  A driver that loses its device in the meantime, its capability
 * revoked or the driver dead, has taken nothing back from it: with an engine its
 * domain goes, and without one the kernel has to stop the device.
 *
 * It needs QEMU's edu (run-x86_64.sh's --edu), which moves the bytes 100 ms after
 * it is told to, by its own clock: time to lose it in the middle.  Elsewhere it
 * says NOT ASKED.  Its list is its own, stop.conf, where nothing else runs that
 * could hold the processor for those 100 ms.
 *
 * The same binary is several tasks, by argv[1]:
 *
 *	driver N	checks in under a name, waits for an order, claims the
 *			device, starts a transfer and dies
 *	check		gives the orders, and asks
 *
 *   [1] a transfer that is let go to its end arrives, every byte of it: what the
 *       ones below would show;
 *   [2] the capability behind the claim is revoked with a transfer under way, and
 *       none of it arrives;
 *   [3] the driver dies with one under way into a buffer that another task lent
 *       it, and none of it arrives;
 *   [4] or into a buffer of its own, whose page goes to this task as soon as the
 *       kernel has it back: what this task writes there stays.  Asked where a
 *       driver is told where its pages are, which is where no engine isolates;
 *   [5] and such a driver dies as its capability is being revoked, so that its
 *       claim ends on one processor and its buffers go back on another: the same
 *       is asked of its page;
 *   [6] and whoever claims the device next has its transfer.  Where no engine
 *       isolates, the device was found stopped;
 *   [7] a capability that does not trust its driver with a device which nothing
 *       confines (CAP_OP_PCI_UNCONFINED) has it where an engine isolates it,
 *       and nowhere else.
 *
 * And of a page that another task lent, the device being this task's (#1196):
 *
 *   [8] its owner frees it with a transfer under way into it, and this task has
 *       given no port to be asked at: the page is nobody's until the claim is
 *       over;
 *   [9] with a port given, this task is asked, once the page is freed, and
 *       it is nobody's until this task has said that the device is done with
 *       it, which its owner cannot say for it;
 *  [10] nor when its owner has withdrawn the capability before it frees it;
 *  [11] pages that wait count in their owner's share of the kernel's table,
 *       so one that lets go of many is refused another, at once, until this
 *       task has answered for them, each by its name;
 *  [12] a port given when a page waits already is rung at once;
 *  [13] and a page is nobody's until then when its owner dies, too.
 *
 * And of how far a device reaches (#417):
 *
 *  [14] a list of pages asked for a device that was said to reach less than
 *       the machine has lies below that, every page of it;
 *  [15] a page lent to it that lies past that is refused it, and the kernel
 *       carries its bytes to and from this task's memory instead: as far as the
 *       capability allows, within the page, and no more once the capability is
 *       revoked or the page freed.
 *
 * And of a driver that dies in the middle of a call (#1210):
 *
 *  [16] one as [4]'s has a thread that turns the device's bus mastering on,
 *       again and again, and dies: a call of that thread's which goes on after
 *       the kernel has stopped the device does not turn it on.  Asked where
 *       [4] is.
 *
 * And of a device said to take physical addresses, where there is an engine: that
 * may be one that goes round it, and is treated as if it did (#1216).  This one
 * goes through it, so it is the kernel's part that is seen here, and not what a
 * device that nobody stopped would write:
 *
 *  [17] it reads and writes at those addresses, and the end of its claim turns its
 *       bus mastering off;
 *  [18] a page lent to it and freed with a transfer under way is nobody's until
 *       this task has said that the device is done with it;
 *  [19] nor when its owner has withdrawn the capability before;
 *  [20] nor when its owner dies;
 *  [21] a page whose capability was withdrawn is out of its reach, and in it again
 *       by another;
 *  [22] a driver that is not trusted with what nothing confines may not say it;
 *  [25] and [24] is asked of it, too.
 *
 * And of a buffer lent as a whole, for a driver that keeps where it is (#965):
 *
 *  [23] its pages are said all at once, in order, each where asking for it alone
 *       says that it is;
 *  [24] and one freed after that, none of whose pages was asked for alone, is
 *       nobody's until this task has said that the device is done with it.
 *
 * But for [11] this task looks for the page among those the kernel gives out,
 * while the device writes in it and again when it may be had, and it has to be
 * had then: what is never found shows nothing by not being found.  Where an
 * engine isolates the device the page may be had at once, the device being kept
 * from it, and what this task writes there stays.
 *
 * ⚠️ TOO LATE IS NO ANSWER.  A claim that ended after the 100 ms had nothing left
 * to stop, and what had arrived by then was the driver's to write.  So each is
 * timed, from before the device is told to when the kernel says that it is over
 * -- the revocation answered, the driver's name dead, the page given to another
 * -- and asked again when that took too long, by another driver where the first
 * has died; after the last one it says NOT ASKED.
 *
 * ⚠️ And in most boots [16]'s call is over before the device is stopped, having
 * changed nothing: 1210-widen-turned-on-after-the-stop holds it, for a task of
 * the name that the driver takes.
 */

#include <mach.h>
#include <mach/bootstrap.h>		/* bootstrap_ports() */
#include <mach/mach_traps.h>		/* mach_reply_port() */
#include <mach/cap_types.h>
#include <mach/message.h>
#include <mach/notify.h>
#include <mach/thread_switch.h>
#include <mach_init.h>			/* name_server_port */
#include <device/device_types.h>	/* DEVICE_DMA_UNCONFINED */
#include <device/pci.h>
#include <sys/timers.h>			/* getclock() */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <servers/netname.h>
#include <servers/netname_wait.h>

#include <libcap.h>
#include <pthread.h>

#include "hal_server.h"			/* struct hal_device_info */
#include "hal.h"			/* hal_list_devices */
#include "device_master.h"

#define EDU_VENDOR_DEVICE	0x11E81234u
#define DRIVERS_AN_ARM		3		/* stop.conf's, 1 to 12; and lenders, 1 to 6 */
#define DRIVER_NAME		"dma_stop_driver_%d"
#define LENDER_NAME		"dma_stop_lender_%d"
#define ORDER_MSG_ID		619
#define TOLD_MSG_ID		620
#define UNTRUSTED		(CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP)
#define OPS			(UNTRUSTED | CAP_OP_PCI_UNCONFINED)

/* edu's registers (docs/specs/edu.rst in QEMU 11.1.3), and its own buffer. */
#define EDU_DMA_SRC		0x80u
#define EDU_DMA_DST		0x88u
#define EDU_DMA_COUNT		0x90u
#define EDU_DMA_CMD		0x98u
#define EDU_DMA_RUN		0x1u
#define EDU_DMA_TO_RAM		0x2u
#define EDU_BUF			0x40000u

#define PAGE			4096u
#define IN_TIME_MS		90	/* of the device's 100 */
#define LONG_AFTER_MS		600	/* and what it had to send has been sent */
#define TRIES			10	/* of [2], whose driver lives */
#define HUNT_PAGES		64	/* at a time, and */
#define HUNT_TIMES		8	/* so many, before they go back */
#define COVER_PAGES		4
#define COMES_BACK_MS		1000	/* a page that nobody is waited for */
#define MORE_THAN_A_SHARE	40	/* of the 64 slots the table has */
#define LIST_PAGES		8	/* [14]'s, a list no longer than a run is likely */
#define WHOLE_PAGES		3	/* [23]'s and [24]'s */

/* What a page holds, by whose it is: no two alike in more than a few bytes. */
enum { DEVICES = 0x5A, MINE = 0xC3, AGAIN = 0x17 };

/* What a driver is told to do before it dies: `tok' in the order is its leave to
 * write the lent page, or the capability it claims the device with. */
enum { INTO_A_LENT_PAGE = 1, INTO_ITS_OWN = 2, AS_IT_IS_REVOKED = 3,
       AS_IT_TURNS_IT_ON = 8 };
#define DIES_AFTER_MS		30	/* the third: the revocation has begun */
#define ENDING_NAME		"ended as it asks"	/* the last's */
#define TURN_LOOKS		200	/* 10 ms apart, for its thread to ask */

/* And what a lender is: to lend a page of its own, and what is to become of it. */
enum { LEND = 4, FREE = 5, WITHDRAW_AND_FREE = 6, DIE = 7 };

struct order {
	mach_msg_header_t	head;
	uint32_t		what;
	uint32_t		pad;
	uint64_t		page;	/* where the lent page is; with LEND, how many
					 * pages to lend, 0 for one */
	struct uros_cap		tok;	/* and the leave to write it */
	char			trailer[64];
};

struct told {
	mach_msg_header_t	head;
	uint32_t		kr;
	uint32_t		step;	/* which, where kr is not zero */
	uint64_t		own;	/* its own page, for the device */
	int64_t			began;	/* before the device was told, in ms */
	uint64_t		region;	/* a lender's: the page it lends, `own', */
	struct uros_cap		tok;	/* and leave to have a device write it; */
	uint32_t		meddled; /* what it got for answering for `edu' */
	uint32_t		pad;
	char			trailer[64];
};

static mach_port_t		master;
static int			next_driver = 1;
static int			next_lender = 1;
static unsigned int		edu;
static volatile uint64_t	*regs;
static int			asked, passed;
static int			physical;	/* so said of it, by whoever has it */

/* Pages of this task's, for the device or to be looked at. */
struct buffer {
	volatile uint8_t	*va;
	uint64_t		at;	/* for the device */
	uint64_t		region;
	vm_address_t		kva;	/* zero: none, or given back */
	vm_size_t		size;
	natural_t		bdf;	/* whose they were asked for */
};

/*
 * How many of those this task has.  The kernel takes back what a task had as it
 * dies, and so nobody sees what was forgotten until there is no more to have: a
 * task may have sixteen, and an arm asked again and again left one each time.  It
 * is asked at the end, and of the names of ports too (nothing_kept()).
 */
static int			held;

/* ---- the clock, the pages and the device ---- */

static int64_t
now_ms(void)
{
	struct timespec	t = { 0, 0 };

	(void) getclock(TIMEOFDAY, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void
rest(int ms)
{
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, ms);
}

static void
rest_until(int64_t when)
{
	while (now_ms() < when)
		rest(10);
}

static uint8_t
pattern(unsigned int i, unsigned char who)
{
	return (uint8_t)((i * 11u) ^ (i >> 8) ^ who);
}

static void
fill(volatile uint8_t *page, unsigned char who)
{
	unsigned int	i;

	for (i = 0; i < PAGE; i++)
		page[i] = pattern(i, who);
}

/* How many bytes of the page are not what `who' wrote there. */
static unsigned int
not_by(const volatile uint8_t *page, unsigned char who)
{
	unsigned int	i, n = 0;

	for (i = 0; i < PAGE; i++)
		n += page[i] != pattern(i, who);
	return n;
}

/* Given back once, however often it is asked: what is gone has no address. */
static kern_return_t
give_back(struct buffer *b)
{
	kern_return_t	kr = KERN_SUCCESS;

	if (b->kva != 0) {
		kr = device_dma_free(master, b->bdf, b->kva, b->size);
		held -= kr == KERN_SUCCESS;
	}
	if (kr == KERN_SUCCESS) {
		b->kva = 0;
		b->va = NULL;
	}
	return kr;
}

/* `pages' pages for `bdf', mapped here, `b' the first and `at' where each is. */
static kern_return_t
pages_for(unsigned int bdf, unsigned int pages, struct buffer *b, uint64_t *at)
{
	vm_address_t		kva = 0, uva = 0, *list = NULL;
	mach_msg_type_number_t	cnt = 0;
	unsigned int		i;
	kern_return_t		kr;

	kr = device_dma_alloc_sg(master, bdf, pages, mach_task_self(), &kva,
				 &uva, &list, &cnt, &b->region);
	held += kr == KERN_SUCCESS;
	b->kva = kr == KERN_SUCCESS ? kva : 0;
	b->size = pages * PAGE;
	b->bdf = bdf;
	b->va = (volatile uint8_t *)uva;
	if (kr == KERN_SUCCESS && cnt != pages) {
		(void) give_back(b);
		kr = KERN_FAILURE;
	}
	b->at = kr == KERN_SUCCESS ? list[0] : 0;
	for (i = 0; at != NULL && kr == KERN_SUCCESS && i < pages; i++)
		at[i] = list[i];
	if (list != NULL)
		(void) vm_deallocate(mach_task_self(), (vm_address_t)list,
				     cnt * sizeof(vm_address_t));
	return kr;
}

/* The one edu of the board, off the HAL's list. */
static int
find_the_edu(void)
{
	mach_port_t		hal = MACH_PORT_NULL;
	vm_offset_t		data = 0;
	mach_msg_type_number_t	cnt = 0;
	const struct hal_device_info *d;
	unsigned int		i, n = 0, found = 0;

	if (netname_wait(name_server_port, "hal", &hal) != KERN_SUCCESS)
		return 0;
	if (hal_list_devices(hal, &data, &cnt, &n) != KERN_SUCCESS)
		n = 0;
	(void) mach_port_deallocate(mach_task_self(), hal);
	d = (const struct hal_device_info *)data;
	if (n > cnt / sizeof(*d))
		n = cnt / sizeof(*d);
	for (i = 0; i < n; i++)
		if (d[i].vendor_device == EDU_VENDOR_DEVICE) {
			edu = (d[i].bus << 8) | (d[i].slot << 3) | d[i].func;
			found++;
		}
	if (cnt != 0)
		(void) vm_deallocate(mach_task_self(), data, cnt);
	return found == 1;
}

static kern_return_t
command(natural_t *cmd)
{
	return device_pci_config_read(master, edu >> 8, (edu >> 3) & 0x1F,
				      edu & 7, PCI_COMMAND, cmd);
}

/*
 * Pages of the device's that this task had when its claim ended.  Only who holds
 * the device may give one back, so the next claim does.  A task has sixteen
 * buffers at the most: on a slow machine [2] is asked ten times over, a page each,
 * and with what the arms after it kept there were none left for the last ones,
 * which said WRONG of a kernel that had done nothing.
 */
static struct buffer	left[2];
static unsigned int	nleft;

/* Claim the device, which has to be nobody's, and have its registers mapped and
 * its bus mastering on.  `was' is what its command register read before that. */
static kern_return_t
take_it_with(const struct uros_cap *tok, natural_t *was)
{
	vm_address_t	va = 0;
	vm_size_t	size = 0;
	natural_t	cmd = 0;
	kern_return_t	kr;

	kr = device_claim(master, edu, (char *)tok, sizeof(*tok));
	while (kr == KERN_SUCCESS && nleft > 0)
		(void) give_back(&left[--nleft]);
	if (kr == KERN_SUCCESS && physical)
		kr = device_dma_identity(master, edu);
	if (kr == KERN_SUCCESS)
		kr = command(&cmd);
	*was = cmd & 0xFFFFu;
	if (kr == KERN_SUCCESS)
		kr = device_pci_config_write(master, edu >> 8,
					     (edu >> 3) & 0x1F, edu & 7,
					     PCI_COMMAND, *was
					     | PCI_CMD_MEM_ENABLE
					     | PCI_CMD_BUS_MASTER);
	if (kr == KERN_SUCCESS)
		kr = device_region_map(master, edu, 0, mach_task_self(), &va,
				       &size);
	regs = (volatile uint64_t *)va;
	return kr;
}

static kern_return_t
take_the_edu(struct uros_cap *tok, natural_t *was)
{
	kern_return_t	kr;

	*was = 0;
	kr = cap_request(RESOURCE_PCI_FUNCTION, edu, OPS, 0, tok);
	return kr == KERN_SUCCESS ? take_it_with(tok, was) : kr;
}

/* The device told to move a page, and left to it. */
static void
start(uint64_t src, uint64_t dst, uint64_t direction)
{
	regs[EDU_DMA_SRC / 8] = src;
	regs[EDU_DMA_DST / 8] = dst;
	regs[EDU_DMA_COUNT / 8] = PAGE;
	regs[EDU_DMA_CMD / 8] = direction | EDU_DMA_RUN;
}

static int
finish(void)
{
	int	waits;

	for (waits = 0; waits < 500; waits++) {
		if (!(regs[EDU_DMA_CMD / 8] & EDU_DMA_RUN))
			return 1;
		rest(10);
	}
	return 0;
}

/* A page of this task's, `DEVICES' in it, and that page in the device. */
static kern_return_t
load(struct buffer *b)
{
	kern_return_t	kr = pages_for(edu, 1, b, NULL);

	if (kr != KERN_SUCCESS)
		return kr;
	fill(b->va, DEVICES);
	start(b->at, EDU_BUF, 0);
	return finish() ? KERN_SUCCESS : KERN_OPERATION_TIMED_OUT;
}

/* The port that orders come to, under `name'. */
static mach_port_t
be_found_as(const char *name)
{
	mach_port_t	mine = MACH_PORT_NULL, sig = MACH_PORT_NULL;

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine)
	    != KERN_SUCCESS
	    || urmach_netname_signature(&sig) != KERN_SUCCESS
	    || netname_check_in(name_server_port, (char *)name, sig, mine)
	       != NETNAME_SUCCESS) {
		printf("dma_stop_test: %s cannot be found by its name -- WRONG\n",
		       name);
		return MACH_PORT_NULL;
	}
	return mine;
}

static int
next_order(mach_port_t mine, struct order *o)
{
	memset(o, 0, sizeof(*o));
	return mach_msg(&o->head, MACH_RCV_MSG, 0, sizeof(*o), mine,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)
	       == MACH_MSG_SUCCESS && o->head.msgh_id == ORDER_MSG_ID;
}

static void
tell(const struct order *o, struct told *t)
{
	t->head.msgh_bits = MACH_MSGH_BITS(
			MACH_MSGH_BITS_REMOTE(o->head.msgh_bits), 0);
	t->head.msgh_size = offsetof(struct told, trailer);
	t->head.msgh_remote_port = o->head.msgh_remote_port;
	t->head.msgh_id = TOLD_MSG_ID;
	(void) mach_msg(&t->head, MACH_SEND_MSG, t->head.msgh_size, 0,
			MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

/* ---- a task that lends a page ---- */

/* It lends to whoever receives on the port an answer goes to. */
static int
lend(int number)
{
	mach_port_t	mine;
	struct buffer	b = { NULL, 0, 0, 0 };
	struct uros_cap	cap;
	struct order	o;
	struct told	t;
	char		name[32];

	if (!find_the_edu())
		return 0;	/* and the one that asks says so */
	snprintf(name, sizeof(name), LENDER_NAME, number);
	mine = be_found_as(name);
	while (mine != MACH_PORT_NULL && next_order(mine, &o)) {
		memset(&t, 0, sizeof(t));
		t.step = 1;
		switch (o.what) {
		case LEND:
			t.kr = pages_for(DEVICE_DMA_NO_BDF,
					 o.page != 0 ? (unsigned)o.page : 1, &b,
					 NULL);
			if (t.kr != KERN_SUCCESS)
				break;
			fill(b.va, MINE);
			t.own = b.at;
			t.region = b.region;
			t.step = 2;
			t.kr = cap_request(RESOURCE_DMA_BUFFER, b.region,
					   CAP_OP_DMA_DEVICE_READ
					   | CAP_OP_DMA_DEVICE_WRITE, 0, &cap);
			if (t.kr == KERN_SUCCESS)
				t.kr = cap_derive_for(&cap,
						      CAP_OP_DMA_DEVICE_WRITE, 0,
						      o.head.msgh_remote_port,
						      &t.tok);
			break;
		case WITHDRAW_AND_FREE:
			t.kr = cap_revoke(cap.cap_id);
			if (t.kr != KERN_SUCCESS)
				break;
			t.step = 2;
			/* fall through */
		case FREE:
			t.kr = give_back(&b);
			t.meddled = device_dma_lent_done(master, edu, b.region);
			break;
		default:
			(void) task_terminate(mach_task_self());
		}
		tell(&o, &t);
	}
	return 0;
}

/* ---- a driver that dies ---- */

static volatile mach_port_t	turner;		/* the thread below, once it runs */
static volatile unsigned int	turned;		/* how many times it has */

static void *
turn_it_on(void *was)
{
	turner = mach_thread_self();
	while (device_pci_config_write(master, edu >> 8, (edu >> 3) & 0x1F,
				       edu & 7, PCI_COMMAND, *(natural_t *)was
				       | PCI_CMD_MEM_ENABLE
				       | PCI_CMD_BUS_MASTER) == KERN_SUCCESS)
		turned++;
	return NULL;
}

/* That thread has turned the device on once, or is blocked inside its first call
 * in two looks running.  Zero when neither came. */
static int
is_being_turned_on(natural_t *was)
{
	pthread_t	other;
	int		looks, still = 0;

	if (urmach_task_set_name(mach_task_self(), (char *)ENDING_NAME,
				 sizeof(ENDING_NAME)) != KERN_SUCCESS
	    || pthread_create(&other, NULL, turn_it_on, was) != 0)
		return 0;
	for (looks = 0; turned == 0 && still < 2 && looks < TURN_LOOKS;
	     looks++) {
		thread_basic_info_data_t	info;
		mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;

		if (turner != MACH_PORT_NULL
		    && thread_info(turner, THREAD_BASIC_INFO,
				   (thread_info_t)&info, &n) == KERN_SUCCESS
		    && info.run_state != TH_STATE_RUNNING)
			still++;
		else
			still = 0;
		rest(10);
	}
	return turned != 0 || still == 2;
}

static int
drive(int number)
{
	mach_port_t	mine;
	struct buffer	own = { NULL, 0, 0, 0 };
	struct uros_cap	tok;
	struct order	o;
	struct told	t;
	vm_address_t	target = 0;
	natural_t	was = 0;
	kern_return_t	kr;
	char		name[32];

	if (!find_the_edu())
		return 0;	/* and the one that asks says so */
	snprintf(name, sizeof(name), DRIVER_NAME, number);
	mine = be_found_as(name);
	if (mine == MACH_PORT_NULL || !next_order(mine, &o))
		return 0;

	memset(&t, 0, sizeof(t));
	t.step = 1;
	kr = o.what == AS_IT_IS_REVOKED ? take_it_with(&o.tok, &was)
					: take_the_edu(&tok, &was);
	if (kr == KERN_SUCCESS) {
		t.step = 2;
		kr = load(&own);
	}
	target = own.at;
	if (kr == KERN_SUCCESS && o.what == INTO_A_LENT_PAGE) {
		t.step = 3;
		kr = device_dma_map_foreign_op(master, edu, o.page,
					       CAP_OP_DMA_DEVICE_WRITE,
					       (char *)&o.tok, sizeof(o.tok),
					       &target);
	}
	if (kr == KERN_SUCCESS && o.what == AS_IT_TURNS_IT_ON) {
		t.step = 4;
		kr = is_being_turned_on(&was) ? KERN_SUCCESS
					      : KERN_OPERATION_TIMED_OUT;
	}
	t.kr = kr;
	t.own = own.at;
	t.began = now_ms();
	if (kr == KERN_SUCCESS)
		start(EDU_BUF, target, EDU_DMA_TO_RAM);
	tell(&o, &t);
	if (o.what == AS_IT_IS_REVOKED)
		rest(DIES_AFTER_MS);
	(void) task_terminate(mach_task_self());
	return 0;
}

/* ---- the one that asks ---- */

static void
arm(int ok)
{
	asked++;
	passed += ok != 0;
}

/* The next driver, or lender, and a port that hears of its death. */
static mach_port_t
find_the_next(const char *of_that_name, int *next, mach_port_t *death)
{
	mach_port_t	it = MACH_PORT_NULL, previous = MACH_PORT_NULL;
	char		name[32];

	snprintf(name, sizeof(name), of_that_name, (*next)++);
	if (netname_wait(name_server_port, name, &it) != KERN_SUCCESS
	    || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				  death) != KERN_SUCCESS
	    || mach_port_request_notification(mach_task_self(), it,
					      MACH_NOTIFY_DEAD_NAME, TRUE,
					      *death,
					      MACH_MSG_TYPE_MAKE_SEND_ONCE,
					      &previous) != KERN_SUCCESS)
		return MACH_PORT_NULL;
	if (MACH_PORT_VALID(previous))
		(void) mach_port_deallocate(mach_task_self(), previous);
	return it;
}

/* An order sent, and the answer to it.  What a lender is told to lend it lends
 * to the port the answer comes to, so that one is given a right to keep. */
static int
send_order(mach_port_t to, struct order *o, struct told *t)
{
	mach_port_t	reply = mach_reply_port();
	kern_return_t	kr;

	o->head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					   MACH_MSG_TYPE_MAKE_SEND);
	o->head.msgh_size = offsetof(struct order, trailer);
	o->head.msgh_remote_port = to;
	o->head.msgh_local_port = reply;
	o->head.msgh_id = ORDER_MSG_ID;
	memset(t, 0, sizeof(*t));
	kr = mach_msg(&o->head, MACH_SEND_MSG, o->head.msgh_size, 0,
		      MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr == MACH_MSG_SUCCESS && o->what != DIE)
		kr = mach_msg(&t->head, MACH_RCV_MSG, 0, sizeof(*t), reply,
			      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	(void) mach_port_mod_refs(mach_task_self(), reply,
				  MACH_PORT_RIGHT_RECEIVE, -1);
	if (o->what == DIE)
		return kr == MACH_MSG_SUCCESS;
	return kr == MACH_MSG_SUCCESS && t->head.msgh_id == TOLD_MSG_ID
	    && t->kr == KERN_SUCCESS;
}

/* An order to a driver, and what it says it has done of it.  `mine' is the
 * capability that what it is handed was derived from. */
static int
order(mach_port_t driver, uint32_t what, const struct buffer *lent,
      struct uros_cap *mine, struct told *t)
{
	struct order	o;
	kern_return_t	kr = KERN_SUCCESS;

	memset(&o, 0, sizeof(o));
	if (what == INTO_A_LENT_PAGE) {
		o.page = lent->at;
		kr = cap_request(RESOURCE_DMA_BUFFER, lent->region,
				 CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
				 0, mine);
	} else if (what == AS_IT_IS_REVOKED) {
		kr = cap_request(RESOURCE_PCI_FUNCTION, edu, OPS, 0, mine);
	}
	if (kr == KERN_SUCCESS && what != INTO_ITS_OWN
	    && what != AS_IT_TURNS_IT_ON)
		kr = cap_derive_for(mine, what == INTO_A_LENT_PAGE
				    ? CAP_OP_DMA_DEVICE_WRITE : OPS, 0, driver,
				    &o.tok);
	memset(t, 0, sizeof(*t));
	t->kr = kr;
	if (kr != KERN_SUCCESS)
		return 0;
	o.what = what;
	return send_order(driver, &o, t);
}

/* The driver's end, which the kernel tells once it has ended the driver's claims:
 * when it was heard of. */
static int64_t
hear_of_the_death(mach_port_t death)
{
	struct {
		mach_dead_name_notification_t	n;
		char				trailer[64];
	} dn;
	kern_return_t	kr;
	int64_t		at;

	memset(&dn, 0, sizeof(dn));
	kr = mach_msg(&dn.n.not_header, MACH_RCV_MSG, 0, sizeof(dn), death,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	at = now_ms();
	(void) mach_port_mod_refs(mach_task_self(), death,
				  MACH_PORT_RIGHT_RECEIVE, -1);
	if (kr != KERN_SUCCESS || dn.n.not_header.msgh_id != MACH_NOTIFY_DEAD_NAME
	    || !urmach_notification_from_kernel(&dn.n.not_header))
		return -1;
	/* What is left of the port it was sent orders at: the right that
	 * find_the_next() got, dead, and one more that came with the message. */
	(void) mach_port_mod_refs(mach_task_self(), dn.n.not_port,
				  MACH_PORT_RIGHT_DEAD_NAME, -2);
	return at;
}

/* [1] and [2], with the device this task's. */
static int
revoked_under_way(natural_t *confined)
{
	struct buffer	b, into;
	struct uros_cap	tok;
	natural_t	count, lost, undrained, was;
	vm_address_t	address;
	kern_return_t	kr;
	int64_t		began, over = 0;
	unsigned int	came;
	int		tries;

	kr = take_the_edu(&tok, &was);
	if (kr == KERN_SUCCESS)
		kr = load(&b);
	if (kr == KERN_SUCCESS)
		kr = pages_for(edu, 1, &into, NULL);
	*confined = DEVICE_DMA_UNCONFINED;
	(void) device_dma_faults(master, edu, confined, &count, &address, &lost,
				 &undrained);
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("dma_stop_test: [1] the device was not had, or could not be "
		       "loaded: 0x%x -- WRONG\n", kr);
		return 0;
	}
	left[nleft++] = b;
	fill(into.va, MINE);
	start(EDU_BUF, into.at, EDU_DMA_TO_RAM);
	(void) finish();
	came = PAGE - not_by(into.va, DEVICES);
	arm(came == PAGE);
	printf("dma_stop_test: [1] a page the device was let finish with: %u of its "
	       "%u bytes came%s\n", came, PAGE, came == PAGE ? "" : " -- WRONG");

	for (tries = 1; tries <= TRIES; tries++) {
		fill(into.va, MINE);
		began = now_ms();
		start(EDU_BUF, into.at, EDU_DMA_TO_RAM);
		kr = cap_revoke(tok.cap_id);
		over = now_ms() - began;
		rest_until(began + LONG_AFTER_MS);
		came = not_by(into.va, MINE);
		left[nleft++] = into;
		if (kr != KERN_SUCCESS || over < IN_TIME_MS || tries == TRIES)
			break;
		/* The device has to be had again, and loaded: it was reset by
		 * nobody, and what it holds is still `DEVICES'. */
		kr = take_the_edu(&tok, &was);
		if (kr == KERN_SUCCESS)
			kr = pages_for(edu, 1, &into, NULL);
		if (kr != KERN_SUCCESS)
			break;
	}
	if (kr == KERN_SUCCESS && over >= IN_TIME_MS) {
		printf("dma_stop_test: [2] NOT ASKED -- the capability was revoked "
		       "%d times with a transfer begun, never within the %d ms "
		       "the device leaves\n", TRIES, IN_TIME_MS);
		return 1;
	}
	arm(kr == KERN_SUCCESS && came == 0);
	printf("dma_stop_test: [2] its driver's capability revoked with a page under "
	       "way, in %lld ms (0x%x): %u bytes came after that%s\n",
	       (long long)over, kr, came, kr == KERN_SUCCESS && came == 0 ? ""
	       : " -- WRONG, the device went on without its driver");
	return kr == KERN_SUCCESS;
}

static int
began(mach_port_t *death, uint32_t what, const struct buffer *lent,
      struct uros_cap *mine, struct told *t)
{
	mach_port_t	driver = find_the_next(DRIVER_NAME, &next_driver, death);

	return driver != MACH_PORT_NULL && order(driver, what, lent, mine, t);
}

static void
could_not_begin(int n, const struct told *t)
{
	arm(0);
	printf("dma_stop_test: [%d] a driver could not begin: step %u, 0x%x -- "
	       "WRONG\n", n, t->step, t->kr);
}

static volatile uint8_t *hunt(uint64_t page, int64_t until);
static void let_it_go(void);

/* [3] */
static void
died_lent_under_way(void)
{
	struct buffer	lent = { NULL, 0, 0, 0 };
	struct uros_cap	mine;
	struct told	t;
	mach_port_t	death = MACH_PORT_NULL;
	unsigned int	came = 0;
	int64_t		over = -1;
	int		n;

	if (pages_for(DEVICE_DMA_NO_BDF, 1, &lent, NULL) != KERN_SUCCESS) {
		arm(0);
		printf("dma_stop_test: [3] no page to lend -- WRONG\n");
		return;
	}
	for (n = 0; n < DRIVERS_AN_ARM && (over < 0 || over >= IN_TIME_MS); n++) {
		fill(lent.va, MINE);
		if (!began(&death, INTO_A_LENT_PAGE, &lent, &mine, &t)) {
			could_not_begin(3, &t);
			(void) give_back(&lent);
			return;
		}
		over = hear_of_the_death(death) - t.began;
		rest_until(t.began + LONG_AFTER_MS);
		came = not_by(lent.va, MINE);
	}
	if (over < 0 || over >= IN_TIME_MS) {
		printf("dma_stop_test: [3] NOT ASKED -- no driver was seen dead "
		       "within the %d ms the device leaves, the last after %lld\n",
		       IN_TIME_MS, (long long)over);
		(void) give_back(&lent);
		return;
	}
	arm(came == 0);
	printf("dma_stop_test: [3] its driver dead with a page under way into a "
	       "buffer lent to it, in %lld ms: %u bytes came after that%s\n",
	       (long long)over, came,
	       came == 0 ? "" : " -- WRONG, the device outlived its driver");
	/* Said and not judged: it does not where the device could not be stopped,
	 * and that is the kernel's to say (#1196). */
	(void) give_back(&lent);
	printf("dma_stop_test: [3] freed after that, the page %s\n",
	       hunt(lent.at, now_ms() + COMES_BACK_MS) != NULL
	       ? "is given out again" : "is given out to nobody");
	let_it_go();
}

/*
 * What came back last is given out first, and the first page the kernel takes to
 * answer pages_for() is not one of those asked for: it writes their addresses
 * there.  A page that had just come back went there, came back when the list was
 * let go of, and went there again, and was found only when other pages had been
 * laid on top of it, 20 to 80 ms later.  So a few of this task's own are laid
 * there first: taken in one order and let go of in the same, which leaves the
 * one that was on top the deepest.  Done once before anything is looked for, it
 * has the kernel make the page table of where they go, which is another page
 * that would be the one that had just come back.
 */
static void
cover(void)
{
	vm_address_t	at[COVER_PAGES];
	unsigned int	i;

	for (i = 0; i < COVER_PAGES; i++) {
		at[i] = 0;
		if (vm_allocate(mach_task_self(), &at[i], PAGE, TRUE)
		    == KERN_SUCCESS)
			*(volatile uint8_t *)at[i] = 1;
	}
	for (i = 0; i < COVER_PAGES; i++)
		if (at[i] != 0)
			(void) vm_deallocate(mach_task_self(), at[i], PAGE);
}

/* The pages that the last one looked for came with, which an arm lets go of when
 * it has nothing more to see there. */
static struct buffer	caught;

static void
let_it_go(void)
{
	(void) give_back(&caught);
}

/*
 * The page at `page', looked for among those the kernel gives out, until `until':
 * where it is mapped here, or null.  A dead driver's own memory comes back after
 * its buffers, a few hundred pages on top of them: so what does not have it is
 * held while more is asked for.
 */
static volatile uint8_t *
hunt(uint64_t page, int64_t until)
{
	struct buffer	b[HUNT_TIMES];
	uint64_t	at[HUNT_PAGES];
	volatile uint8_t *found = NULL;
	unsigned int	i, n, k;

	while (found == NULL && now_ms() < until) {
		for (n = 0; found == NULL && n < HUNT_TIMES; n++) {
			cover();
			if (pages_for(DEVICE_DMA_NO_BDF, HUNT_PAGES, &b[n], at)
			    != KERN_SUCCESS)
				break;
			for (i = 0; i < HUNT_PAGES; i++)
				if (at[i] == page)
					found = b[n].va + i * PAGE;
		}
		/* The one that has it is the last that was given. */
		for (k = 0; k < (found != NULL ? n - 1 : n); k++)
			(void) give_back(&b[k]);
		if (found != NULL)
			caught = b[n - 1];
		else
			rest(1);
	}
	return found;
}

static void *
revoke_it(void *cap_id)
{
	(void) cap_revoke(*(uint64_t *)cap_id);
	return NULL;
}

/*
 * [4], [16] with `what' AS_IT_TURNS_IT_ON, and [5] with AS_IT_IS_REVOKED: the
 * capability is revoked by another thread of this task, since the answer may be
 * long in coming and the page is looked for meanwhile.
 */
static void
died_with_its_own(int arm_n, uint32_t what)
{
	struct uros_cap	mine;
	struct told	t;
	mach_port_t	death = MACH_PORT_NULL;
	volatile uint8_t *page = NULL;
	pthread_t	other;
	unsigned int	came;
	int64_t		over = 0;
	int		n;

	for (n = 0; n < DRIVERS_AN_ARM && page == NULL; n++) {
		let_it_go();
		if (!began(&death, what, NULL, &mine, &t)
		    || (what == AS_IT_IS_REVOKED
			&& pthread_create(&other, NULL, revoke_it, &mine.cap_id)
			   != 0)) {
			could_not_begin(arm_n, &t);
			return;
		}
		page = hunt(t.own, t.began + IN_TIME_MS);
		if (page != NULL)
			fill(page, MINE);
		over = now_ms() - t.began;
		if (over >= IN_TIME_MS)
			page = NULL;	/* too late to say anything */
		(void) hear_of_the_death(death);
		if (what == AS_IT_IS_REVOKED)
			(void) pthread_join(other, NULL);
		rest_until(t.began + LONG_AFTER_MS);
	}
	if (page == NULL) {
		printf("dma_stop_test: [%d] NOT ASKED -- the page of a dead driver, "
		       "at 0x%llx, was not given to this task within the %d ms the "
		       "device leaves\n", arm_n, (unsigned long long)t.own,
		       IN_TIME_MS);
		return;
	}
	came = not_by(page, MINE);
	let_it_go();
	arm(came == 0);
	printf("dma_stop_test: [%d] its driver dead%s with a page of its own under "
	       "way, at 0x%llx, and the page this task's after %lld ms: %u bytes of "
	       "what it wrote there changed%s\n", arm_n,
	       what == AS_IT_IS_REVOKED ? ", its capability being revoked,"
	       : what == AS_IT_TURNS_IT_ON ? ", turning it on again," : "",
	       (unsigned long long)t.own, (long long)over, came,
	       came == 0 ? "" : " -- WRONG, the device writes in another's memory");
}

/* [6], and the capability it was claimed with. */
static void
had_again(natural_t confined, struct uros_cap *tok)
{
	struct buffer	b, into;
	natural_t	was = 0;
	kern_return_t	kr;
	unsigned int	came = 0;
	int		stopped;

	kr = take_the_edu(tok, &was);
	if (kr == KERN_SUCCESS)
		kr = load(&b);
	if (kr == KERN_SUCCESS)
		kr = pages_for(edu, 1, &into, NULL);
	if (kr == KERN_SUCCESS) {
		fill(into.va, AGAIN);
		start(EDU_BUF, into.at, EDU_DMA_TO_RAM);
		(void) finish();
		came = PAGE - not_by(into.va, DEVICES);
		left[nleft++] = b;
		left[nleft++] = into;
	}
	stopped = !(was & PCI_CMD_BUS_MASTER);
	arm(kr == KERN_SUCCESS && came == PAGE
	    && (stopped || confined != DEVICE_DMA_UNCONFINED));
	printf("dma_stop_test: [6] claimed once more (0x%x), its bus mastering was "
	       "%s, and of a page %u bytes came%s\n", kr, stopped ? "off" : "on",
	       came, kr == KERN_SUCCESS && came == PAGE
	       && (stopped || confined != DEVICE_DMA_UNCONFINED) ? "" : " -- WRONG");
}

/* [7]: [6]'s claim is let go of first. */
static void
asked_without_trust(natural_t confined, const struct uros_cap *last)
{
	struct uros_cap	tok;
	kern_return_t	kr, want;

	want = confined == DEVICE_DMA_UNCONFINED ? KERN_NO_ACCESS : KERN_SUCCESS;
	kr = cap_revoke(last->cap_id);
	if (kr == KERN_SUCCESS)
		kr = cap_request(RESOURCE_PCI_FUNCTION, edu, UNTRUSTED, 0, &tok);
	if (kr == KERN_SUCCESS) {
		kr = device_claim(master, edu, (char *)&tok, sizeof(tok));
		arm(kr == want);
		printf("dma_stop_test: [7] asked for with a capability that does "
		       "not trust it with what nothing confines: %s, 0x%x, and %s "
		       "here%s\n", kr == KERN_SUCCESS ? "given" : "refused", kr,
		       confined == DEVICE_DMA_UNCONFINED ? "nothing confines it"
		       : "an engine confines it", kr == want ? "" : " -- WRONG");
		(void) cap_revoke(tok.cap_id);
		return;
	}
	arm(0);
	printf("dma_stop_test: [7] the last claim was not let go of, or no "
	       "capability was given: 0x%x -- WRONG\n", kr);
}

/* ---- a page that was lent, and goes ---- */

/* When the port to be asked at is given: with [8] never, and with [12] once the
 * page waits. */
enum { NEVER, AT_FIRST, WHEN_IT_WAITS };

/* The device this task's, loaded; and, but for [8], where it is to be asked. */
static kern_return_t
take_it_loaded(struct uros_cap *tok, struct buffer *b, mach_port_t bell)
{
	natural_t	was = 0;
	kern_return_t	kr = take_the_edu(tok, &was);

	if (kr == KERN_SUCCESS)
		kr = load(b);
	if (kr == KERN_SUCCESS && bell != MACH_PORT_NULL)
		kr = device_dma_lent_notify(master, edu, bell,
					    MACH_MSG_TYPE_MAKE_SEND);
	return kr;
}

/* And let go of: its own page first, which nobody may free after. */
static void
let_go_of_it(struct uros_cap *tok, struct buffer *b)
{
	(void) give_back(b);
	(void) cap_revoke(tok->cap_id);
}

/* Whether a message has come to `bell' that says to ask, within `ms'. */
static int
rung(mach_port_t bell, int ms)
{
	struct {
		mach_msg_header_t	head;
		char			trailer[64];
	} m;

	memset(&m, 0, sizeof(m));
	return mach_msg(&m.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m),
			bell, ms, MACH_PORT_NULL) == MACH_MSG_SUCCESS
	    && m.head.msgh_id == DEVICE_DMA_LENT_MSGH_ID;
}

/*
 * What this task owes as the device's driver, the transfer over: it is asked,
 * the page is the one that waits, and it says that it is done with it, which is
 * said once.  What did not go so, or null.
 */
static const char *
answer_for(uint64_t region, mach_port_t bell)
{
	cap_u64_t	waits = 0;

	if (!rung(bell, 1000))
		return "nobody asked this task about it";
	if (device_dma_lent_going(master, edu, 0, &waits) != KERN_SUCCESS
	    || waits != region)
		return "it is not the buffer that is said to wait";
	if (device_dma_lent_done(master, edu, region) != KERN_SUCCESS)
		return "the answer was refused";
	if (device_dma_lent_done(master, edu, region) != KERN_INVALID_ADDRESS)
		return "it was answered for twice";
	if (device_dma_lent_going(master, edu, 0, &waits) != KERN_SUCCESS
	    || waits != 0)
		return "it waits still, answered for";
	return NULL;
}

/* The lender, which is one until it dies. */
static mach_port_t	lender, lenders_death;

static int
tell_the_lender_of(uint32_t what, unsigned int pages, struct told *t)
{
	struct order	o;

	memset(t, 0, sizeof(*t));
	if (lender == MACH_PORT_NULL)
		lender = find_the_next(LENDER_NAME, &next_lender,
				       &lenders_death);
	memset(&o, 0, sizeof(o));
	o.what = what;
	o.page = pages;
	return lender != MACH_PORT_NULL && send_order(lender, &o, t);
}

static int
tell_the_lender(uint32_t what, struct told *t)
{
	return tell_the_lender_of(what, 0, t);
}

/* A buffer that was lent, asked for as a whole (#965). */
struct whole {
	natural_t		isolated, identity, ops;
	vm_address_t		base, *pages;
	mach_msg_type_number_t	n;
};

static kern_return_t
the_whole_of(const struct told *lent, struct whole *w)
{
	memset(w, 0, sizeof(*w));
	return device_dma_map_foreign_region(master, edu, (char *)&lent->tok,
					     sizeof(lent->tok), &w->isolated,
					     &w->identity, &w->base, &w->ops,
					     &w->pages, &w->n);
}

static void
let_go_of_the_list(struct whole *w)
{
	if (w->pages != NULL)
		(void) vm_deallocate(mach_task_self(), (vm_address_t)w->pages,
				     w->n * sizeof(vm_address_t));
	w->pages = NULL;
}

/* Where the device is to be told that the first page of `lent' is: by asking for
 * that page, or, `as_a_whole', for the buffer. */
static int	as_a_whole;

static kern_return_t
told_where(const struct told *lent, vm_address_t *at)
{
	struct whole	w;
	kern_return_t	kr;

	if (!as_a_whole)
		return device_dma_map_foreign_op(master, edu, lent->own,
						 CAP_OP_DMA_DEVICE_WRITE,
						 (char *)&lent->tok,
						 sizeof(lent->tok), at);
	kr = the_whole_of(lent, &w);
	if (kr == KERN_SUCCESS && (w.n != WHOLE_PAGES || w.pages[0] != lent->own))
		kr = KERN_FAILURE;
	if (kr == KERN_SUCCESS)
		*at = w.isolated ? w.base : w.pages[0];
	let_go_of_the_list(&w);
	return kr;
}

/* What became of a page that was lent, once its owner had let it go. */
struct went {
	int64_t			over;	/* after how long that was known, */
	int64_t			had;	/* and it was this task's */
	volatile uint8_t	*early;	/* while the device was at work, */
	volatile uint8_t	*late;	/* or when it was done */
	unsigned int		came;	/* of what was written there, changed */
	const char		*amiss;
	kern_return_t		kr;	/* it was not begun */
};

/*
 * Once: a lender's page lent to the device, a transfer into it begun, and `end'
 * said to the lender.  The page is looked for until the device writes; and
 * then, not found, when it may be had: this task's answer given at `bell',
 * `given' to the kernel when that says, or the claim let go of.
 */
static struct went
lend_and_let_go(uint32_t end, natural_t confined, mach_port_t bell, int given)
{
	struct went		w = { -1, -1, NULL, NULL, 0, NULL, KERN_FAILURE };
	struct uros_cap		tok;
	struct buffer		b;
	struct told		page, t;
	vm_address_t		target = 0;
	int64_t			began;
	int			waits = confined == DEVICE_DMA_UNCONFINED
					|| physical;

	let_it_go();
	while (rung(bell, 0))
		;		/* of a page before this one */
	if (!tell_the_lender_of(LEND, as_a_whole ? WHOLE_PAGES : 0, &page))
		return w;
	w.kr = take_it_loaded(&tok, &b, given == AT_FIRST ? bell
			      : MACH_PORT_NULL);
	if (w.kr == KERN_SUCCESS)
		w.kr = told_where(&page, &target);
	if (w.kr != KERN_SUCCESS)
		return w;
	began = now_ms();
	start(EDU_BUF, target, EDU_DMA_TO_RAM);
	if (!tell_the_lender(end, &t)) {
		w.kr = t.kr != KERN_SUCCESS ? t.kr : KERN_FAILURE;
		return w;
	}
	w.over = (end == DIE ? hear_of_the_death(lenders_death) : now_ms())
		 - began;
	if (end == DIE)
		lender = MACH_PORT_NULL;
	w.early = hunt(page.own, began + IN_TIME_MS);
	if (w.early != NULL)
		fill(w.early, AGAIN);
	w.had = now_ms() - began;
	rest_until(began + LONG_AFTER_MS);
	(void) finish();
	if (end != DIE && t.meddled == KERN_SUCCESS)
		w.amiss = "its owner answered for a device that it does not hold";
	if (w.early != NULL)
		w.came = not_by(w.early, AGAIN);
	else if (waits && given == WHEN_IT_WAITS
		 && device_dma_lent_notify(master, edu, bell,
					   MACH_MSG_TYPE_MAKE_SEND)
		    != KERN_SUCCESS)
		w.amiss = "the port was refused";
	if (w.early == NULL && waits && given != NEVER && w.amiss == NULL)
		w.amiss = answer_for(page.region, bell);
	/* The answer brings it back, with the claim still held. */
	if (w.early == NULL && waits && given != NEVER && w.amiss == NULL)
		w.late = hunt(page.own, now_ms() + COMES_BACK_MS);
	let_go_of_it(&tok, &b);
	if (w.early == NULL && waits && w.late == NULL && w.amiss == NULL) {
		w.late = hunt(page.own, now_ms() + COMES_BACK_MS);
		if (w.late != NULL && given != NEVER)
			w.amiss = "that did not bring it back, the claim's end "
				  "did";
	}
	return w;
}

/*
 * [8] to [10], [12], [13], [18] to [20], [24] and [25].  Begun again with another page when it was known
 * too late that this one had been let go, or it was had too late, for the
 * device's 100 ms; and when it was not had at all, which happens to one that
 * the kernel takes for itself -- three times over it does not, and where nobody
 * is known to isolate the device that is WRONG.
 */
static void
lent_page_goes(int arm_n, uint32_t end, natural_t confined, mach_port_t bell,
	       int given)
{
	struct went	w;
	const char	*how = end == DIE ? "its owner dead"
			     : end == FREE ? "freed by its owner"
			     : "withdrawn and freed by its owner";
	int		waits = confined == DEVICE_DMA_UNCONFINED || physical;
	int		n, ok, in_time = 0, seen = 0;

	for (n = 0; n < DRIVERS_AN_ARM && !seen; n++) {
		w = lend_and_let_go(end, confined, bell, given);
		if (w.kr != KERN_SUCCESS) {
			arm(0);
			printf("dma_stop_test: [%d] no page was lent to the device "
			       "and let go of: 0x%x -- WRONG\n", arm_n, w.kr);
			return;
		}
		in_time = w.over >= 0 && w.over < IN_TIME_MS;
		seen = in_time && (w.early != NULL ? w.had < IN_TIME_MS
				   : w.late != NULL || w.amiss != NULL);
	}
	if (!seen && !(in_time && waits && w.early == NULL)) {
		printf("dma_stop_test: [%d] NOT ASKED -- %s, of %d pages lent to the "
		       "device none could be looked for within the %d ms it leaves: "
		       "the last was let go after %lld\n", arm_n, how, n,
		       IN_TIME_MS, (long long)w.over);
		return;
	}
	if (w.early != NULL) {
		ok = !waits && w.came == 0 && w.amiss == NULL;
		arm(ok);
		printf("dma_stop_test: [%d] a page lent to the device, %s with a "
		       "page under way into it, this task's after %lld ms: %u "
		       "bytes of what it wrote there changed%s%s\n", arm_n, how,
		       (long long)w.had, w.came, ok ? "" : " -- WRONG, ",
		       w.amiss != NULL ? w.amiss : ok ? "" : "it was given out "
		       "with the device at work in it");
		return;
	}
	ok = w.late != NULL && w.amiss == NULL;
	arm(ok);
	printf("dma_stop_test: [%d] a page lent to the device, %s in %lld ms with a "
	       "page under way into it, nobody's until %s, and then this "
	       "task's%s%s\n", arm_n, how, (long long)w.over,
	       given == NEVER ? "the claim was over" : given == WHEN_IT_WAITS
	       ? "this task, its port given then, had said that the device was done"
	       : "this task had said that the device was done with it",
	       ok ? "" : " -- WRONG, ", w.amiss != NULL ? w.amiss
	       : w.late == NULL ? "it never came back, nor did two before it"
	       : "");
}

/*
 * [11]: pages lent to the device and let go of one after another, none answered
 * for, and nothing moved into any.  Where an engine isolates the device none of
 * them waits, and their owner is refused none.
 */
static void
a_share_that_waits(natural_t confined, mach_port_t bell)
{
	struct uros_cap	tok;
	struct buffer	b;
	struct told	page, t;
	vm_address_t	target = 0;
	cap_u64_t	last = 0, next = 0;
	unsigned int	n, waited = 0, in_order = 1;
	kern_return_t	kr, refused;
	int		again, ok;

	kr = take_it_loaded(&tok, &b, bell);
	for (n = 0; kr == KERN_SUCCESS && n < MORE_THAN_A_SHARE; n++) {
		if (!tell_the_lender(LEND, &page))
			break;
		kr = device_dma_map_foreign_op(master, edu, page.own,
					       CAP_OP_DMA_DEVICE_WRITE,
					       (char *)&page.tok,
					       sizeof(page.tok), &target);
		if (!tell_the_lender(FREE, &t) && kr == KERN_SUCCESS)
			kr = t.kr;
	}
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("dma_stop_test: [11] the device was not had, or a page not "
		       "lent to it: 0x%x -- WRONG\n", kr);
		return;
	}
	refused = n < MORE_THAN_A_SHARE ? (kern_return_t)page.kr : KERN_SUCCESS;
	while (device_dma_lent_going(master, edu, last, &next) == KERN_SUCCESS
	       && next != 0) {
		in_order &= next > last;
		last = next;
		waited += device_dma_lent_done(master, edu, next)
			  == KERN_SUCCESS;
	}
	again = tell_the_lender(LEND, &page) && tell_the_lender(FREE, &t);
	let_go_of_it(&tok, &b);
	ok = again && in_order
	     && (confined == DEVICE_DMA_UNCONFINED
		 ? refused == KERN_NO_ACCESS && waited == n && n != 0
		 : refused == KERN_SUCCESS && waited == 0);
	arm(ok);
	printf("dma_stop_test: [11] %u pages lent to the device and let go of, and "
	       "their owner %s another (0x%x); %u of them waited for this task, "
	       "each named after the last%s, and once it had answered their owner "
	       "%s one%s\n", n, refused != KERN_SUCCESS ? "refused" : "given",
	       refused, waited, in_order ? "" : " but one", again ? "had"
	       : "was refused", ok ? "" : " -- WRONG");
}

/*
 * [23]: the buffer as a whole, and then each of its pages alone, which is what the
 * list has to agree with.
 */
static void
lent_as_a_whole(natural_t confined, mach_port_t bell)
{
	struct uros_cap	tok;
	struct buffer	b = { NULL, 0, 0, 0 };
	struct told	page, t;
	struct whole	w;
	vm_address_t	alone = 0;
	kern_return_t	kr;
	unsigned int	i, as_said = 0;
	int		apart = confined != DEVICE_DMA_UNCONFINED, ok;

	memset(&w, 0, sizeof(w));
	kr = take_it_loaded(&tok, &b, bell);
	if (!tell_the_lender_of(LEND, WHOLE_PAGES, &page))
		kr = page.kr != KERN_SUCCESS ? (kern_return_t)page.kr
					     : KERN_FAILURE;
	if (kr == KERN_SUCCESS)
		kr = the_whole_of(&page, &w);
	for (i = 0; kr == KERN_SUCCESS && i < w.n; i++) {
		kr = device_dma_map_foreign_op(master, edu, w.pages[i],
					       CAP_OP_DMA_DEVICE_WRITE,
					       (char *)&page.tok,
					       sizeof(page.tok), &alone);
		as_said += alone == (w.isolated ? w.base + i * PAGE
						: w.pages[i]);
	}
	ok = kr == KERN_SUCCESS && w.n == WHOLE_PAGES && as_said == WHOLE_PAGES
	     && w.pages[0] == page.own && w.isolated == (natural_t)apart
	     && w.identity == (natural_t)!apart
	     && w.ops == CAP_OP_DMA_DEVICE_WRITE;
	arm(ok);
	printf("dma_stop_test: [23] a buffer of %u pages lent to the device and asked "
	       "for as a whole (0x%x): %u pages, %u of them where each is said to "
	       "be alone, %s, for the device to %s%s\n", WHOLE_PAGES, kr,
	       (unsigned)w.n, as_said, w.isolated ? "one after the other in its "
	       "domain" : "each at its own address", w.ops
	       == CAP_OP_DMA_DEVICE_WRITE ? "write" : "do what was not asked",
	       ok ? "" : " -- WRONG");
	let_go_of_the_list(&w);
	let_go_of_it(&tok, &b);
	(void) tell_the_lender(FREE, &t);
}

static void
lent_pages(natural_t confined)
{
	mach_port_t	bell = MACH_PORT_NULL;

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &bell)
	    != KERN_SUCCESS) {
		arm(0);
		printf("dma_stop_test: [9] no port to be asked at -- WRONG\n");
		return;
	}
	lent_page_goes(8, FREE, confined, bell, NEVER);
	lent_page_goes(9, FREE, confined, bell, AT_FIRST);
	lent_page_goes(10, WITHDRAW_AND_FREE, confined, bell, AT_FIRST);
	a_share_that_waits(confined, bell);
	lent_page_goes(12, FREE, confined, bell, WHEN_IT_WAITS);
	lent_as_a_whole(confined, bell);
	as_a_whole = 1;
	lent_page_goes(24, FREE, confined, bell, AT_FIRST);
	as_a_whole = 0;
	/* The last, for its lender goes with it. */
	lent_page_goes(13, DIE, confined, bell, AT_FIRST);
	let_it_go();
	(void) mach_port_mod_refs(mach_task_self(), bell,
				  MACH_PORT_RIGHT_RECEIVE, -1);
}

/* ---- a device that takes physical addresses, where there is an engine ---- */

/* [17] */
static void
ends_stopped(void)
{
	struct buffer	b = { NULL, 0, 0, 0 }, into = { NULL, 0, 0, 0 };
	struct uros_cap	tok;
	natural_t	was = PCI_CMD_BUS_MASTER;
	uint64_t	at;
	unsigned int	came = 0;
	kern_return_t	kr;

	kr = take_it_loaded(&tok, &b, MACH_PORT_NULL);
	if (kr == KERN_SUCCESS)
		kr = pages_for(edu, 1, &into, NULL);
	at = into.at;
	if (kr == KERN_SUCCESS) {
		fill(into.va, MINE);
		start(EDU_BUF, into.at, EDU_DMA_TO_RAM);
		(void) finish();
		came = PAGE - not_by(into.va, DEVICES);
		(void) give_back(&into);
	}
	let_go_of_it(&tok, &b);
	if (kr == KERN_SUCCESS)
		kr = take_the_edu(&tok, &was);
	arm(kr == KERN_SUCCESS && came == PAGE && !(was & PCI_CMD_BUS_MASTER));
	printf("dma_stop_test: [17] said to take physical addresses (0x%x), of a "
	       "page at 0x%llx %u bytes came, and its claim over its bus mastering "
	       "was %s%s\n", kr, (unsigned long long)at, came,
	       was & PCI_CMD_BUS_MASTER ? "on" : "off",
	       kr == KERN_SUCCESS && came == PAGE && !(was & PCI_CMD_BUS_MASTER)
	       ? "" : " -- WRONG");
	(void) cap_revoke(tok.cap_id);
}

/* [21]: this task has the device and the page, and lends the one to the other. */
static void
lent_by_another(void)
{
	struct uros_cap	tok, cap[2];
	struct buffer	b = { NULL, 0, 0, 0 }, page = { NULL, 0, 0, 0 };
	vm_address_t	to[2] = { 0, 0 };
	natural_t	users[3] = { ~0u, ~0u, ~0u };
	unsigned int	came = 0;
	kern_return_t	kr, again = KERN_SUCCESS;
	int		i, ok;

	memset(&tok, 0, sizeof(tok));		/* no capability's, to revoke */
	memset(cap, 0, sizeof(cap));
	kr = pages_for(DEVICE_DMA_NO_BDF, 1, &page, NULL);
	for (i = 0; i < 2 && kr == KERN_SUCCESS; i++)
		kr = cap_request(RESOURCE_DMA_BUFFER, page.region,
				 CAP_OP_DMA_DEVICE_WRITE, 0, &cap[i]);
	if (kr == KERN_SUCCESS)
		kr = take_it_loaded(&tok, &b, MACH_PORT_NULL);
	for (i = 0; i < 2 && kr == KERN_SUCCESS; i++) {
		kr = device_dma_map_foreign_op(master, edu, page.at,
					       CAP_OP_DMA_DEVICE_WRITE,
					       (char *)&cap[i], sizeof(cap[i]),
					       &to[i]);
		(void) device_dma_region_users(master, page.region,
					       &users[2 * i]);
		if (kr != KERN_SUCCESS || i != 0)
			break;
		kr = cap_revoke(cap[0].cap_id);
		(void) device_dma_region_users(master, page.region, &users[1]);
		again = device_dma_map_foreign_op(master, edu, page.at,
						  CAP_OP_DMA_DEVICE_WRITE,
						  (char *)&cap[0],
						  sizeof(cap[0]), &to[1]);
	}
	if (kr == KERN_SUCCESS) {
		fill(page.va, MINE);
		start(EDU_BUF, to[1], EDU_DMA_TO_RAM);
		(void) finish();
		came = PAGE - not_by(page.va, DEVICES);
	}
	ok = kr == KERN_SUCCESS && again == CAP_ERR_REVOKED && to[0] == page.at
	     && to[1] == page.at && users[0] == 1 && users[1] == 0
	     && users[2] == 1 && came == PAGE;
	arm(ok);
	printf("dma_stop_test: [21] a page lent to it at 0x%llx, withdrawn (0x%x), "
	       "and lent by another capability: mapped for %u, %u and %u devices, "
	       "and %u bytes came (0x%x)%s\n", (unsigned long long)page.at, again,
	       users[0], users[1], users[2], came, kr, ok ? "" : " -- WRONG");
	let_go_of_it(&tok, &b);
	for (i = 0; i < 2; i++)			/* the first, once more or not yet */
		if (cap[i].cap_id != 0)
			(void) cap_revoke(cap[i].cap_id);
	(void) give_back(&page);
}

/* [22] */
static void
said_without_trust(void)
{
	struct uros_cap	tok;
	kern_return_t	kr, said = KERN_FAILURE;

	kr = cap_request(RESOURCE_PCI_FUNCTION, edu, UNTRUSTED, 0, &tok);
	if (kr == KERN_SUCCESS) {
		kr = device_claim(master, edu, (char *)&tok, sizeof(tok));
		if (kr == KERN_SUCCESS)
			said = device_dma_identity(master, edu);
		(void) cap_revoke(tok.cap_id);
	}
	arm(kr == KERN_SUCCESS && said == KERN_NO_ACCESS);
	printf("dma_stop_test: [22] a driver that is not trusted with what nothing "
	       "confines says it of its device: 0x%x (0x%x)%s\n", said, kr,
	       kr == KERN_SUCCESS && said == KERN_NO_ACCESS ? "" : " -- WRONG");
}

static void
at_physical_addresses(natural_t confined)
{
	mach_port_t	bell = MACH_PORT_NULL;

	if (confined == DEVICE_DMA_UNCONFINED) {
		printf("dma_stop_test: [17] to [22] NOT ASKED -- nothing isolates a "
		       "device here, and the addresses of every one are physical\n");
		return;
	}
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &bell)
	    != KERN_SUCCESS) {
		arm(0);
		printf("dma_stop_test: [18] no port to be asked at -- WRONG\n");
		return;
	}
	physical = 1;
	ends_stopped();
	lent_page_goes(18, FREE, confined, bell, AT_FIRST);
	lent_page_goes(19, WITHDRAW_AND_FREE, confined, bell, AT_FIRST);
	as_a_whole = 1;
	lent_page_goes(25, FREE, confined, bell, AT_FIRST);
	as_a_whole = 0;
	lent_page_goes(20, DIE, confined, bell, AT_FIRST);
	let_it_go();
	lent_by_another();
	physical = 0;
	said_without_trust();
	(void) mach_port_mod_refs(mach_task_self(), bell,
				  MACH_PORT_RIGHT_RECEIVE, -1);
}

/* How many names of ports this task has. */
static int
names(void)
{
	mach_port_array_t	name = NULL;
	mach_port_type_array_t	type = NULL;
	mach_msg_type_number_t	n = 0, nt = 0;

	if (mach_port_names(mach_task_self(), &name, &n, &type, &nt)
	    != KERN_SUCCESS)
		return -1;
	(void) vm_deallocate(mach_task_self(), (vm_address_t)name,
			     n * sizeof(*name));
	(void) vm_deallocate(mach_task_self(), (vm_address_t)type,
			     nt * sizeof(*type));
	return (int)n;
}

static void *
nothing(void *arg)
{
	return arg;
}

/* What this task asked for goes back before it ends, and not with it: `had' is
 * how many names it had after [2], when it had met every server that it calls and
 * had made a thread, whose port the library keeps for the next one. */
static void
nothing_kept(int had)
{
	int	has = names();

	if (held != 0 || had < 0 || has != had)
		printf("dma_stop_test: %d buffers of its own are left at its end, "
		       "and %d names of ports where it had %d -- WRONG\n",
		       held, has, had);
}

/*
 * #1229: what a driver says of its device's reach goes with its claim.  The device
 * is claimed and said to reach one page, which nobody is ever given, and let go of;
 * then a list is asked for for no device.  The kernel marks the slot that a claim had
 * as no device's, and found it, reach and all: the list was refused.
 *
 * It is the first slot of those let go of that was found, and the one that a claim
 * takes, unless it was let go of just before: so this rests first, and asks more than
 * once.  What the last ask was answered.
 */
static kern_return_t
after_its_reach(void)
{
	struct uros_cap	tok;
	struct buffer	b;
	natural_t	was;
	kern_return_t	kr = KERN_SUCCESS;
	int		n;

	for (n = 0; n < 3 && kr == KERN_SUCCESS; n++) {
		rest(50);
		memset(&tok, 0, sizeof(tok));
		kr = take_the_edu(&tok, &was);
		if (kr == KERN_SUCCESS)
			kr = device_dma_reach(master, edu, (vm_address_t)PAGE - 1);
		(void) cap_revoke(tok.cap_id);
		if (kr == KERN_SUCCESS)
			kr = pages_for(DEVICE_DMA_NO_BDF, LIST_PAGES, &b, NULL);
		if (kr == KERN_SUCCESS)
			(void) give_back(&b);
	}
	return kr;
}

/*
 * [14].  The pages that the kernel gives out next are the ones it was given back
 * last, so where a list lies is this arm's to choose.  Of two runs, each the
 * lowest there was, the lower goes back first and the other after it, and the
 * device is said to reach the end of the lower.  A list taken from what is free
 * next has the other's pages, past it.  And a claim that is over holds nobody to
 * what was said in it.
 */
static void
list_within_its_reach(void)
{
	vm_address_t	at[2] = { 0, 0 };
	uint64_t	reach = 0, to[LIST_PAGES];
	struct uros_cap	tok;
	struct buffer	run[2], b;
	natural_t	was;
	kern_return_t	kr = KERN_SUCCESS, after;
	unsigned int	i, past = 0;

	memset(run, 0, sizeof(run));
	for (i = 0; i < 2 && kr == KERN_SUCCESS; i++) {
		run[i].bdf = DEVICE_DMA_NO_BDF;
		run[i].size = LIST_PAGES * PAGE;
		kr = device_dma_alloc(master, run[i].bdf, run[i].size,
				      &run[i].kva, &at[i], &run[i].region);
		held += kr == KERN_SUCCESS;
	}
	for (i = 0; i < 2; i++)
		(void) give_back(&run[i]);
	if (kr != KERN_SUCCESS || at[0] >= at[1]) {
		arm(0);
		printf("dma_stop_test: [14] two runs of %u pages, each the lowest "
		       "there was, at 0x%lx and 0x%lx: 0x%x -- WRONG\n",
		       LIST_PAGES, (unsigned long)at[0], (unsigned long)at[1],
		       kr);
		return;
	}
	reach = (uint64_t)at[0] + LIST_PAGES * PAGE - 1;

	kr = take_the_edu(&tok, &was);
	if (kr == KERN_SUCCESS)
		kr = device_dma_reach(master, edu, (vm_address_t)reach);
	if (kr == KERN_SUCCESS)
		kr = pages_for(edu, LIST_PAGES, &b, to);
	for (i = 0; i < LIST_PAGES && kr == KERN_SUCCESS; i++)
		past += to[i] + PAGE - 1 > reach;
	if (kr == KERN_SUCCESS)
		(void) give_back(&b);
	(void) cap_revoke(tok.cap_id);
	after = after_its_reach();
	arm(kr == KERN_SUCCESS && past == 0 && after == KERN_SUCCESS);
	printf("dma_stop_test: [14] a list of %u pages for a device that reaches "
	       "0x%llx: 0x%x, and %u of them lie past it; and one for no device, "
	       "after a claim that said one page: 0x%x%s\n", LIST_PAGES,
	       (unsigned long long)reach, kr, past, after,
	       kr == KERN_SUCCESS && past == 0 && after == KERN_SUCCESS
	       ? "" : " -- WRONG");
}

/*
 * [15].  Each ask of the kernel with the answer it should have, and after each
 * the page as it should be: `holds' is whose bytes.
 */
struct carried {
	const char	*what;
	kern_return_t	kr, want;
	unsigned int	changed;
};

static void
carried_for_it(natural_t confined)
{
	static uint8_t		mine[PAGE];
	struct carried		c[10];
	struct uros_cap		tok, both, reads;
	struct buffer		b;
	vm_address_t		to = 0;
	natural_t		was;
	kern_return_t		kr;
	unsigned int		n = 0, i, wrong = 0;

#define ASK(what_, op_, tok_, pa_, buf_, bytes_, want_, holds_)		\
	(c[n].what = (what_), c[n].want = (want_),			\
	 c[n].kr = device_dma_copy_lent(master, edu, (pa_), (op_),	\
					(char *)(tok_), sizeof(*(tok_)),	\
					(vm_address_t)(buf_), (bytes_)),	\
	 c[n].changed = not_by(b.va, (holds_)), n++)

	kr = pages_for(DEVICE_DMA_NO_BDF, 1, &b, NULL);
	if (kr == KERN_SUCCESS)
		kr = cap_request(RESOURCE_DMA_BUFFER, b.region,
				 CAP_OP_DMA_DEVICE_READ
				 | CAP_OP_DMA_DEVICE_WRITE, 0, &both);
	if (kr == KERN_SUCCESS)
		kr = cap_request(RESOURCE_DMA_BUFFER, b.region,
				 CAP_OP_DMA_DEVICE_READ, 0, &reads);
	if (kr == KERN_SUCCESS)
		kr = take_the_edu(&tok, &was);
	if (kr == KERN_SUCCESS)
		kr = device_dma_reach(master, edu, (vm_address_t)b.at - 1);
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("dma_stop_test: [15] no page to lend, or no device to lend "
		       "it to: 0x%x -- WRONG\n", kr);
		return;
	}

	fill(b.va, AGAIN);
	fill(mine, MINE);
	/* What an engine translates has an address below the reach all the same. */
	c[n].what = "the page asked for as it lies";
	c[n].want = confined == DEVICE_DMA_UNCONFINED ? KERN_RESOURCE_SHORTAGE
						      : KERN_SUCCESS;
	c[n].kr = device_dma_map_foreign_op(master, edu, b.at,
					    CAP_OP_DMA_DEVICE_WRITE,
					    (char *)&both, sizeof(both), &to);
	c[n++].changed = 0;
	ASK("into it", CAP_OP_DMA_DEVICE_WRITE, &both, b.at, mine, PAGE,
	    KERN_SUCCESS, MINE);
	fill(b.va, AGAIN);
	ASK("into it, allowed to read it alone", CAP_OP_DMA_DEVICE_WRITE, &reads,
	    b.at, mine, PAGE, KERN_PROTECTION_FAILURE, AGAIN);
	ASK("nothing, asked of a page past its end", CAP_OP_DMA_DEVICE_WRITE,
	    &both, b.at + PAGE, mine, 0, KERN_NO_ACCESS, AGAIN);
	ASK("into it, over its end", CAP_OP_DMA_DEVICE_WRITE, &both, b.at + 8,
	    mine, PAGE, KERN_INVALID_ARGUMENT, AGAIN);
	ASK("into it, from memory that this task has not",
	    CAP_OP_DMA_DEVICE_WRITE, &both, b.at, 8, PAGE,
	    KERN_INVALID_ARGUMENT, AGAIN);
	ASK("out of it", CAP_OP_DMA_DEVICE_READ, &both, b.at, mine, PAGE,
	    KERN_SUCCESS, AGAIN);
	c[n - 1].changed += not_by(mine, AGAIN);
	fill(mine, MINE);
	(void) cap_revoke(both.cap_id);
	ASK("into it, its capability revoked", CAP_OP_DMA_DEVICE_WRITE, &both,
	    b.at, mine, PAGE, CAP_ERR_REVOKED, AGAIN);
	kr = give_back(&b);
	c[n].what = "out of it, freed";
	c[n].want = KERN_INVALID_ADDRESS;
	c[n].kr = device_dma_copy_lent(master, edu, b.at, CAP_OP_DMA_DEVICE_READ,
				       (char *)&reads, sizeof(reads),
				       (vm_address_t)mine, PAGE);
	c[n++].changed = not_by(mine, MINE);
#undef ASK

	for (i = 0; i < n; i++)
		if (c[i].kr != c[i].want || c[i].changed != 0) {
			printf("dma_stop_test: [15] %s: 0x%x, not 0x%x, and %u "
			       "bytes are not what they should be -- WRONG\n",
			       c[i].what, c[i].kr, c[i].want, c[i].changed);
			wrong++;
		}
	arm(wrong == 0);
	printf("dma_stop_test: [15] a page lent to a device that reaches 0x%llx, "
	       "past it: carried for the device both ways, and %u of %u asks "
	       "answered as they should be%s\n",
	       (unsigned long long)b.at - 1, n - wrong, n,
	       wrong == 0 ? "" : " -- WRONG");
	(void) cap_revoke(reads.cap_id);
	(void) cap_revoke(tok.cap_id);
}

static int
check(void)
{
	natural_t	confined = DEVICE_DMA_UNCONFINED;
	struct uros_cap	last;
	pthread_t	other;
	int		had;

	if (!find_the_edu()) {
		printf("dma_stop_test: NOT ASKED -- it asks about QEMU's edu, and "
		       "there is not one on this board (--edu)\n");
		printf("dma_stop_test: 0 of 0 arms passed\n");
		return 0;
	}
	printf("dma_stop_test: the device is %02x:%02x.%u\n", edu >> 8,
	       (edu >> 3) & 0x1F, edu & 7);
	cover();
	if (revoked_under_way(&confined)) {
		if (pthread_create(&other, NULL, nothing, NULL) == 0)
			(void) pthread_join(other, NULL);
		had = names();
		died_lent_under_way();
		if (confined != DEVICE_DMA_UNCONFINED)
			printf("dma_stop_test: [4], [5] and [16] NOT ASKED -- an "
			       "engine isolates devices here, and an address a "
			       "driver is given does not say where the page is\n");
		else {
			died_with_its_own(4, INTO_ITS_OWN);
			died_with_its_own(16, AS_IT_TURNS_IT_ON);
			/* The last: [6] wants the device found stopped, and
			 * a revocation stops it where the death of a driver
			 * does not (619-widen-bus-master-sticks). */
			died_with_its_own(5, AS_IT_IS_REVOKED);
		}
		had_again(confined, &last);
		asked_without_trust(confined, &last);
		lent_pages(confined);
		list_within_its_reach();
		carried_for_it(confined);
		at_physical_addresses(confined);
		nothing_kept(had);
	}
	printf("dma_stop_test: %d of %d arms passed%s\n", passed, asked,
	       passed == asked ? "" : " -- WRONG");
	return 0;
}

int
main(int argc, char **argv)
{
	mach_port_t	hostp = MACH_PORT_NULL, wired = MACH_PORT_NULL;
	mach_port_t	paged = MACH_PORT_NULL, security = MACH_PORT_NULL;
	int		drives = argc > 2 && strcmp(argv[1], "driver") == 0;
	int		lends = argc > 2 && strcmp(argv[1], "lender") == 0;
	int		number = 0;
	const char	*digit;

	if (!drives && !lends)
		printf("dma_stop_test: started\n");
	if (bootstrap_ports(bootstrap_port, &hostp, &master, &wired, &paged,
			    &security) != KERN_SUCCESS
	    || master == MACH_PORT_NULL) {
		printf("dma_stop_test: no master device port -- WRONG\n");
		if (!drives && !lends)
			printf("dma_stop_test: 0 of 25 arms passed -- WRONG\n");
		return 0;
	}
	for (digit = drives || lends ? argv[2] : ""; *digit != '\0'; digit++)
		number = number * 10 + *digit - '0';
	return drives ? drive(number) : lends ? lend(number) : check();
}
