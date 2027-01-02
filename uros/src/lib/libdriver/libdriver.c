/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 */

/*
 * libdriver.c -- the calls a module of chora makes (#963).  See libdriver.h.
 */

#include "libdriver.h"

#include <mach.h>
#include <mach/bootstrap.h>		/* bootstrap_ports() */
#include <mach/clock.h>			/* driver_now_ms() (#1227) */
#include <mach/clock_types.h>		/* URMACH_CAP_CLOCK, time since boot */
#include <device/device.h>		/* device_open(), the check (#964) */
#include <device/pci.h>
#include <mach/mach_interface.h>	/* urmach_task_set_name() */
#include <mach/message.h>
#include <mach/mach_traps.h>		/* urmach_cap_verify() (#970) */
#include <mach/mach_host.h>		/* urmach_memory_entry_size() (#970) */
#include <mach/thread_switch.h>
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <libcap.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "device_master.h"		/* the user half of device_master.defs */
#include "hal.h"			/* the user half of hal.defs */

/* How long driver_open() waits for the HAL's name: 200 depressed yields. */
#define DRIVER_HAL_TRIES	200

#define DRIVER_PAGE		4096u

/* ------------------------------------------------------------------ */
/*  Lines under the task's name                                         */
/* ------------------------------------------------------------------ */

/*
 * One printf() for the whole line, so that two threads of a driver -- the
 * module's and its interrupt thread -- cannot put their halves in each
 * other's lines.
 */
void
driver_log(const struct driver *d, const char *fmt, ...)
{
	char	line[512];	/* two addresses and a verdict fit (#978) */
	int	n;
	va_list	ap;

	n = snprintf(line, sizeof line, "%s: ", d->name[0] ? d->name : "chora");
	if (n < 0 || (size_t)n >= sizeof line)
		n = 0;
	va_start(ap, fmt);
	(void)vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
	va_end(ap);
	printf("%s\n", line);
}

void
driver_text(char *s)
{
	for (; *s != '\0'; s++)
		if (*s < ' ' || *s > '~')
			*s = '?';
}

/* ------------------------------------------------------------------ */
/*  Opening the device: name, master port, the HAL, the capability, the */
/*  claim                                                               */
/* ------------------------------------------------------------------ */

/*
 * The task's name is the device's, module@bb:dd.f, set before anything that
 * could fail says so -- a refusal below is a line under the name it refuses.
 * A name that does not fit is refused by the kernel, not cut (#963's first
 * step), and so it is here, before asking.
 */
static int
name_the_task(struct driver *d, const char *module)
{
	int		n;
	kern_return_t	kr;

	n = snprintf(d->name, sizeof d->name, DRIVER_TASK_NAME_FMT, module,
		     d->bus, d->slot, d->func);
	if (n < 0 || (size_t)n >= sizeof d->name) {
		d->name[0] = '\0';
		printf("chora: " DRIVER_TASK_NAME_FMT " is longer than a task's "
		       "name, %u characters\n", module, d->bus, d->slot, d->func,
		       (unsigned)(URMACH_TASK_NAME_MAX - 1));
		return -1;
	}
	kr = urmach_task_set_name(mach_task_self(), d->name,
				  (mach_msg_type_number_t)n);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "the kernel would not name this task: 0x%x", kr);
		return -1;
	}
	return 0;
}

/*
 * The device port, from bootstrap: the kernel's driver's port, which the
 * drivers' bootstrap port answers in bootstrap_ports()'s device slot (#964).
 * It takes the routines a driver calls, each bound to its claim, and not
 * device_open(), the debugger or the I/O ports.  d->master_device keeps its
 * name from when it was the master port.
 *
 * 🔴 AND THE DRIVER CHECKS IT, AS IT STARTS.  A driver that holds the master
 * port -- inherited from a parent's bootstrap port, as a task created by a -D
 * server's would be -- could open the boot disk under every filesystem.  The
 * master port opens the console, and the driver's port refuses it: a driver
 * whose port opens it says WRONG and stops, whoever started it.
 */
static security_token_t	no_token;

static int
take_master_device(struct driver *d)
{
	mach_port_t	console = MACH_PORT_NULL;
	mach_port_t	host = MACH_PORT_NULL, root_wired = MACH_PORT_NULL;
	mach_port_t	root_paged = MACH_PORT_NULL, security = MACH_PORT_NULL;
	kern_return_t	kr;

	kr = bootstrap_ports(bootstrap_port, &host, &d->master_device,
			     &root_wired, &root_paged, &security);
	if (MACH_PORT_VALID(host))
		(void)mach_port_deallocate(mach_task_self(), host);
	if (MACH_PORT_VALID(root_wired))
		(void)mach_port_deallocate(mach_task_self(), root_wired);
	if (MACH_PORT_VALID(root_paged))
		(void)mach_port_deallocate(mach_task_self(), root_paged);
	if (MACH_PORT_VALID(security))
		(void)mach_port_deallocate(mach_task_self(), security);
	if (kr != KERN_SUCCESS || !MACH_PORT_VALID(d->master_device)) {
		driver_log(d, "no device port (bootstrap_ports 0x%x): whoever "
			   "started this was not given the drivers' bootstrap "
			   "port", kr);
		return -1;
	}
	if (device_open(d->master_device, MACH_PORT_NULL, D_READ, no_token,
			(char *)"console", &console) == KERN_SUCCESS) {
		(void)device_close(console);
		(void)mach_port_deallocate(mach_task_self(), console);
		driver_log(d, "WRONG -- the port bootstrap gave it opens the "
			   "console: the master device port, which no driver "
			   "holds (#964)");
		return -1;
	}
	return 0;
}

/*
 * What the device is, from the HAL, which enumerates for everybody: reading
 * configuration space is itself something only a device's owner may do, so
 * a driver cannot find out what to claim by reading it (#511).
 */
static int
ask_the_hal(struct driver *d)
{
	mach_port_t	hal = MACH_PORT_NULL;
	unsigned int	vendor_device = 0, class_rev = 0, irq = 0;
	kern_return_t	kr;
	int		tries;

	for (tries = 0; tries < DRIVER_HAL_TRIES; tries++) {
		if (netname_look_up(name_server_port, "", (char *)"hal",
				    &hal) == KERN_SUCCESS)
			break;
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1);
	}
	if (!MACH_PORT_VALID(hal)) {
		driver_log(d, "the HAL never appeared");
		return -1;
	}
	kr = hal_get_device_info(hal, d->bus, d->slot, d->func,
				 &vendor_device, &class_rev, &irq);
	(void)mach_port_deallocate(mach_task_self(), hal);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "the HAL knows no device at %02x:%02x.%x (0x%x)",
			   d->bus, d->slot, d->func, kr);
		return -1;
	}
	d->vendor_device = vendor_device;
	d->class_rev = class_rev;
	return 0;
}

/* A clock asks for no privilege.  Two threads that come here first ask for the port
 * twice, and are given the same one. */
int64_t
driver_now_ms(void)
{
	static mach_port_t	clk = MACH_PORT_NULL;
	mach_port_t		it = __atomic_load_n(&clk, __ATOMIC_RELAXED);
	tvalspec_t		t;

	if (it == MACH_PORT_NULL) {
		mach_port_t	host = mach_host_self();
		kern_return_t	kr = host_get_clock_service(host, URMACH_CAP_CLOCK,
							    &it);

		(void)mach_port_deallocate(mach_task_self(), host);
		if (kr != KERN_SUCCESS)
			return -1;
		__atomic_store_n(&clk, it, __ATOMIC_RELAXED);
	}
	if (clock_get_time(it, &t) != KERN_SUCCESS)
		return -1;
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int
driver_open(struct driver *d, const char *module, natural_t bdf)
{
	kern_return_t	kr;

	memset(d, 0, sizeof *d);
	d->dma_reach = UINT64_MAX;	/* until driver_dma_reach() says (#417) */
	d->bdf  = bdf;
	d->bus  = (unsigned int)(bdf >> 8) & 0xFF;
	d->slot = (unsigned int)(bdf >> 3) & 0x1F;
	d->func = (unsigned int)bdf & 0x7;
	d->irq_port = MACH_PORT_NULL;
	d->lent_port = MACH_PORT_NULL;
	(void)pthread_mutex_init(&d->lent_lock, NULL);

	if (bdf > 0xFFFF) {
		printf("chora: %s: 0x%x is not a bus, slot and function\n",
		       module, (unsigned)bdf);
		return -1;
	}
	if (name_the_task(d, module) != 0 || take_master_device(d) != 0
	    || ask_the_hal(d) != 0)
		return -1;

	/*
	 * The capability for this one function (#982, #964), from this task's
	 * own port: the one its parent derived for it from what the parent may
	 * hand on (#743) -- the HAL, which wrote this address into it, or
	 * exec_server, for a parent that started chora with exec_load().  A
	 * class capability would let a driver claim any device of its class.
	 */
	kr = cap_request_to_drive(RESOURCE_PCI_FUNCTION, (uint64_t)d->bdf,
				  CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP
				  | CAP_OP_PCI_IRQ, &d->token);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "no capability for function %02x:%02x.%x: "
			   "cap_request 0x%x", d->bus, d->slot, d->func, kr);
		return -1;
	}

	/*
	 * 🔴 AND NOT FOR ANOTHER (#964).  The task's port was derived from a
	 * manifest naming this one function: one that names any function --
	 * chora's own, `required 12 any', had it been started without the
	 * HAL's -- would let it claim any device it was told.  The function
	 * beside its own, by the last bit, is asked, and must be refused.
	 */
	{
		struct uros_cap	other;
		natural_t	not_mine = d->bdf ^ 1;

		if (cap_request(RESOURCE_PCI_FUNCTION, (uint64_t)not_mine,
				CAP_OP_PCI_DMA_MAP | CAP_OP_PCI_MMIO_MAP
				| CAP_OP_PCI_IRQ, 0, &other) == KERN_SUCCESS) {
			driver_log(d, "WRONG -- a capability for function "
				   "%02x:%02x.%x, which is not its own: its "
				   "manifest names more than its device (#964)",
				   (unsigned)(not_mine >> 8),
				   (unsigned)((not_mine >> 3) & 0x1F),
				   (unsigned)(not_mine & 0x7));
			return -1;
		}
	}

	kr = device_claim(d->master_device, d->bdf, (char *)&d->token,
			  sizeof d->token);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "the claim on %02x:%02x.%x was refused: 0x%x",
			   d->bus, d->slot, d->func, kr);
		return -1;
	}
	driver_log(d, "claimed %02x:%02x.%x, %04x:%04x of class 0x%06x",
		   d->bus, d->slot, d->func, d->vendor_device & 0xFFFF,
		   d->vendor_device >> 16, (unsigned)(d->class_rev >> 8));
	return 0;
}

/* ------------------------------------------------------------------ */
/*  What a module has had, and the refusals of a test (#914)            */
/* ------------------------------------------------------------------ */

unsigned int
driver_refuse(struct driver *d, unsigned int n)
{
	return __atomic_exchange_n(&d->refuse, n, __ATOMIC_ACQ_REL);
}

/* Whether what is being asked for is what a test has refused. */
static int
refused(struct driver *d)
{
	unsigned int	n = __atomic_load_n(&d->refuse, __ATOMIC_ACQUIRE);

	while (n != 0)
		if (__atomic_compare_exchange_n(&d->refuse, &n, n - 1, 0,
						__ATOMIC_ACQ_REL,
						__ATOMIC_ACQUIRE))
			return n == 1;
	return 0;
}

static void
had(unsigned int *count)
{
	(void)__atomic_fetch_add(count, 1, __ATOMIC_RELAXED);
}

static void
gave_back(unsigned int *count)
{
	(void)__atomic_fetch_sub(count, 1, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------------ */
/*  Configuration space and regions                                     */
/* ------------------------------------------------------------------ */

kern_return_t
driver_config_read(const struct driver *d, unsigned int reg, uint32_t *value)
{
	unsigned int	v = 0;
	kern_return_t	kr;

	kr = device_pci_config_read(d->master_device, d->bus, d->slot,
				    d->func, reg, &v);
	if (kr == KERN_SUCCESS)
		*value = v;
	return kr;
}

kern_return_t
driver_config_write(const struct driver *d, unsigned int reg, uint32_t value)
{
	return device_pci_config_write(d->master_device, d->bus, d->slot,
				       d->func, reg, value);
}

/* The status half is written zero, which leaves what the device reports. */
kern_return_t
driver_bus_master(const struct driver *d, int on)
{
	uint32_t	command = 0;
	kern_return_t	kr;

	kr = driver_config_read(d, PCI_COMMAND, &command);
	command = (command & 0xFFFFu & ~PCI_CMD_BUS_MASTER) | PCI_CMD_MEM_ENABLE;
	if (on)
		command |= PCI_CMD_BUS_MASTER;
	if (kr == KERN_SUCCESS)
		kr = driver_config_write(d, PCI_COMMAND, command);
	if (kr != KERN_SUCCESS)
		driver_log(d, "its command register would not be written: 0x%x",
			   kr);
	return kr;
}

kern_return_t
driver_map_region(struct driver *d, unsigned int index, volatile void **va,
		  vm_size_t *size)
{
	vm_address_t	uva = 0;
	vm_size_t	rsize = 0;
	kern_return_t	kr;

	if (refused(d))
		return KERN_RESOURCE_SHORTAGE;
	kr = device_region_map(d->master_device, d->bdf, index,
			       mach_task_self(), &uva, &rsize);
	if (kr != KERN_SUCCESS)
		return kr;
	had(&d->held.regions);
	*va = (volatile void *)uva;
	*size = rsize;
	return KERN_SUCCESS;
}

kern_return_t
driver_map_bar(struct driver *d, unsigned int bar, volatile void **va,
	       vm_size_t *size)
{
	natural_t	index = 0;
	kern_return_t	kr;

	kr = device_region_of_bar(d->master_device, d->bdf, bar, &index);
	return kr == KERN_SUCCESS ? driver_map_region(d, index, va, size) : kr;
}

/* The kernel's answer for this device, as it gives it (#499). */
kern_return_t
driver_framebuffer(const struct driver *d, struct device_framebuffer *fb)
{
	return device_framebuffer(d->master_device, d->bdf, fb);
}

/*
 * The kernel answered the region's first byte and its exact size; what it
 * mapped is the whole pages around them, and that is what goes back.
 */
kern_return_t
driver_unmap_region(struct driver *d, volatile void *va, vm_size_t size)
{
	vm_address_t	start = (vm_address_t)va & ~(vm_address_t)(DRIVER_PAGE - 1);
	vm_address_t	end = ((vm_address_t)va + size + DRIVER_PAGE - 1)
			      & ~(vm_address_t)(DRIVER_PAGE - 1);
	kern_return_t	kr;

	kr = device_mmio_unmap(d->master_device, start, end - start,
			       mach_task_self());
	if (kr == KERN_SUCCESS)
		gave_back(&d->held.regions);
	return kr;
}

/* ------------------------------------------------------------------ */
/*  The interrupt, on a thread of its own                               */
/* ------------------------------------------------------------------ */

/*
 * One message per interrupt, a bare header (device_master.c), and after the
 * handler the line given back, whose device the handler has quieted.  A
 * message-signalled slot is masked by nobody, and the kernel is not called for
 * it: that was a call for each interrupt, which did nothing.
 */
static void *
interrupt_thread(void *arg)
{
	struct driver	*d = arg;
	struct {
		mach_msg_header_t	h;
		mach_msg_trailer_t	t;
	}		msg;
	kern_return_t	kr;

	for (;;) {
		kr = mach_msg(&msg.h, MACH_RCV_MSG, 0, sizeof msg, d->irq_port,
			      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		if (__atomic_load_n(&d->irq_ends, __ATOMIC_ACQUIRE))
			return NULL;	/* the port went, or is about to */
		if (kr != MACH_MSG_SUCCESS) {
			driver_log(d, "the interrupt port answered 0x%x, and "
				   "its thread stops", kr);
			return NULL;
		}
		d->irq_handler(d, d->irq_arg);
		if (!d->irq_message)
			(void)device_intr_enable(d->master_device, d->irq_slot);
	}
}

kern_return_t
driver_interrupt(struct driver *d, void (*handler)(struct driver *, void *),
		 void *arg)
{
	uint32_t	cfg = 0;
	natural_t	slot = 0;
	kern_return_t	kr, msix;
	int		rc;

	if (MACH_PORT_VALID(d->irq_port))
		return KERN_INVALID_ARGUMENT;	/* one interrupt per driver */
	if (refused(d))
		return KERN_RESOURCE_SHORTAGE;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&d->irq_port);
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * A message: entry 0 of the device's MSI-X table where it has one, its
	 * plain MSI where it has none (#977) -- the kernel chooses.  MAKE_SEND:
	 * the kernel keeps a send right made from this receive right, so none
	 * is inserted here.
	 */
	msix = device_msi_register(d->master_device, d->bus, d->slot, d->func,
				   0, d->irq_port, MACH_MSG_TYPE_MAKE_SEND,
				   &slot);
	if (msix == KERN_SUCCESS) {
		d->irq_slot = slot;
		d->irq_message = 1;
	} else {
		unsigned int line;

		kr = driver_config_read(d, 0x3C, &cfg);
		line = cfg & 0xFF;
		if (kr == KERN_SUCCESS && (line == 0 || line >= 16))
			kr = KERN_INVALID_ARGUMENT;
		if (kr == KERN_SUCCESS)
			kr = device_intr_register(d->master_device, line,
						  d->irq_port,
						  MACH_MSG_TYPE_MAKE_SEND);
		if (kr != KERN_SUCCESS) {
			driver_log(d, "no interrupt: a message answered 0x%x, and "
				   "INTx line %u 0x%x", msix, line, kr);
			(void)mach_port_mod_refs(mach_task_self(), d->irq_port,
						 MACH_PORT_RIGHT_RECEIVE, -1);
			d->irq_port = MACH_PORT_NULL;
			return kr;
		}
		d->irq_slot = line;
		d->irq_message = 0;
	}

	d->irq_handler = handler;
	d->irq_arg = arg;
	d->irq_ends = 0;
	rc = pthread_create(&d->irq_thread, NULL, interrupt_thread, d);
	if (rc != 0) {
		driver_log(d, "no thread for the interrupt: %d", rc);
		(void)device_intr_unregister(d->master_device, d->irq_slot);
		(void)mach_port_mod_refs(mach_task_self(), d->irq_port,
					 MACH_PORT_RIGHT_RECEIVE, -1);
		d->irq_port = MACH_PORT_NULL;
		return KERN_RESOURCE_SHORTAGE;
	}
	had(&d->held.interrupts);
	return KERN_SUCCESS;
}

/*
 * The kernel first, so that no more are sent; then the port, which ends the
 * receive that the thread is in, or the next one if it is in the handler.
 */
void
driver_interrupt_end(struct driver *d)
{
	if (!MACH_PORT_VALID(d->irq_port))
		return;
	(void)device_intr_unregister(d->master_device, d->irq_slot);
	__atomic_store_n(&d->irq_ends, 1, __ATOMIC_RELEASE);
	(void)mach_port_mod_refs(mach_task_self(), d->irq_port,
				 MACH_PORT_RIGHT_RECEIVE, -1);
	(void)pthread_join(d->irq_thread, NULL);
	d->irq_port = MACH_PORT_NULL;
	gave_back(&d->held.interrupts);
}

kern_return_t
driver_dma_reach(struct driver *d, uint64_t reach)
{
	kern_return_t	kr;

	kr = device_dma_reach(d->master_device, d->bdf, (vm_address_t)reach);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "the kernel would not take the device's DMA "
			   "reach, 0x%lx: 0x%x", (unsigned long)reach, kr);
		return kr;
	}
	d->dma_reach = reach;
	return KERN_SUCCESS;
}

kern_return_t
driver_dma_physical(struct driver *d)
{
	kern_return_t	kr = device_dma_identity(d->master_device, d->bdf);

	if (kr != KERN_SUCCESS)
		driver_log(d, "the device takes physical addresses, and the kernel "
			   "gives it others: 0x%x", kr);
	return kr;
}

kern_return_t
driver_dma_alloc(struct driver *d, vm_size_t size, struct driver_dma *out)
{
	vm_address_t	kva = 0, uva = 0, dma = 0;
	uint64_t	region = 0;	/* dma_region_id_t, a cap_u64_t in C */
	kern_return_t	kr;

	memset(out, 0, sizeof *out);
	if (refused(d))
		return KERN_RESOURCE_SHORTAGE;
	kr = device_dma_alloc(d->master_device, d->bdf, size, &kva, &dma,
			      &region);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "no DMA buffer of %lu bytes: 0x%x",
			   (unsigned long)size, kr);
		return kr;
	}
	if ((uint64_t)dma > d->dma_reach ||
	    d->dma_reach - (uint64_t)dma < size - 1) {
		driver_log(d, "the kernel placed a DMA buffer at device address "
			   "0x%lx, past the 0x%lx it was told the device "
			   "reaches: given back", (unsigned long)dma,
			   (unsigned long)d->dma_reach);
		(void)device_dma_free(d->master_device, d->bdf, kva, size);
		return KERN_RESOURCE_SHORTAGE;
	}
	kr = device_dma_map_user(d->master_device, kva, size, mach_task_self(),
				 &uva);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "a DMA buffer of %lu bytes would not map: 0x%x",
			   (unsigned long)size, kr);
		(void)device_dma_free(d->master_device, d->bdf, kva, size);
		return kr;
	}
	memset((void *)uva, 0, size);
	out->va = (volatile void *)uva;
	out->size = size;
	out->device_addr = (uint64_t)dma;
	out->kva = kva;
	had(&d->held.buffers);
	return KERN_SUCCESS;
}

void
driver_dma_free(struct driver *d, struct driver_dma *dma)
{
	kern_return_t	kr;

	if (dma->kva == 0)
		return;
	kr = vm_deallocate(mach_task_self(), (vm_address_t)dma->va, dma->size);
	if (kr != KERN_SUCCESS)
		driver_log(d, "the mapping of the DMA buffer at device address "
			   "0x%lx would not go: 0x%x",
			   (unsigned long)dma->device_addr, kr);
	kr = device_dma_free(d->master_device, d->bdf, dma->kva, dma->size);
	if (kr != KERN_SUCCESS)
		driver_log(d, "the DMA buffer at device address 0x%lx was not "
			   "given back, and stays allocated: 0x%x",
			   (unsigned long)dma->device_addr, kr);
	else
		gave_back(&d->held.buffers);
	memset(dma, 0, sizeof *dma);
}

void
driver_dma_leave(struct driver *d, struct driver_dma *dma)
{
	if (dma->kva == 0)
		return;
	gave_back(&d->held.buffers);
	memset(dma, 0, sizeof *dma);
}

kern_return_t
driver_dma_faults(const struct driver *d, struct driver_dma_faults *now)
{
	natural_t	confined = 0, count = 0, lost = 0, undrained = 0;
	vm_address_t	address = 0;
	kern_return_t	kr;

	memset(now, 0, sizeof *now);
	kr = device_dma_faults(d->master_device, d->bdf, &confined, &count,
			       &address, &lost, &undrained);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "the kernel would not say what it refused of the "
			   "device's DMA: 0x%x", kr);
		return kr;
	}
	now->confined = confined != 0;
	now->count = count;
	now->address = (uint64_t)address;
	now->lost = lost;
	now->undrained = undrained;
	return KERN_SUCCESS;
}

enum driver_dma_verdict
driver_dma_verdict(const struct driver_dma_faults *before,
		   const struct driver_dma_faults *after)
{
	if (!after->confined)
		return DRIVER_DMA_NOT_CONFINED;
	if (after->count != before->count)	/* modulo 2^32: != */
		return DRIVER_DMA_REFUSED;
	if (after->lost != before->lost)
		return DRIVER_DMA_UNKNOWN;
	return DRIVER_DMA_NOT_REFUSED;
}

/*
 * #970: the module's own clients -- see libdriver.h.
 */
kern_return_t
driver_client_port(struct driver *d, mach_port_t *port)
{
	mach_port_t	p = MACH_PORT_NULL, prev = MACH_PORT_NULL;
	kern_return_t	kr;

	if (!MACH_PORT_VALID(d->serve_set))
		return KERN_FAILURE;
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p);
	if (kr != KERN_SUCCESS)
		return kr;
	/* sync 1: not before the first send right is made, then at the last */
	kr = mach_port_request_notification(mach_task_self(), p,
					    MACH_NOTIFY_NO_SENDERS, 1, p,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE,
					    &prev);
	if (kr == KERN_SUCCESS && MACH_PORT_VALID(prev))
		(void)mach_port_deallocate(mach_task_self(), prev);
	if (kr == KERN_SUCCESS)
		kr = mach_port_move_member(mach_task_self(), p, d->serve_set);
	if (kr != KERN_SUCCESS) {
		driver_client_port_end(d, p);
		return kr;
	}
	*port = p;
	return KERN_SUCCESS;
}

void
driver_client_port_end(struct driver *d, mach_port_t port)
{
	kern_return_t	kr;

	kr = mach_port_mod_refs(mach_task_self(), port,
				MACH_PORT_RIGHT_RECEIVE, -1);
	if (kr != KERN_SUCCESS)
		driver_log(d, "a client's port 0x%x outlives its end: 0x%x",
			   (unsigned)port, kr);
}

/*
 * ⚠️ ASKED WHAT IT IS BEFORE IT IS MAPPED (#970).  vm_map() takes a port that
 * is no memory entry for a pager's: it sends it memory_object_init() and waits
 * for the answer, uninterruptibly -- and a client that lends chora's own
 * control port, or a port it keeps and never answers on, would have the
 * control thread wait for ever.  The host says, without anything being sent
 * to the port, whether it is an entry and how much it names, which is checked
 * against what is mapped rather than what the client said.
 */
kern_return_t
driver_map_lent(struct driver *d, mach_port_t entry, vm_size_t size,
		const volatile void **va)
{
	vm_address_t	addr = 0;
	vm_size_t	names = 0;
	kern_return_t	kr;

	kr = urmach_memory_entry_size(mach_host_self(), entry, &names);
	if (kr != KERN_SUCCESS || names < size) {
		driver_log(d, "refused what a client lent: %s", kr != KERN_SUCCESS
			   ? "no memory entry" : "an entry shorter than asked");
		return KERN_INVALID_ARGUMENT;
	}
	kr = vm_map(mach_task_self(), &addr, size, 0, TRUE, entry, 0, FALSE,
		    VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE);
	if (kr == KERN_SUCCESS)
		*va = (const volatile void *)addr;
	return kr;
}

void
driver_unmap_lent(struct driver *d, const volatile void *va, vm_size_t size)
{
	kern_return_t	kr;

	kr = vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)va,
			   size);
	if (kr != KERN_SUCCESS)
		driver_log(d, "the memory a client lent stays mapped: 0x%x", kr);
}

kern_return_t
driver_client_holds(const struct driver *d, const struct uros_cap *cap,
		    uint64_t sender, uint32_t type, uint64_t op)
{
	return urmach_cap_verify(cap, sender, type, (uint32_t)op,
				 (uint64_t)d->bdf);
}
