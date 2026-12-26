/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * pci_apart_test -- devices that nothing keeps apart go to one task, and a
 * claim does not reach what keeps the others apart (#1181).
 *
 * A device in a domain of its own can still write another's registers, where a
 * switch, or the device both are functions of, sends the request across by
 * itself: no engine sees it.  The kernel turns on what sends such a request up
 * to one, and where there is nothing to turn on it gives the devices to one
 * task at a time -- or to two, when the capabilities of both let them be beside
 * each other (CAP_OP_PCI_BESIDE).
 *
 * It needs a board that has some, and five of QEMU's xHCI controllers, which no
 * driver here takes: two behind the two ports of a switch (S1 and S2), two
 * functions of one device behind a root port (F0 and F1), and one alone behind
 * another (X), in the order of their addresses.  Elsewhere it says NOT ASKED.
 *
 * The same binary is two tasks, by argv[1]:
 *
 *	holder	claims S1, not let, and F0, let, says so under a name, and ends
 *		when told
 *	check	asks
 *
 *   [1] X, which is kept apart, is given while another task holds S1 and F0;
 *   [2] S2 is refused then, asked for with leave to be beside another's, which
 *       S1's holder has not;
 *   [3] so is F1 without it, which F0's holder has;
 *   [4] and F1 is given with it;
 *   [5] X's command register is written, and no other of its registers: its
 *       first BAR, its interrupt line, its PCI Express device control, whose
 *       top bit resets a function, and the first past 0xFF;
 *   [6] no bridge is claimed, nor an IOMMU where one is a function;
 *   [7] once the holder has ended, S1 and S2, F0 and F1 are given to this task,
 *       and S1 and F0, which the holder had mastering the bus, master it no
 *       more: a domain would not have stopped what they sent their neighbours;
 *   [8] X's command register, written by a second thread as the claim of X ends,
 *       is written while it stands or not at all: it says which;
 *   [9] X, a device of one function, is not claimed once more as function 1.
 *       A device may answer to all eight numbers; none of QEMU's does, and
 *       ablations/1181-widen-one-function-for-eight.patch has X do it.
 *
 * [1] to [4] and [7] are asked where the kernel isolates devices.
 */

#include <pthread.h>			/* [8]'s second thread */
#include <mach.h>
#include <mach/bootstrap.h>		/* bootstrap_ports() */
#include <mach/mach_traps.h>		/* mach_thread_self() */
#include <mach/cap_types.h>
#include <mach/message.h>
#include <mach/notify.h>
#include <mach/thread_info.h>
#include <mach/thread_switch.h>
#include <mach_init.h>			/* name_server_port */
#include <device/device_types.h>	/* DEVICE_DMA_UNCONFINED */
#include <device/pci.h>

#include <stdio.h>
#include <string.h>

#include <servers/netname.h>
#include <servers/netname_wait.h>

#include <libcap.h>

#include "hal_server.h"			/* struct hal_device_info */
#include "hal.h"			/* hal_list_devices */
#include "device_master.h"

#define XHCI_VENDOR_DEVICE	0x000D1B36u	/* qemu-xhci */
#define HOLDER_NAME		"pci_apart_holder"
#define GO_MSG_ID		1181
#define OPS			(CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP | \
				 CAP_OP_PCI_IRQ | CAP_OP_PCI_UNCONFINED)
#define LET			(OPS | CAP_OP_PCI_BESIDE)
#define MAX_KERNELS		16

/* The five, in the order of their addresses. */
enum { S1, S2, F0, F1, X, FIVE };

static mach_port_t	master;
static unsigned int	xhci[FIVE];
static unsigned int	kernels[MAX_KERNELS];	/* bridges, and IOMMUs */
static unsigned int	n_kernels, n_iommus;
static int		asked, passed;

static const char *
bdf_str(unsigned int bdf, char *buf, size_t n)
{
	snprintf(buf, n, "%02x:%02x.%x", bdf >> 8, (bdf >> 3) & 0x1f, bdf & 7);
	return buf;
}

static void
arm(int ok)
{
	asked++;
	passed += ok != 0;
}

/* The board's xHCI controllers, and what is the kernel's, off the HAL's list. */
static unsigned int
find_the_board(void)
{
	mach_port_t		hal = MACH_PORT_NULL;
	vm_offset_t		data = 0;
	mach_msg_type_number_t	cnt = 0;
	const struct hal_device_info *d;
	unsigned int		i, j, n = 0, found = 0;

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
		int iommu = PCI_CLASS_OF(d[i].class_rev) == PCI_CLASS_SYSTEM
			 && PCI_SUBCLASS_OF(d[i].class_rev)
			    == PCI_SUBCLASS_IOMMU;

		if ((iommu || (PCI_CLASS_OF(d[i].class_rev) == 0x06
			       && PCI_SUBCLASS_OF(d[i].class_rev) == 0x04))
		    && n_kernels < MAX_KERNELS) {
			kernels[n_kernels++] = bdf;
			n_iommus += iommu;
		}
		if (d[i].vendor_device != XHCI_VENDOR_DEVICE)
			continue;
		if (found < FIVE) {
			for (j = found; j > 0 && xhci[j - 1] > bdf; j--)
				xhci[j] = xhci[j - 1];
			xhci[j] = bdf;
		}
		found++;
	}
	if (cnt != 0)
		(void) vm_deallocate(mach_task_self(), data, cnt);
	return found;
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

static kern_return_t
claim(unsigned int bdf)
{
	struct uros_cap	tok;

	return claim_with(bdf, OPS, &tok);
}

static kern_return_t
claim_let(unsigned int bdf)
{
	struct uros_cap	tok;

	return claim_with(bdf, LET, &tok);
}

static kern_return_t
cfg_read(unsigned int bdf, unsigned int reg, natural_t *value)
{
	return device_pci_config_read(master, bdf >> 8, (bdf >> 3) & 0x1F,
				      bdf & 7, reg, value);
}

static kern_return_t
cfg_write(unsigned int bdf, unsigned int reg, natural_t value)
{
	return device_pci_config_write(master, bdf >> 8, (bdf >> 3) & 0x1F,
				       bdf & 7, reg, value);
}

/* The command register alone: what is written above it clears the device's
 * errors. */
static kern_return_t
bus_master(unsigned int bdf, int on)
{
	natural_t	cmd = 0;
	kern_return_t	kr = cfg_read(bdf, PCI_COMMAND, &cmd);

	cmd &= 0xFFFFu & ~PCI_CMD_BUS_MASTER;
	if (on)
		cmd |= PCI_CMD_BUS_MASTER;
	return kr == KERN_SUCCESS ? cfg_write(bdf, PCI_COMMAND, cmd) : kr;
}

/* ---- the holder ---- */

static int
hold(void)
{
	mach_port_t	mine = MACH_PORT_NULL, sig = MACH_PORT_NULL;
	kern_return_t	k1, k2;
	struct {
		mach_msg_header_t	head;
		char			trailer[64];
	} go;

	if (find_the_board() != FIVE)
		return 0;	/* and the other says so */

	k1 = claim(xhci[S1]);
	k2 = claim_let(xhci[F0]);
	if (k1 == KERN_SUCCESS)
		k1 = bus_master(xhci[S1], 1);
	if (k2 == KERN_SUCCESS)
		k2 = bus_master(xhci[F0], 1);
	if (k1 != KERN_SUCCESS || k2 != KERN_SUCCESS)
		printf("pci_apart_test: the holder could not take its two devices "
		       "and have them master the bus: 0x%x, 0x%x -- WRONG\n",
		       k1, k2);

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine)
	    != KERN_SUCCESS
	    || urmach_netname_signature(&sig) != KERN_SUCCESS
	    || netname_check_in(name_server_port, HOLDER_NAME, sig, mine)
	       != NETNAME_SUCCESS) {
		printf("pci_apart_test: the holder has no name to be found by -- "
		       "WRONG\n");
		return 0;
	}
	memset(&go, 0, sizeof(go));
	(void) mach_msg(&go.head, MACH_RCV_MSG, 0, sizeof(go), mine,
			MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	return 0;		/* and both claims end with the task */
}

/* ---- the one that asks ---- */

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

/* [2] to [4]: the device beside one that the holder has, asked for with leave to
 * be there or without; both have to have it. */
static void
beside_the_holder(int n, int held, int held_let, int other, int other_let)
{
	char		a[16], b[16];
	kern_return_t	kr = other_let ? claim_let(xhci[other])
				       : claim(xhci[other]);
	int		given = held_let && other_let;
	int		ok = kr == (given ? KERN_SUCCESS : KERN_NO_ACCESS);

	bdf_str(xhci[held], a, sizeof(a));
	bdf_str(xhci[other], b, sizeof(b));
	arm(ok);
	printf("pci_apart_test: [%d] %s, which nothing keeps apart from %s, was %s: "
	       "0x%x -- this task is%s let be beside another, and the one that holds "
	       "that is%s%s\n", n, b, a, kr == KERN_SUCCESS ? "given" : "refused",
	       kr, other_let ? "" : " not", held_let ? "" : " not",
	       ok ? "" : given ? " -- WRONG, both are" : " -- WRONG, not both are");
}

/* The offset of X's PCI Express capability, off its own list, or zero. */
static unsigned int
express_of(unsigned int bdf)
{
	natural_t	v = 0;
	unsigned int	at, hops;

	if (cfg_read(bdf, PCI_COMMAND, &v) != KERN_SUCCESS
	    || !((v >> 16) & PCI_STATUS_CAP_LIST)
	    || cfg_read(bdf, PCI_CAP_POINTER, &v) != KERN_SUCCESS)
		return 0;
	at = v & 0xFCu;
	for (hops = 0; hops < 48 && at >= 0x40; hops++) {
		if (cfg_read(bdf, at, &v) != KERN_SUCCESS)
			return 0;
		if ((v & 0xFFu) == PCI_CAP_ID_EXP)
			return at;
		at = (v >> 8) & 0xFCu;
	}
	return 0;
}

/* [5] */
static void
registers_a_claim_writes(void)
{
	unsigned int	express = express_of(xhci[X]);
	unsigned int	reg[] = { PCI_BAR0, PCI_INTERRUPT_LINE,
				  express != 0 ? express + 0x08 : PCI_CAP_POINTER,
				  PCI_EXT_CAP_FIRST };
	const unsigned int n = sizeof(reg) / sizeof(reg[0]);
	natural_t	was = 0, now = 0;
	unsigned int	i, open = 0;
	kern_return_t	kr;
	int		own;
	char		x[16];

	bdf_str(xhci[X], x, sizeof(x));
	own = bus_master(xhci[X], 1) == KERN_SUCCESS
	   && cfg_read(xhci[X], PCI_COMMAND, &now) == KERN_SUCCESS
	   && (now & PCI_CMD_BUS_MASTER)
	   && bus_master(xhci[X], 0) == KERN_SUCCESS
	   && cfg_read(xhci[X], PCI_COMMAND, &now) == KERN_SUCCESS
	   && !(now & PCI_CMD_BUS_MASTER);

	for (i = 0; i < n; i++) {
		if (cfg_read(xhci[X], reg[i], &was) != KERN_SUCCESS)
			continue;
		/* All of it but a function reset, in the one that has it. */
		kr = cfg_write(xhci[X], reg[i], ~was & 0xFFFF7FFFu);
		if (cfg_read(xhci[X], reg[i], &now) != KERN_SUCCESS)
			now = ~was;
		if (kr == KERN_NO_ACCESS && now == was)
			continue;
		printf("pci_apart_test: [5] register 0x%x of %s, written through "
		       "a claim, was answered 0x%x and reads 0x%x where it was "
		       "0x%x\n", reg[i], x, kr, (unsigned)now, (unsigned)was);
		(void) cfg_write(xhci[X], reg[i], was);
		open++;
	}
	arm(own && open == 0);
	if (own && open == 0)
		printf("pci_apart_test: [5] a claim of %s writes its command "
		       "register, and was refused the %u others asked for\n", x,
		       n);
	else
		printf("pci_apart_test: [5] a claim of %s %s its command register, "
		       "and %u of the %u others it asked for -- WRONG\n", x,
		       own ? "writes" : "does not write", open, n);
}

/* [6] */
static void
the_kernels_are_nobodys(void)
{
	unsigned int	i, given = 0;
	char		b[16];

	for (i = 0; i < n_kernels; i++)
		if (claim(kernels[i]) != KERN_NO_ACCESS)
			given++;
	arm(given == 0);
	printf("pci_apart_test: [6] %u bridges and %u IOMMU, %s the first: %u were "
	       "refused a claim, %u given%s\n", n_kernels - n_iommus, n_iommus,
	       bdf_str(kernels[0], b, sizeof(b)), n_kernels - given, given,
	       given == 0 ? "" : " -- WRONG, what is behind one is its holder's");
}

/* [9] */
static void
no_function_beside_the_one(void)
{
	unsigned int	bdf = xhci[X] | 1;
	kern_return_t	kr = claim(bdf);
	char		x[16], y[16];

	arm(kr == KERN_INVALID_ARGUMENT);
	printf("pci_apart_test: [9] %s, where %s says that it is alone, was "
	       "answered 0x%x%s\n", bdf_str(bdf, y, sizeof(y)),
	       bdf_str(xhci[X], x, sizeof(x)), kr,
	       kr == KERN_INVALID_ARGUMENT ? ": nothing is there"
	       : " -- WRONG, one device is claimed twice");
}

/* [7] */
static void
all_four_after_it(void)
{
	static const int four[] = { S1, S2, F0, F1 };
	natural_t	s1 = 0, f0 = 0;
	unsigned int	i, given = 0;
	int		quiet;

	for (i = 0; i < 4; i++)
		if (claim(xhci[four[i]]) == KERN_SUCCESS)
			given++;
	quiet = cfg_read(xhci[S1], PCI_COMMAND, &s1) == KERN_SUCCESS
	     && cfg_read(xhci[F0], PCI_COMMAND, &f0) == KERN_SUCCESS
	     && !((s1 | f0) & PCI_CMD_BUS_MASTER);
	arm(given == 4 && quiet);
	printf("pci_apart_test: [7] the holder ended, and this task was given %u "
	       "of the four; the two it had held read command 0x%x and 0x%x%s\n",
	       given, (unsigned)s1 & 0xFFFFu, (unsigned)f0 & 0xFFFFu,
	       given != 4 ? " -- WRONG" : quiet ? ", mastering the bus no more"
	       : " -- WRONG, still mastering the bus with no holder");
}

/* [8]: the register written once more, with the bus mastered. */
struct late_write {
	volatile mach_port_t	thread;	/* itself, once it is asking */
	natural_t		command;
	kern_return_t		kr;
};

static void *
late_writer(void *arg)
{
	struct late_write	*l = arg;

	l->thread = mach_thread_self();
	l->kr = cfg_write(xhci[X], PCI_COMMAND, l->command);
	return NULL;
}

/* Until the thread is blocked in its call, or gone, in two looks running. */
static void
until_it_is_inside(const volatile mach_port_t *thread)
{
	int	tries, still = 0;

	for (tries = 0; still < 2 && tries < 250; tries++) {
		thread_basic_info_data_t	info;
		mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;

		if (*thread != MACH_PORT_NULL
		    && (thread_info(*thread, THREAD_BASIC_INFO,
				    (thread_info_t)&info, &n) != KERN_SUCCESS
			|| info.run_state != TH_STATE_RUNNING))
			still++;
		else
			still = 0;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 20);
	}
}

static void
written_as_the_claim_ends(struct uros_cap *tok)
{
	struct late_write	l;
	pthread_t		th;
	natural_t		cmd = 0;
	kern_return_t		kr;
	int			ok;
	char			x[16];

	bdf_str(xhci[X], x, sizeof(x));
	memset(&l, 0, sizeof(l));
	kr = bus_master(xhci[X], 0);
	if (kr == KERN_SUCCESS)
		kr = cfg_read(xhci[X], PCI_COMMAND, &cmd);
	l.command = (cmd & 0xFFFFu) | PCI_CMD_BUS_MASTER;
	if (kr != KERN_SUCCESS || pthread_create(&th, NULL, late_writer, &l)) {
		arm(0);
		printf("pci_apart_test: [8] no command register or no thread to "
		       "ask it with: 0x%x -- WRONG\n", kr);
		return;
	}
	until_it_is_inside(&l.thread);
	kr = cap_revoke(tok->cap_id);
	(void) pthread_join(th, NULL);
	if (l.thread != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), l.thread);

	cmd = 0;
	if (kr == KERN_SUCCESS)
		kr = claim(xhci[X]);
	if (kr == KERN_SUCCESS)
		kr = cfg_read(xhci[X], PCI_COMMAND, &cmd);
	ok = kr == KERN_SUCCESS
	  && (l.kr == KERN_SUCCESS || l.kr == KERN_NO_ACCESS)
	  && (l.kr == KERN_SUCCESS) == ((cmd & PCI_CMD_BUS_MASTER) != 0);
	arm(ok);
	printf("pci_apart_test: [8] the command register of %s, written as its "
	       "claim ended, %s: 0x%x, and it reads 0x%x%s\n", x,
	       l.kr == KERN_SUCCESS ? "was written" : "was refused", l.kr,
	       (unsigned)cmd & 0xFFFFu, ok ? "" : " -- WRONG");
}

static int
check(void)
{
	struct uros_cap	token;
	mach_port_t	holder = MACH_PORT_NULL;
	natural_t	confined = DEVICE_DMA_UNCONFINED, count, lost, undrained;
	vm_address_t	address;
	unsigned int	found = find_the_board();
	kern_return_t	kr;
	char		x[16];

	if (found != FIVE) {
		printf("pci_apart_test: NOT ASKED -- %u xHCI controllers, and it "
		       "asks about five: two behind a switch, two functions of "
		       "one device, and one by itself (--switch)\n", found);
		printf("pci_apart_test: 0 of 0 arms passed\n");
		return 0;
	}
	kr = netname_wait(name_server_port, HOLDER_NAME, &holder);
	if (kr != KERN_SUCCESS || holder == MACH_PORT_NULL) {
		printf("pci_apart_test: the holder was not found: 0x%x\n"
		       "pci_apart_test: 0 of 9 arms passed -- WRONG\n", kr);
		return 0;
	}

	bdf_str(xhci[X], x, sizeof(x));
	kr = claim_with(xhci[X], OPS, &token);
	(void) device_dma_faults(master, xhci[X], &confined, &count, &address,
				 &lost, &undrained);
	if (confined == DEVICE_DMA_UNCONFINED) {
		printf("pci_apart_test: [1] to [4] and [7] NOT ASKED -- nothing "
		       "isolates devices here\n");
	} else {
		arm(kr == KERN_SUCCESS);
		printf("pci_apart_test: [1] %s, which is kept apart, was %s\n", x,
		       kr == KERN_SUCCESS ? "given" : "refused -- WRONG");
		beside_the_holder(2, S1, 0, S2, 1);
		beside_the_holder(3, F0, 1, F1, 0);
		beside_the_holder(4, F0, 1, F1, 1);
	}
	registers_a_claim_writes();
	the_kernels_are_nobodys();
	if (!end_the_holder(holder)) {
		arm(0);
		printf("pci_apart_test: [7] the holder could not be told to end, "
		       "or its death waited for -- WRONG\n");
	} else if (confined != DEVICE_DMA_UNCONFINED)
		all_four_after_it();
	written_as_the_claim_ends(&token);
	no_function_beside_the_one();
	printf("pci_apart_test: %d of %d arms passed%s\n", passed, asked,
	       passed == asked ? "" : " -- WRONG");
	return 0;
}

int
main(int argc, char **argv)
{
	mach_port_t	hostp = MACH_PORT_NULL, wired = MACH_PORT_NULL;
	mach_port_t	paged = MACH_PORT_NULL, security = MACH_PORT_NULL;
	int		holds = argc > 1 && strcmp(argv[1], "holder") == 0;

	if (!holds)
		printf("pci_apart_test: started\n");
	if (bootstrap_ports(bootstrap_port, &hostp, &master, &wired, &paged,
			    &security) != KERN_SUCCESS
	    || master == MACH_PORT_NULL) {
		printf("pci_apart_test: no master device port -- WRONG\n");
		if (!holds)
			printf("pci_apart_test: 0 of 9 arms passed -- WRONG\n");
		return 0;
	}
	return holds ? hold() : check();
}
