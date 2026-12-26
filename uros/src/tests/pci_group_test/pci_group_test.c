/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * pci_group_test -- devices whose requests carry one id have one domain, and
 * each what it was granted (#1179).
 *
 * What is behind a PCI bridge sends under the bridge's id, or under one that the
 * bridge puts in place, and an engine finds a domain by that: it cannot tell
 * such devices apart.  They go to one task, or to two that are both let
 * (CAP_OP_PCI_BESIDE), and share a domain, where each reaches what the other was
 * granted; and what one was granted goes with its claim, and no more.
 *
 * It needs a board with two of QEMU's devices behind one bridge
 * (run-x86_64.sh's --bridge): E, an edu, whose DMA engine is told an address and
 * a direction, and X, an xHCI controller, which no driver here takes and which
 * is only held and granted memory.  Elsewhere it says NOT ASKED.
 *
 * The same binary is two tasks, by argv[1]:
 *
 *	holder	claims X, let, has a buffer for it with a pattern in, says so
 *		under a name, tells who asks the address that X would use, and
 *		ends when told
 *	check	asks
 *
 *   [1] E is refused while another task holds X, asked for without leave to be
 *       beside another's, though X's holder has it;
 *   [2] and given with it;
 *   [3] a message E sends is delivered, where interrupts are remapped as where
 *       they are not -- first, since the kernel hands out each of its sixteen
 *       slots for messages once (#1183), and a full boot takes them all;
 *   [4] E reads a page of its own buffer: every byte of it comes;
 *   [5] and X's buffer, by the address given for X: they have one domain, and
 *       that is what the leave is about;
 *   [6] and not a page that neither was given;
 *   [7] once X's holder has ended, X's buffer is out of E's reach, and E's own is
 *       not;
 *   [8] and once E's claim has ended, with X held by this task, E's old buffer is
 *       out of reach, and X's new one is not: asked through a new claim of E.
 *
 * All of it where the kernel isolates devices.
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

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <servers/netname.h>
#include <servers/netname_wait.h>

#include <libcap.h>

#include "hal_server.h"			/* struct hal_device_info */
#include "hal.h"			/* hal_list_devices */
#include "device_master.h"

#define EDU_VENDOR_DEVICE	0x11E81234u
#define XHCI_VENDOR_DEVICE	0x000D1B36u	/* qemu-xhci */
#define HOLDER_NAME		"pci_group_holder"
#define ASK_MSG_ID		1179		/* where X's buffer is */
#define GO_MSG_ID		1180		/* and that is all */
#define OPS			(CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP | \
				 CAP_OP_PCI_IRQ | CAP_OP_PCI_UNCONFINED)
#define LET			(OPS | CAP_OP_PCI_BESIDE)
#define ARMS			8

/* edu's registers (docs/specs/edu.rst in QEMU 11.1.3), and its own buffer. */
#define EDU_INTR_STATUS		0x24u
#define EDU_INTR_RAISE		0x60u
#define EDU_INTR_ACK		0x64u
#define EDU_DMA_SRC		0x80u
#define EDU_DMA_DST		0x88u
#define EDU_DMA_COUNT		0x90u
#define EDU_DMA_CMD		0x98u
#define EDU_DMA_RUN		0x1u
#define EDU_DMA_TO_RAM		0x2u
#define EDU_BUF			0x40000u
#define EDU_RAISED		0x1179u

#define PAGE			4096u
/* The first page of the kernel's own image: given to no device, and not zero. */
#define NOT_GIVEN		0x100000u

/* What each page holds: no two alike in more than a few bytes.  And what is in
 * the one that E writes to, before it does. */
enum { LOADED = 0x11, E_PAGE = 0xA5, X_PAGE = 0x3C, X_AGAIN = 0x7E };
#define FILL			0xEEu

struct buffer {
	volatile uint8_t	*va;	/* here */
	uint64_t		at;	/* and for the device */
};

struct ask {				/* and its answer */
	mach_msg_header_t	head;
	uint64_t		at;
	char			trailer[64];
};

static mach_port_t		master;
static unsigned int		edu, xhci;
static volatile uint32_t	*regs;
static struct buffer		e;	/* LOADED, E_PAGE, and what came */
static int			asked, passed;

static const char *
bdf_str(unsigned int bdf, char *buf, size_t n)
{
	snprintf(buf, n, "%02x:%02x.%x", bdf >> 8, (bdf >> 3) & 0x1f, bdf & 7);
	return buf;
}

static uint8_t
pattern(unsigned int i, unsigned char who)
{
	return (uint8_t)((i * 7u) ^ (i >> 8) ^ who);
}

/* An edu and an xHCI controller on one bus that is behind a bridge, off the HAL's
 * list, the last of each: the board has one of each there, or none. */
static int
find_the_board(void)
{
	mach_port_t		hal = MACH_PORT_NULL;
	vm_offset_t		data = 0;
	mach_msg_type_number_t	cnt = 0;
	const struct hal_device_info *d;
	unsigned int		i, n = 0;

	if (netname_wait(name_server_port, "hal", &hal) != KERN_SUCCESS)
		return 0;
	if (hal_list_devices(hal, &data, &cnt, &n) != KERN_SUCCESS)
		n = 0;
	(void) mach_port_deallocate(mach_task_self(), hal);
	d = (const struct hal_device_info *)data;
	if (n > cnt / sizeof(*d))
		n = cnt / sizeof(*d);
	for (i = 0; i < n; i++) {
		unsigned int bdf = (d[i].bus << 8) | (d[i].slot << 3)
				   | d[i].func;

		if (d[i].vendor_device == EDU_VENDOR_DEVICE)
			edu = bdf;
		if (d[i].vendor_device == XHCI_VENDOR_DEVICE)
			xhci = bdf;
	}
	if (cnt != 0)
		(void) vm_deallocate(mach_task_self(), data, cnt);
	return (edu >> 8) != 0 && edu >> 8 == xhci >> 8;
}

static kern_return_t
claim_with(unsigned int bdf, uint64_t ops, struct uros_cap *tok)
{
	kern_return_t	kr;

	kr = cap_request(RESOURCE_PCI_FUNCTION, bdf, ops, 0, tok);
	if (kr == KERN_SUCCESS)
		kr = device_claim(master, bdf, (char *)tok, sizeof(*tok));
	return kr;
}

/* `pages' of memory for `bdf', mapped here. */
static kern_return_t
buffer_for(unsigned int bdf, unsigned int pages, struct buffer *b)
{
	vm_address_t	kva = 0, at = 0, uva = 0;
	uint64_t	region = 0;
	kern_return_t	kr;

	kr = device_dma_alloc(master, bdf, pages * PAGE, &kva, &at, &region);
	if (kr == KERN_SUCCESS)
		kr = device_dma_map_user(master, kva, pages * PAGE,
					 mach_task_self(), &uva);
	b->va = (volatile uint8_t *)uva;
	b->at = at;
	return kr;
}

static void
fill(volatile uint8_t *page, unsigned char who)
{
	unsigned int	i;

	for (i = 0; i < PAGE; i++)
		page[i] = pattern(i, who);
}

/* ---- the holder ---- */

static int
hold(void)
{
	mach_port_t	mine = MACH_PORT_NULL, sig = MACH_PORT_NULL;
	struct uros_cap	tok;
	struct buffer	x = { NULL, 0 };
	struct ask	m;
	kern_return_t	kr;

	if (!find_the_board())
		return 0;	/* and the other says so */

	kr = claim_with(xhci, LET, &tok);
	if (kr == KERN_SUCCESS)
		kr = buffer_for(xhci, 1, &x);
	if (kr != KERN_SUCCESS)
		printf("pci_group_test: the holder has no X, or no buffer for it: "
		       "0x%x -- WRONG\n", kr);
	else
		fill(x.va, X_PAGE);

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine)
	    != KERN_SUCCESS
	    || urmach_netname_signature(&sig) != KERN_SUCCESS
	    || netname_check_in(name_server_port, HOLDER_NAME, sig, mine)
	       != NETNAME_SUCCESS) {
		printf("pci_group_test: the holder has no name to be found by -- "
		       "WRONG\n");
		return 0;
	}
	for (;;) {
		memset(&m, 0, sizeof(m));
		if (mach_msg(&m.head, MACH_RCV_MSG, 0, sizeof(m), mine,
			     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)
		    != MACH_MSG_SUCCESS || m.head.msgh_id != ASK_MSG_ID)
			return 0;	/* and the claim ends with the task */
		m.head.msgh_bits = MACH_MSGH_BITS(
				MACH_MSGH_BITS_REMOTE(m.head.msgh_bits), 0);
		m.head.msgh_size = offsetof(struct ask, trailer);
		m.head.msgh_local_port = MACH_PORT_NULL;
		m.at = x.at;
		(void) mach_msg(&m.head, MACH_SEND_MSG, m.head.msgh_size, 0,
				MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
				MACH_PORT_NULL);
	}
}

/* ---- the one that asks ---- */

static void
arm(int ok)
{
	asked++;
	passed += ok != 0;
}

/* The address of X's buffer, from the task that has it; or zero. */
static uint64_t
ask_the_holder(mach_port_t holder)
{
	mach_port_t	reply = mach_reply_port();
	struct ask	m;

	memset(&m, 0, sizeof(m));
	m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					  MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.head.msgh_size = offsetof(struct ask, trailer);
	m.head.msgh_remote_port = holder;
	m.head.msgh_local_port = reply;
	m.head.msgh_id = ASK_MSG_ID;
	if (mach_msg(&m.head, MACH_SEND_MSG | MACH_RCV_MSG, m.head.msgh_size,
		     sizeof(m), reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)
	    != MACH_MSG_SUCCESS || m.head.msgh_id != ASK_MSG_ID)
		return 0;
	return m.at;
}

/* Tell the holder to end, and wait for the kernel to say that it has.  A dead
 * name comes after the kernel has ended the task's claims. */
static int
end_the_holder(mach_port_t holder)
{
	mach_port_t	death = MACH_PORT_NULL, previous = MACH_PORT_NULL;
	mach_msg_header_t go;
	kern_return_t	kr;
	struct {
		mach_dead_name_notification_t	n;
		char				trailer[64];
	} dn;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&death);
	if (kr == KERN_SUCCESS)
		kr = mach_port_request_notification(mach_task_self(), holder,
						    MACH_NOTIFY_DEAD_NAME, TRUE,
						    death,
						    MACH_MSG_TYPE_MAKE_SEND_ONCE,
						    &previous);
	if (kr != KERN_SUCCESS)
		return 0;
	if (MACH_PORT_VALID(previous))
		(void) mach_port_deallocate(mach_task_self(), previous);

	memset(&go, 0, sizeof(go));
	go.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	go.msgh_size = sizeof(go);
	go.msgh_remote_port = holder;
	go.msgh_id = GO_MSG_ID;
	if (mach_msg(&go, MACH_SEND_MSG, sizeof(go), 0, MACH_PORT_NULL,
		     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
		return 0;

	memset(&dn, 0, sizeof(dn));
	kr = mach_msg(&dn.n.not_header, MACH_RCV_MSG, 0, sizeof(dn), death,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	(void) mach_port_mod_refs(mach_task_self(), death,
				  MACH_PORT_RIGHT_RECEIVE, -1);
	return kr == KERN_SUCCESS
	    && dn.n.not_header.msgh_id == MACH_NOTIFY_DEAD_NAME
	    && urmach_notification_from_kernel(&dn.n.not_header);
}

/* E's registers, its decode and its bus mastering on, and three pages for it:
 * what a new claim of it needs. */
static kern_return_t
ready_the_edu(void)
{
	vm_address_t	va = 0;
	vm_size_t	size = 0;
	natural_t	cmd = 0;
	kern_return_t	kr;

	kr = device_pci_config_read(master, edu >> 8, (edu >> 3) & 0x1F, edu & 7,
				    PCI_COMMAND, &cmd);
	cmd = (cmd & 0xFFFFu) | PCI_CMD_MEM_ENABLE | PCI_CMD_BUS_MASTER;
	if (kr == KERN_SUCCESS)
		kr = device_pci_config_write(master, edu >> 8,
					     (edu >> 3) & 0x1F, edu & 7,
					     PCI_COMMAND, cmd);
	if (kr == KERN_SUCCESS)
		kr = device_region_map(master, edu, 0, mach_task_self(), &va,
				       &size);
	regs = (volatile uint32_t *)va;
	if (kr == KERN_SUCCESS)
		kr = buffer_for(edu, 3, &e);
	if (kr == KERN_SUCCESS) {
		fill(e.va, LOADED);
		fill(e.va + PAGE, E_PAGE);
	}
	return kr;
}

/* One page moved by the device, and its engine seen to stop. */
static int
edu_moves(uint64_t src, uint64_t dst, uint32_t direction)
{
	volatile uint64_t	*wide = (volatile uint64_t *)regs;
	int			waits;

	wide[EDU_DMA_SRC / 8] = src;
	wide[EDU_DMA_DST / 8] = dst;
	wide[EDU_DMA_COUNT / 8] = PAGE;
	wide[EDU_DMA_CMD / 8] = direction | EDU_DMA_RUN;
	for (waits = 0; waits < 1000; waits++) {
		if (!(wide[EDU_DMA_CMD / 8] & EDU_DMA_RUN))
			return 1;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
	}
	printf("pci_group_test: the device's engine did not stop -- WRONG\n");
	return 0;
}

/*
 * How many bytes of the page at `at' that is `who''s come, read by the device
 * and then copied into its third page.  A page that is all `LOADED' goes into
 * the device first: where the read is refused, and the device keeps what it had
 * or has zeros, none of the bytes counted is one left there by the last.
 */
static unsigned int
come_from(uint64_t at, unsigned char who)
{
	volatile uint8_t	*got = e.va + 2 * PAGE;
	unsigned int		i, n = 0;

	memset((void *)got, FILL, PAGE);
	if (!edu_moves(e.at, EDU_BUF, 0) || !edu_moves(at, EDU_BUF, 0)
	    || !edu_moves(EDU_BUF, e.at + 2 * PAGE, EDU_DMA_TO_RAM))
		return ~0u;
	for (i = 0; i < PAGE; i++)
		n += got[i] == pattern(i, who);
	return n;
}

/*
 * How many bytes came of the page at `at', which should be out of reach, whoever
 * has it by now: those that are neither zero, nor what the device had, nor what
 * was here before it wrote.
 */
static unsigned int
anything_from(uint64_t at)
{
	volatile uint8_t	*got = e.va + 2 * PAGE;
	unsigned int		i, n = 0;

	if (come_from(at, LOADED) == ~0u)
		return ~0u;
	for (i = 0; i < PAGE; i++)
		n += got[i] != 0 && got[i] != FILL
		     && got[i] != pattern(i, LOADED);
	return n;
}

/* [3] */
static void
a_message_arrives(void)
{
	mach_port_t	port = MACH_PORT_NULL;
	natural_t	slot = 0;
	kern_return_t	kr;
	uint32_t	status = 0;
	struct {
		mach_msg_header_t	h;
		mach_msg_trailer_t	t;
	} m;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
	if (kr == KERN_SUCCESS)
		kr = device_msi_register(master, edu >> 8, (edu >> 3) & 0x1F,
					 edu & 7, 0, port,
					 MACH_MSG_TYPE_MAKE_SEND, &slot);
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("pci_group_test: [3] no message for E: 0x%x -- WRONG\n",
		       kr);
		return;
	}
	regs[EDU_INTR_RAISE / 4] = EDU_RAISED;
	kr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), port,
		      5000, MACH_PORT_NULL);
	status = regs[EDU_INTR_STATUS / 4];
	regs[EDU_INTR_ACK / 4] = status;
	(void) device_intr_unregister(master, slot);
	(void) mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE,
				  -1);
	arm(kr == KERN_SUCCESS && status == EDU_RAISED);
	printf("pci_group_test: [3] E was told to raise 0x%x, and its message, slot "
	       "%u, %s: 0x%x, its status 0x%x%s\n", EDU_RAISED, (unsigned)slot,
	       kr == KERN_SUCCESS ? "arrived" : "did not arrive in 5 s", kr,
	       (unsigned)status,
	       kr == KERN_SUCCESS && status == EDU_RAISED ? "" : " -- WRONG");
}

static natural_t
refusals(natural_t *confined)
{
	natural_t	count = 0, lost = 0, undrained = 0;
	vm_address_t	address = 0;

	*confined = DEVICE_DMA_UNCONFINED;
	(void) device_dma_faults(master, edu, confined, &count, &address, &lost,
				 &undrained);
	return count;
}

static void
ask_all(mach_port_t holder, struct uros_cap *tok)
{
	uint64_t	x_at = ask_the_holder(holder), old;
	unsigned int	own, its, came;
	natural_t	before, after, confined;
	struct buffer	x = { NULL, 0 };
	kern_return_t	kr;
	int		ended;

	a_message_arrives();

	own = come_from(e.at + PAGE, E_PAGE);
	arm(own == PAGE);
	printf("pci_group_test: [4] E read a page of its own buffer, at 0x%llx, and "
	       "%u of its bytes came%s\n", (unsigned long long)(e.at + PAGE), own,
	       own == PAGE ? "" : " -- WRONG");

	its = come_from(x_at, X_PAGE);
	arm(x_at != 0 && its == PAGE);
	printf("pci_group_test: [5] and X's buffer, at 0x%llx, which another task "
	       "was given: %u came%s\n", (unsigned long long)x_at, its,
	       its == PAGE ? ", for they have one domain"
	       : " -- WRONG, they have one id and not one domain");

	before = refusals(&confined);
	came = anything_from(NOT_GIVEN);
	after = refusals(&confined);
	arm(came == 0);
	printf("pci_group_test: [6] and a page neither was given, at 0x%x: %u bytes "
	       "of it came, and the kernel counts %u refusals more%s\n", NOT_GIVEN,
	       came, (unsigned)(after - before),
	       came == 0 ? "" : " -- WRONG, the domain does not hold it");

	ended = end_the_holder(holder);
	own = come_from(e.at + PAGE, E_PAGE);
	came = anything_from(x_at);
	arm(ended && own == PAGE && came == 0);
	printf("pci_group_test: [7] X's holder %s: of X's buffer %u bytes came, and "
	       "of E's %u%s\n", ended ? "ended" : "could not be told to end", came,
	       own, ended && own == PAGE && came == 0 ? "" : " -- WRONG");

	/* Both of this task's now, and then E's claim ends by itself. */
	old = e.at + PAGE;
	kr = claim_with(xhci, OPS, &(struct uros_cap){ 0 });
	if (kr == KERN_SUCCESS)
		kr = buffer_for(xhci, 1, &x);
	if (kr == KERN_SUCCESS) {
		fill(x.va, X_AGAIN);
		kr = cap_revoke(tok->cap_id);
	}
	if (kr == KERN_SUCCESS)
		kr = claim_with(edu, OPS, tok);
	if (kr == KERN_SUCCESS)
		kr = ready_the_edu();
	if (kr != KERN_SUCCESS) {
		arm(0);
		printf("pci_group_test: [8] X was not had too, or E not claimed "
		       "again: 0x%x -- WRONG\n", kr);
		return;
	}
	its = come_from(x.at, X_AGAIN);
	came = anything_from(old);
	arm(its == PAGE && came == 0);
	printf("pci_group_test: [8] E's claim ended and X's did not: of E's old "
	       "buffer, at 0x%llx, %u bytes came, and of X's, at 0x%llx, %u%s\n",
	       (unsigned long long)old, came, (unsigned long long)x.at, its,
	       its == PAGE && came == 0 ? "" : " -- WRONG");
}

static int
check(void)
{
	struct uros_cap	tok;
	mach_port_t	holder = MACH_PORT_NULL;
	natural_t	confined;
	kern_return_t	kr;
	char		a[16], b[16];

	if (!find_the_board()) {
		printf("pci_group_test: NOT ASKED -- it asks about an edu and an "
		       "xHCI controller that are behind one PCI bridge "
		       "(--bridge)\n");
		printf("pci_group_test: 0 of 0 arms passed\n");
		return 0;
	}
	bdf_str(edu, a, sizeof(a));
	bdf_str(xhci, b, sizeof(b));
	kr = netname_wait(name_server_port, HOLDER_NAME, &holder);
	(void) refusals(&confined);
	if (kr == KERN_SUCCESS && holder != MACH_PORT_NULL
	    && confined == DEVICE_DMA_UNCONFINED) {
		(void) end_the_holder(holder);
		printf("pci_group_test: NOT ASKED -- %s and %s are behind one "
		       "bridge, and nothing isolates devices here\n", a, b);
		printf("pci_group_test: 0 of 0 arms passed\n");
		return 0;
	}

	kr = claim_with(edu, OPS, &tok);
	arm(kr == KERN_NO_ACCESS);
	printf("pci_group_test: [1] E, %s, was %s without leave to be beside "
	       "another's, while another task holds X, %s: 0x%x%s\n", a,
	       kr == KERN_SUCCESS ? "given" : "refused", b, kr,
	       kr == KERN_NO_ACCESS ? "" : " -- WRONG, each reaches the other's "
	       "buffers");
	kr = claim_with(edu, LET, &tok);
	if (kr == KERN_SUCCESS)
		kr = ready_the_edu();
	arm(kr == KERN_SUCCESS);
	printf("pci_group_test: [2] and %s with it: 0x%x%s\n",
	       kr == KERN_SUCCESS ? "given" : "not given, or no use", kr,
	       kr == KERN_SUCCESS ? "" : " -- WRONG");
	if (kr == KERN_SUCCESS)
		ask_all(holder, &tok);
	printf("pci_group_test: %d of %d arms passed%s\n", passed, ARMS,
	       passed == ARMS && asked == ARMS ? "" : " -- WRONG");
	return 0;
}

int
main(int argc, char **argv)
{
	mach_port_t	hostp = MACH_PORT_NULL, wired = MACH_PORT_NULL;
	mach_port_t	paged = MACH_PORT_NULL, security = MACH_PORT_NULL;
	int		holds = argc > 1 && strcmp(argv[1], "holder") == 0;

	if (!holds)
		printf("pci_group_test: started\n");
	if (bootstrap_ports(bootstrap_port, &hostp, &master, &wired, &paged,
			    &security) != KERN_SUCCESS
	    || master == MACH_PORT_NULL) {
		printf("pci_group_test: no master device port -- WRONG\n");
		if (!holds)
			printf("pci_group_test: 0 of %d arms passed -- WRONG\n",
			       ARMS);
		return 0;
	}
	return holds ? hold() : check();
}
