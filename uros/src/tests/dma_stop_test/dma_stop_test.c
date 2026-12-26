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
 * ⚠️ TOO LATE IS NO ANSWER.  A claim that ended after the 100 ms had nothing left
 * to stop, and what had arrived by then was the driver's to write.  So each is
 * timed, from before the device is told to when the kernel says that it is over
 * -- the revocation answered, the driver's name dead, the page given to another
 * -- and asked again when that took too long, by another driver where the first
 * has died; after the last one it says NOT ASKED.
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
#define DRIVERS_AN_ARM		3		/* stop.conf's, 1 to 9 */
#define DRIVER_NAME		"dma_stop_driver_%d"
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

/* What a page holds, by whose it is: no two alike in more than a few bytes. */
enum { DEVICES = 0x5A, MINE = 0xC3, AGAIN = 0x17 };

/* What a driver is told to do before it dies: `tok' in the order is its leave to
 * write the lent page, or the capability it claims the device with. */
enum { INTO_A_LENT_PAGE = 1, INTO_ITS_OWN = 2, AS_IT_IS_REVOKED = 3 };
#define DIES_AFTER_MS		30	/* the last: the revocation has begun */

struct order {
	mach_msg_header_t	head;
	uint32_t		what;
	uint32_t		pad;
	uint64_t		page;	/* where the lent page is */
	struct uros_cap		tok;	/* and the leave to write it */
	char			trailer[64];
};

struct told {
	mach_msg_header_t	head;
	uint32_t		kr;
	uint32_t		step;	/* which, where kr is not zero */
	uint64_t		own;	/* its own page, for the device */
	int64_t			began;	/* before the device was told, in ms */
	char			trailer[64];
};

static mach_port_t		master;
static int			next_driver = 1;
static unsigned int		edu;
static volatile uint64_t	*regs;
static int			asked, passed;

/* A page of this task's that the device is given. */
struct buffer {
	volatile uint8_t	*va;
	uint64_t		at;	/* for the device */
	uint64_t		region;
	vm_address_t		kva;
};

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
	if (kr == KERN_SUCCESS && cnt != pages)
		kr = KERN_FAILURE;
	b->kva = kva;
	b->va = (volatile uint8_t *)uva;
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

/* ---- a driver that dies ---- */

static int
drive(int number)
{
	mach_port_t	mine = MACH_PORT_NULL, sig = MACH_PORT_NULL;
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
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine)
	    != KERN_SUCCESS
	    || urmach_netname_signature(&sig) != KERN_SUCCESS
	    || netname_check_in(name_server_port, name, sig, mine)
	       != NETNAME_SUCCESS) {
		printf("dma_stop_test: driver %d has no name to be found by -- "
		       "WRONG\n", number);
		return 0;
	}
	memset(&o, 0, sizeof(o));
	if (mach_msg(&o.head, MACH_RCV_MSG, 0, sizeof(o), mine,
		     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS
	    || o.head.msgh_id != ORDER_MSG_ID)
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
	t.head.msgh_bits = MACH_MSGH_BITS(
			MACH_MSGH_BITS_REMOTE(o.head.msgh_bits), 0);
	t.head.msgh_size = offsetof(struct told, trailer);
	t.head.msgh_remote_port = o.head.msgh_remote_port;
	t.head.msgh_id = TOLD_MSG_ID;
	t.kr = kr;
	t.own = own.at;
	t.began = now_ms();
	if (kr == KERN_SUCCESS)
		start(EDU_BUF, target, EDU_DMA_TO_RAM);
	(void) mach_msg(&t.head, MACH_SEND_MSG, t.head.msgh_size, 0,
			MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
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

/* The next driver, and a port that hears of its death. */
static mach_port_t
find_a_driver(mach_port_t *death)
{
	mach_port_t	it = MACH_PORT_NULL, previous = MACH_PORT_NULL;
	char		name[32];

	snprintf(name, sizeof(name), DRIVER_NAME, next_driver++);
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

/* An order to a driver, and what it says it has done of it.  `mine' is the
 * capability that what it is handed was derived from. */
static int
order(mach_port_t driver, uint32_t what, const struct buffer *lent,
      struct uros_cap *mine, struct told *t)
{
	mach_port_t	reply = mach_reply_port();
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
	if (kr == KERN_SUCCESS && what != INTO_ITS_OWN)
		kr = cap_derive_for(mine, what == INTO_A_LENT_PAGE
				    ? CAP_OP_DMA_DEVICE_WRITE : OPS, 0, driver,
				    &o.tok);
	memset(t, 0, sizeof(*t));
	t->kr = kr;
	if (kr != KERN_SUCCESS)
		return 0;
	o.what = what;
	o.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					  MACH_MSG_TYPE_MAKE_SEND_ONCE);
	o.head.msgh_size = offsetof(struct order, trailer);
	o.head.msgh_remote_port = driver;
	o.head.msgh_local_port = reply;
	o.head.msgh_id = ORDER_MSG_ID;
	kr = mach_msg(&o.head, MACH_SEND_MSG, o.head.msgh_size, 0,
		      MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr == MACH_MSG_SUCCESS)
		kr = mach_msg(&t->head, MACH_RCV_MSG, 0, sizeof(*t), reply,
			      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	(void) mach_port_mod_refs(mach_task_self(), reply,
				  MACH_PORT_RIGHT_RECEIVE, -1);
	return kr == MACH_MSG_SUCCESS && t->head.msgh_id == TOLD_MSG_ID
	    && t->kr == KERN_SUCCESS;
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

	memset(&dn, 0, sizeof(dn));
	kr = mach_msg(&dn.n.not_header, MACH_RCV_MSG, 0, sizeof(dn), death,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	(void) mach_port_mod_refs(mach_task_self(), death,
				  MACH_PORT_RIGHT_RECEIVE, -1);
	return kr == KERN_SUCCESS
	    && dn.n.not_header.msgh_id == MACH_NOTIFY_DEAD_NAME
	    && urmach_notification_from_kernel(&dn.n.not_header) ? now_ms() : -1;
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
	mach_port_t	driver = find_a_driver(death);

	return driver != MACH_PORT_NULL && order(driver, what, lent, mine, t);
}

static void
could_not_begin(int n, const struct told *t)
{
	arm(0);
	printf("dma_stop_test: [%d] a driver could not begin: step %u, 0x%x -- "
	       "WRONG\n", n, t->step, t->kr);
}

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
		return;
	}
	arm(came == 0);
	printf("dma_stop_test: [3] its driver dead with a page under way into a "
	       "buffer lent to it, in %lld ms: %u bytes came after that%s\n",
	       (long long)over, came,
	       came == 0 ? "" : " -- WRONG, the device outlived its driver");
}

/*
 * What came back last is given out first, and the first page the kernel takes to
 * answer pages_for() is not one of those asked for: it writes their addresses
 * there.  A page that had just come back went there, came back when the list was
 * let go of, and went there again, and was found only when other pages had been
 * laid on top of it, 20 to 80 ms later.  So a few of this task's own are laid
 * there first: taken in one order and let go of in the same, which leaves the
 * one that was on top the deepest.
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
			(void) device_dma_free(master, DEVICE_DMA_NO_BDF,
					       b[k].kva, HUNT_PAGES * PAGE);
		if (found == NULL)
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
 * [4], and [5] with `what' AS_IT_IS_REVOKED: the capability is revoked by another
 * thread of this task, since the answer may be long in coming and the page is
 * looked for meanwhile.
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
	arm(came == 0);
	printf("dma_stop_test: [%d] its driver dead%s with a page of its own under "
	       "way, at 0x%llx, and the page this task's after %lld ms: %u bytes of "
	       "what it wrote there changed%s\n", arm_n,
	       what == AS_IT_IS_REVOKED ? ", its capability being revoked," : "",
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

static int
check(void)
{
	natural_t	confined = DEVICE_DMA_UNCONFINED;
	struct uros_cap	last;

	if (!find_the_edu()) {
		printf("dma_stop_test: NOT ASKED -- it asks about QEMU's edu, and "
		       "there is not one on this board (--edu)\n");
		printf("dma_stop_test: 0 of 0 arms passed\n");
		return 0;
	}
	printf("dma_stop_test: the device is %02x:%02x.%u\n", edu >> 8,
	       (edu >> 3) & 0x1F, edu & 7);
	if (revoked_under_way(&confined)) {
		died_lent_under_way();
		if (confined != DEVICE_DMA_UNCONFINED)
			printf("dma_stop_test: [4] and [5] NOT ASKED -- an engine "
			       "isolates devices here, and an address a driver is "
			       "given does not say where the page is\n");
		else {
			died_with_its_own(4, INTO_ITS_OWN);
			died_with_its_own(5, AS_IT_IS_REVOKED);
		}
		had_again(confined, &last);
		asked_without_trust(confined, &last);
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

	if (!drives)
		printf("dma_stop_test: started\n");
	if (bootstrap_ports(bootstrap_port, &hostp, &master, &wired, &paged,
			    &security) != KERN_SUCCESS
	    || master == MACH_PORT_NULL) {
		printf("dma_stop_test: no master device port -- WRONG\n");
		if (!drives)
			printf("dma_stop_test: 0 of 7 arms passed -- WRONG\n");
		return 0;
	}
	return drives ? drive(argv[2][0] - '0') : check();
}
