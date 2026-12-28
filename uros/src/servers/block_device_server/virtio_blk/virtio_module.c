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
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * virtio_module.c — Virtio-blk driver module
 *
 * Implements block_driver_ops for virtio-blk PCI legacy transport.
 * All virtio HW logic from the original virtio_blk.c lives here.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/mach_port.h>
#include <mach/thread_switch.h>		/* #697: a request waited for asleep */
#include <mach/mach_host.h>
#include <mach/clock.h>
#include <mach/clock_types.h>
#include <sa_mach.h>
#include <device/device.h>
#include <device/device_types.h>
#include <stdio.h>
#include "../block_server.h"
#include "virtio_module.h"
#include <device/pci.h>
#include "device_master.h"

/*
 * ⚠️ The region id is answered and discarded here.  It exists so a buffer's
 * OWNER can be given a capability naming it (#432), and this driver is the
 * owner of its own buffers: nobody else ever asks to map them.  Named rather
 * than passed as a null so that the day one of these is handed to another
 * server, the line that has to change is visible.
 */
static uint64_t unused_region;

/* PCI configuration registers */
/* The configuration header comes from <device/pci.h> (#427). */

/* Static state — one virtio-blk controller */
/*
 * 🔴 ONE STATE PER CONTROLLER, and it used to be ONE STATE.
 *
 * `probe' hands the framework a pointer through *priv, and the framework
 * keeps it in ctrl->priv for the life of that controller.  A single static
 * instance meant every controller was handed the SAME pointer, so the second
 * probe overwrote the first controller's ABAR, its port table, its DMA
 * addresses and its disk geometry -- while the first controller's partitions
 * were already registered and pointing at it.
 *
 * ⚠️ Invisible on i386 and on the default board, where there is exactly one
 * virtio controller and a singleton is indistinguishable from a correct
 * allocation.  q35 is what exposed it: that chipset has its own AHCI at
 * 0:31.2 besides the one the command line adds, so a boot there probes twice.
 *
 * 🔑 And the way it announced itself was not a crash.  The second probe found
 * no drive, failed, and left the shared state describing a port with nothing
 * on it -- so the FIRST controller's next read timed out with SSTS=0 and the
 * command engine stopped, on a port that had reported a disk and a running
 * engine minutes earlier.  The register dump is what named it: hardware that
 * says "no device" about a device it had just identified is not hardware
 * that changed its mind.
 *
 * The slot is taken but not committed until probe succeeds, so a controller
 * that fails to come up does not consume one.  Probes are sequential.
 */
static struct virtio_state virtio_st[MAX_CONTROLLERS];
static unsigned virtio_n_states;


/* ================================================================
 * I/O port accessors
 * ================================================================ */

/*
 * 🔴 WHAT A REFUSAL DOES HERE, DECIDED (#570) -- and the next driver that
 * reaches for device_io_port_read/write should copy this, not what was here.
 *
 * This is a legacy virtio device, so every register is an x86 I/O port, and
 * on x86-64 ring 3 cannot execute `in' or `out': each access is an RPC to the
 * device master, which checks it (check_io_port, device_master.c) and may say
 * no -- the port is inside another task's claimed BAR, or the master port is
 * not one.  The accessors used to discard that answer, and the MIG stub does
 * not write the out-parameter when the call fails, so a refused read handed
 * the driver whatever was on its stack -- a plausible queue size, a plausible
 * feature word -- and a refused write was simply taken as done.
 *
 * What they do now, three things, and each one is there for a reason:
 *
 *   1. A refused READ returns all ones, never an uninitialised value: it is
 *      what a read of an absent device gives, and so what a check written
 *      for "no device" already distrusts.  (uart.so does the same, #497.)
 *   2. The first refusal is SAID, once per controller, with the port, the
 *      register and the kernel's answer: a refusal nobody reads is #552.
 *   3. And it is LATCHED: from then on the accessors do not touch the device
 *      at all, reads answer all ones and writes are dropped.  A driver that
 *      went on programming a device the kernel had just refused it would be
 *      half-configuring hardware from values it knows are not register
 *      values.  The latch is in the accessors, not at the call sites, so that
 *      "stop" does not depend on every one of forty calls remembering to.
 *
 * What the call sites still owe is to look at the latch before they USE a
 * value: vio_refused_p() at the four places a read decides something -- the
 * queue size before it sizes an allocation, the capacity before it is
 * believed, a request before its notify is waited on, and while it is
 * (vio_wait_used(), #697).
 */
static void
vio_refused(struct virtio_state *st, const char *what, unsigned int off,
	    unsigned int size, kern_return_t kr)
{
	if (st->refused != KERN_SUCCESS)
		return;
	st->refused = kr;
	printf("virtio %u:%u.%u: the kernel refused a %u-byte %s of port 0x%x "
	       "(register +0x%x, kr=%d) — this controller stops here; nothing "
	       "it reads from now on is a register value (#570)\n",
	       st->pci_bus, st->pci_slot, st->pci_func, size, what,
	       st->iobase + off, off, (int)kr);
}

static inline int
vio_refused_p(const struct virtio_state *st)
{
	return st->refused != KERN_SUCCESS;
}

static uint32_t
vio_read(struct virtio_state *st, unsigned int off, unsigned int size)
{
	unsigned int	val = 0xFFFFFFFFu;
	kern_return_t	kr;

	if (vio_refused_p(st))
		return 0xFFFFFFFFu;
	kr = device_io_port_read(st->master_device, st->iobase + off, size,
				 &val);
	if (kr != KERN_SUCCESS) {
		vio_refused(st, "read", off, size, kr);
		return 0xFFFFFFFFu;
	}
	return val;
}

static void
vio_write(struct virtio_state *st, unsigned int off, unsigned int size,
	  uint32_t val)
{
	kern_return_t	kr;

	if (vio_refused_p(st))
		return;
	kr = device_io_port_write(st->master_device, st->iobase + off, size,
				  val);
	if (kr != KERN_SUCCESS)
		vio_refused(st, "write", off, size, kr);
}

static inline uint32_t
vio_read32(struct virtio_state *st, unsigned int off)
{
	return vio_read(st, off, 4);
}

static inline uint16_t
vio_read16(struct virtio_state *st, unsigned int off)
{
	return (uint16_t)vio_read(st, off, 2);
}

static inline uint8_t
vio_read8(struct virtio_state *st, unsigned int off)
{
	return (uint8_t)vio_read(st, off, 1);
}

static inline void
vio_write32(struct virtio_state *st, unsigned int off, uint32_t val)
{
	vio_write(st, off, 4, val);
}

static inline void
vio_write16(struct virtio_state *st, unsigned int off, uint16_t val)
{
	vio_write(st, off, 2, val);
}

static inline void
vio_write8(struct virtio_state *st, unsigned int off, uint8_t val)
{
	vio_write(st, off, 1, val);
}

/* ================================================================
 * PCI match — virtio-blk (vendor 0x1AF4, device 0x1001 or 0x1042)
 * ================================================================ */

static int
virtio_match(unsigned int vendor_device, unsigned int class_rev)
{
	unsigned int vendor = vendor_device & 0xFFFF;
	unsigned int devid  = (vendor_device >> 16) & 0xFFFF;

	(void)class_rev;
	return vendor == VIRTIO_PCI_VENDOR &&
	       (devid == VIRTIO_PCI_DEVICE_BLK_TRANS ||
		devid == VIRTIO_PCI_DEVICE_BLK_MODERN);
}

/* ================================================================
 * Where the device configuration begins
 * ================================================================ */

/*
 * 🔴 ASKED OF THE DEVICE, not assumed (#520).
 *
 * The legacy virtio-pci header grows two 16-bit MSI-X vector fields at offset
 * 0x14 when MSI-X is enabled on the function, pushing the device-specific
 * configuration from 0x14 to 0x18.  This driver assumed 0x14, which was right
 * on i386 -- where there is no MSI-X to enable -- and wrong here.
 *
 * ⚠️ And "enabled" is not "present".  Every virtio device QEMU builds OFFERS
 * MSI-X; what moves the registers is the enable bit in the capability's
 * control word, which some other task may have set.  It was irq_claim_test:
 * it walks every device on bus 0 offering each one a vector, ten tasks before
 * this driver starts.  So this reads the bit rather than reasoning about who
 * might have set it.
 */
static unsigned int
virtio_config_offset(struct virtio_state *st)
{
	unsigned int	cap, hdr, reg;

	/* Capabilities are optional; without the list there is no MSI-X. */
	if (device_pci_config_read(st->master_device, st->pci_bus,
				   st->pci_slot, st->pci_func,
				   PCI_COMMAND, &reg) != KERN_SUCCESS
	    || !(reg & (PCI_STATUS_CAP_LIST << 16)))
		return VIRTIO_PCI_CONFIG;

	if (device_pci_config_read(st->master_device, st->pci_bus,
				   st->pci_slot, st->pci_func,
				   PCI_CAP_POINTER, &reg) != KERN_SUCCESS)
		return VIRTIO_PCI_CONFIG;

	cap = reg & 0xFC;

	/*
	 * ⚠️ Bounded, and not by trusting the list to end.  A device whose
	 * next-pointer loops would spin here forever; forty-eight is more
	 * capabilities than a function can hold in the 192 bytes available to
	 * them, so reaching it means the list is malformed.
	 */
	for (hdr = 0; cap >= 0x40 && hdr < 48; hdr++) {
		if (device_pci_config_read(st->master_device, st->pci_bus,
					   st->pci_slot, st->pci_func,
					   cap, &reg) != KERN_SUCCESS)
			break;

		if ((reg & 0xFF) == PCI_CAP_ID_MSIX)
			return (reg & (PCI_MSIX_CTL_ENABLE << 16))
				? VIRTIO_PCI_CONFIG_MSIX
				: VIRTIO_PCI_CONFIG;

		cap = (reg >> 8) & 0xFC;
	}

	return VIRTIO_PCI_CONFIG;
}

/* ================================================================
 * Virtqueue setup
 * ================================================================ */

static int
virtqueue_setup(struct virtio_state *st)
{
	kern_return_t kr;
	unsigned int used_off;

	vio_write16(st, VIRTIO_PCI_QUEUE_SEL, 0);

	st->vq_size = vio_read16(st, VIRTIO_PCI_QUEUE_SIZE);
	if (vio_refused_p(st))
		return -1;		/* 0xFFFF is not a queue size (#570) */
	if (st->vq_size == 0) {
		printf("virtio: queue 0 size is 0\n");
		return -1;
	}
	printf("virtio: queue 0 size = %u\n", st->vq_size);

	st->vq_alloc_size = VRING_TOTAL_SIZE(st->vq_size);
	st->vq_alloc_size = (st->vq_alloc_size + 4095u) & ~4095u;

	/*
	 * 🔴 THIS DEVICE MUST BE PROGRAMMED WITH PHYSICAL ADDRESSES, and it is
	 * the SPECIFICATION that says so, not a limitation of this driver.
	 *
	 * The legacy virtio interface has no VIRTIO_F_ACCESS_PLATFORM to
	 * negotiate, so there is no exchange in which a device could be told
	 * that an address means something other than a physical one.  QEMU
	 * says the same thing from its side: it refuses `iommu_platform=on' on
	 * anything but a modern-only device, and its transitional virtio-blk
	 * does its DMA outside the emulated IOMMU entirely.
	 *
	 * ⚠️ WITHOUT THIS LINE THE SYMPTOM IS `virtio: request timeout' AND
	 * NOTHING ELSE.  #432 stage 3e made device_dma_alloc answer an IOVA;
	 * this device writes that number onto the bus as a physical address,
	 * the transfer lands on memory nobody mapped, and the queue never
	 * completes.  There is no fault, because the device did exactly what
	 * it was told.
	 *
	 * 🔑 The queue and the buffers are still granted, for a device whose
	 * DMA goes through the engine; this one's does not, and reaches whatever
	 * it is told.  So the kernel treats it as one that nothing confines: it
	 * stops it with this task's claim, and asks this server before a buffer
	 * that it was lent goes back (#1216).  Closing that gap means virtio
	 * 1.0, which is a rewrite of this file and not a line of it.
	 */
	kr = device_dma_identity(st->master_device, VIRTIO_BDF(st));
	if (kr != KERN_SUCCESS) {
		printf("virtio: could not ask for physical addresses (kr=%d) "
		       "— a legacy device cannot use any other kind\n", kr);
		return -1;
	}

	kr = device_dma_alloc(st->master_device, VIRTIO_BDF(st),
			      st->vq_alloc_size,
			      &st->vq_kva, &st->vq_dma, &unused_region);
	if (kr != KERN_SUCCESS) {
		printf("virtio: vq alloc failed (%lu bytes)\n",
		       (unsigned long) st->vq_alloc_size);
		return -1;
	}
	kr = device_dma_map_user(st->master_device, st->vq_kva,
				 st->vq_alloc_size,
				 mach_task_self(), &st->vq_uva);
	if (kr != KERN_SUCCESS) {
		printf("virtio: vq map failed\n");
		return -1;
	}

	memset((void *)st->vq_uva, 0, st->vq_alloc_size);

	st->vq_desc  = (struct vring_desc *)st->vq_uva;
	st->vq_avail = (struct vring_avail *)(st->vq_uva +
			VRING_AVAIL_OFFSET(st->vq_size));
	used_off = VRING_USED_OFFSET(st->vq_size);
	st->vq_used  = (struct vring_used *)(st->vq_uva + used_off);

	printf("virtio: vq at 0x%08lX  desc=+0  avail=+0x%X  used=+0x%X\n",
	       (unsigned long) st->vq_dma,
	       VRING_AVAIL_OFFSET(st->vq_size), used_off);

	vio_write32(st, VIRTIO_PCI_QUEUE_PFN, st->vq_dma / VRING_ALIGN);

	/* Request header + status DMA buffer (1 page) */
	kr = device_dma_alloc(st->master_device, VIRTIO_BDF(st), 4096,
			      &st->req_kva, &st->req_dma, &unused_region);
	if (kr != KERN_SUCCESS) {
		printf("virtio: req alloc failed\n");
		return -1;
	}
	kr = device_dma_map_user(st->master_device, st->req_kva, 4096,
				 mach_task_self(), &st->req_uva);
	if (kr != KERN_SUCCESS) {
		printf("virtio: req map failed\n");
		return -1;
	}

	/* Data DMA buffer */
	kr = device_dma_alloc(st->master_device, VIRTIO_BDF(st),
			      DATA_BUF_SIZE,
			      &st->data_kva, &st->data_dma, &unused_region);
	if (kr != KERN_SUCCESS) {
		printf("virtio: data alloc failed\n");
		return -1;
	}
	kr = device_dma_map_user(st->master_device, st->data_kva,
				 DATA_BUF_SIZE,
				 mach_task_self(), &st->data_uva);
	if (kr != KERN_SUCCESS) {
		printf("virtio: data map failed\n");
		return -1;
	}

	st->last_used_idx = 0;
	return 0;
}

/* ================================================================
 * Submit a single virtio-blk request (polling)
 * ================================================================ */

/*
 * #697: what a request is waited for.  The device says it has finished by
 * moving the used ring's index, and the wait ends on that, or on the device
 * being gone -- never on a count.  It was 10,000,000 pause instructions, a
 * deadline in disguise: how long they last is what a pause costs on the
 * processor and under the hypervisor, and how much of the host the virtual
 * processor is given, and a slow runner ran them out twice in one job --
 * cap_test got D_IO_ERROR for reads the device would have completed.
 *
 * A short spin first, where a request the device finishes at once ends.
 * Then the wait sleeps VIO_WAIT_LOOK_MS between looks, asks the device at each
 * look whether the kernel still lets this driver reach it (#570), and gives up
 * only after VIO_WAIT_DEADLINE_S on the kernel's REALTIME_CLOCK: the bound
 * Linux's block layer gives a request by default, long enough that running
 * out means the device is broken, not slow.  How many polls the spin makes is
 * a matter of latency only -- a request still pending after them is waited
 * for by the sleeps, against the same deadline.
 */
#define VIO_WAIT_SPINS		100000
#define VIO_WAIT_LOOK_MS	1
#define VIO_WAIT_DEADLINE_S	30

static inline int
vio_used_moved(const struct virtio_state *st)
{
	return ((volatile struct vring_used *)st->vq_used)->idx
	    != st->last_used_idx;
}

/* Milliseconds on `clk', or -1 if the clock did not answer. */
static int
vio_clock_ms(mach_port_t clk, uint64_t *ms)
{
	tvalspec_t	t;

	if (clock_get_time(clk, &t) != KERN_SUCCESS)
		return -1;
	*ms = (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
	return 0;
}

/* 0 once the used ring has moved; -1, said, when it is not going to. */
static int
vio_wait_used(struct virtio_state *st)
{
	mach_port_t	host, clk = MACH_PORT_NULL;
	uint64_t	start, now;
	unsigned int	spins;
	kern_return_t	kr;
	int		r;

	for (spins = 0; spins < VIO_WAIT_SPINS; spins++) {
		if (vio_used_moved(st))
			return 0;
		__asm__ volatile("pause" ::: "memory");
	}

	host = mach_host_self();
	kr = host_get_clock_service(host, REALTIME_CLOCK, &clk);
	(void) mach_port_deallocate(mach_task_self(), host);
	if (kr == KERN_SUCCESS && vio_clock_ms(clk, &start) != 0)
		kr = KERN_FAILURE;
	if (kr != KERN_SUCCESS) {
		printf("virtio: a request is still pending and there is no "
		       "clock to bound the wait for it (kr=%d) -- refused "
		       "rather than waited for without end (#697)\n",
		       (int)kr);
		r = -1;
	} else {
		for (;;) {
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_WAIT,
					     VIO_WAIT_LOOK_MS);
			if (vio_used_moved(st)) {
				r = 0;
				break;
			}
			/* A register, which a device taken away refuses. */
			(void) vio_read8(st, VIRTIO_PCI_STATUS);
			if (vio_refused_p(st)) {
				r = -1;
				break;
			}
			if (vio_clock_ms(clk, &now) != 0) {
				printf("virtio: the clock stopped answering "
				       "while a request was pending (#697)\n");
				r = -1;
				break;
			}
			if (now < start)
				start = now;	/* the clock was set back */
			if (now - start >= VIO_WAIT_DEADLINE_S * 1000u) {
				printf("virtio: request timeout -- the used "
				       "ring did not move in %u ms (#697)\n",
				       (unsigned int)(now - start));
				r = -1;
				break;
			}
		}
	}
	if (clk != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), clk);
	return r;
}

/*
 * One request, with the data carried by `n_seg' descriptors rather than one
 * (#529).
 *
 * 🔑 The chain was already the general shape: header, data, status, linked by
 * `next'.  Scatter-gather is that chain with the middle repeated, so this is
 * the one submission path and the single-buffer case below is a caller of it
 * with one segment.  Two copies of a descriptor ring, kept in step by whoever
 * remembers, is what this tree keeps paying for.
 *
 * The segments arrive already translated for this controller -- the block
 * server ran each one through blk_dma_for(), which asks the KERNEL to match
 * the page against the capabilities this controller holds.  For a legacy
 * virtio device that answer is the physical address itself (see the note on
 * device_dma_identity() in virtio_probe), but it is still an answer: a page no
 * capability covers does not come back, so the authorisation happens whether
 * or not there is a translation to perform.
 */
static int
virtio_blk_request_sg(struct virtio_state *st, uint32_t type, uint64_t sector,
		      const uint64_t *seg_addr, const unsigned int *seg_len,
		      unsigned int n_seg)
{
	struct virtio_blk_req_hdr *hdr;
	uint8_t *status_ptr;
	unsigned int i, status_idx;

	if (n_seg == 0)
		return -1;

	/* A controller the kernel has refused is not driven (#570). */
	if (vio_refused_p(st))
		return -1;

	/*
	 * ⚠️ Refused, not truncated.  A short chain would read part of what was
	 * asked for and report success, which is the failure this server cannot
	 * see: the caller gets a buffer whose tail is whatever was in it.
	 */
	if (n_seg + 2u > st->vq_size) {
		printf("virtio: %u segments plus header and status do not fit "
		       "in a queue of %u — refusing rather than shortening the "
		       "transfer\n", n_seg, st->vq_size);
		return -1;
	}

	status_idx = n_seg + 1u;

	hdr = (struct virtio_blk_req_hdr *)st->req_uva;
	hdr->type = type;
	hdr->reserved = 0;
	hdr->sector = sector;

	status_ptr = (uint8_t *)(st->req_uva + sizeof(*hdr));
	*status_ptr = 0xFF;

	/* Descriptor 0: header */
	st->vq_desc[0].addr  = (uint64_t)st->req_dma;
	st->vq_desc[0].len   = sizeof(struct virtio_blk_req_hdr);
	st->vq_desc[0].flags = VRING_DESC_F_NEXT;
	st->vq_desc[0].next  = 1;

	/* Descriptors 1 .. n_seg: the data, in the order the caller gave it */
	for (i = 0; i < n_seg; i++) {
		st->vq_desc[1 + i].addr  = seg_addr[i];
		st->vq_desc[1 + i].len   = seg_len[i];
		st->vq_desc[1 + i].flags = VRING_DESC_F_NEXT;
		if (type == VIRTIO_BLK_T_IN)
			st->vq_desc[1 + i].flags |= VRING_DESC_F_WRITE;
		st->vq_desc[1 + i].next  = (uint16_t)(2 + i);
	}

	/* Descriptor n_seg + 1: status */
	st->vq_desc[status_idx].addr  = (uint64_t)(st->req_dma + sizeof(*hdr));
	st->vq_desc[status_idx].len   = 1;
	st->vq_desc[status_idx].flags = VRING_DESC_F_WRITE;
	st->vq_desc[status_idx].next  = 0;

	st->vq_avail->ring[st->vq_avail->idx % st->vq_size] = 0;
	__asm__ volatile("" ::: "memory");
	st->vq_avail->idx++;

	vio_write16(st, VIRTIO_PCI_QUEUE_NOTIFY, 0);

	/*
	 * A refused notify is a request the device was never told about: the
	 * loop below would spin its whole budget and then call it a timeout
	 * (#570).  The descriptor stays in the ring, and so does the latch.
	 */
	if (vio_refused_p(st))
		return -1;

	if (vio_wait_used(st) != 0)
		return -1;
	vio_read8(st, VIRTIO_PCI_ISR);
	st->last_used_idx = st->vq_used->idx;
	if (*status_ptr != VIRTIO_BLK_S_OK) {
		printf("virtio: request failed, status=%u\n", *status_ptr);
		return -1;
	}
	return 0;
}

/*
 * The bounce-buffer request: one segment, which is this driver's own data
 * page at an offset.  Everything the read and write paths below do goes
 * through here, and through the chain above, so there is one place where a
 * descriptor is built.
 */
static int
virtio_blk_request(struct virtio_state *st, uint32_t type,
		   uint64_t sector, unsigned int data_offset,
		   unsigned int data_len)
{
	uint64_t	addr = (uint64_t)(st->data_dma + data_offset);

	return virtio_blk_request_sg(st, type, sector, &addr, &data_len, 1);
}

/* ================================================================
 * Probe — full virtio-blk initialisation
 * ================================================================ */

static int
virtio_probe(unsigned int bus, unsigned int slot, unsigned int func,
	     mach_port_t master_dev, mach_port_t irq,
	     const struct pci_bar_region *bars, unsigned int n_bars,
	     void **priv)
{
	struct virtio_state *st;

	if (virtio_n_states >= MAX_CONTROLLERS) {
		printf("virtio: %u controllers already, and the framework holds "
		       "no more — refusing to probe %u:%u.%u\n",
		       virtio_n_states, bus, slot, func);
		return -1;
	}
	st = &virtio_st[virtio_n_states];
	memset(st, 0, sizeof(*st));
	kern_return_t kr;
	const struct pci_bar_region *io_region;
	unsigned int cmd_reg, irq_reg;
	int i;
	uint32_t host_features, cap_lo, cap_hi;

	st->pci_bus  = bus;
	st->pci_slot = slot;
	st->pci_func = func;
	st->master_device = master_dev;

	/*
	 * The I/O region, from what the HAL decoded (#427).
	 *
	 * 🔑 The check that mattered here is kept, not dropped: legacy virtio
	 * lives in I/O space, and a region that is not I/O is not this
	 * device's.  It used to be `bar0 & 1' on the raw value -- which was
	 * right, and is the reason the ~3 mask below it was right too, since
	 * an I/O BAR keeps two address bits a memory BAR does not.  The decode
	 * now answers the same question by flag, and applied the correct mask
	 * when it did.
	 */
	io_region = NULL;
	for (i = 0; i < (int)n_bars; i++)
		if (bars[i].slot == 0 && (bars[i].flags & PCI_REGION_IO))
			io_region = &bars[i];

	if (io_region == NULL) {
		printf("virtio: BAR slot 0 is not I/O space among %u "
		       "region(s)\n", n_bars);
		return -1;
	}

	/*
	 * ⚠️ A region with no size is not a window to drive (#577).  It is
	 * what the registry holds when the HAL did not measure the device -- a
	 * refused step of its probe, which pci_scan names -- or measured it
	 * decoding nothing.  This driver used to take the base and go on, and
	 * a few lines down it switches I/O decoding ON: over a BAR pci_scan
	 * had just left switched off because it was not shown to be back
	 * where it belongs.  ahci refuses the same size for the same reason.
	 */
	if (io_region->size == 0) {
		printf("virtio %u:%u.%u: BAR0 has no size: the HAL did not "
		       "measure it, or measured it decoding nothing (pci_scan's "
		       "lines say which) — not probing (#577)\n", bus, slot,
		       func);
		return -1;
	}
	st->iobase = (unsigned int)io_region->base;
	printf("virtio: I/O base = 0x%04X\n", st->iobase);

	/*
	 * Enable I/O space, and the bus master once it has been reset.
	 *
	 * 🔴 NOT BEFORE (#1216): a disk that was stopped with its last driver's
	 * claim has that one's addresses still, whose memory is somebody
	 * else's by now, and would go on with them.
	 *
	 * ⚠️ Both halves checked, for #570's reason one level down.  Every
	 * register access after this depends on I/O decoding being on, and a
	 * refused write here used to be taken as done -- after which the device
	 * decodes nothing, every read comes back all ones FROM THE BUS, and
	 * there is no refusal left for the accessors to latch: the absent-device
	 * value, with nobody to say why.
	 */
	kr = device_pci_config_read(master_dev, bus, slot, func,
				    PCI_COMMAND, &cmd_reg);
	if (kr == KERN_SUCCESS) {
		cmd_reg = (cmd_reg & ~PCI_CMD_BUS_MASTER) | PCI_CMD_IO_ENABLE;
		kr = device_pci_config_write(master_dev, bus, slot, func,
					     PCI_COMMAND, cmd_reg);
	}
	if (kr != KERN_SUCCESS) {
		printf("virtio %u:%u.%u: the kernel refused the command register "
		       "(kr=%d) — I/O decoding and bus mastering cannot be "
		       "turned on; not probing (#570)\n", bus, slot, func,
		       (int)kr);
		return -1;
	}

	/* Read IRQ */
	kr = device_pci_config_read(master_dev, bus, slot, func,
				    PCI_INTERRUPT_LINE, &irq_reg);
	if (kr == KERN_SUCCESS) {
		st->irq = irq_reg & 0xFF;
		printf("virtio: IRQ = %u\n", st->irq);
	}

	/* Device init sequence */
	vio_write8(st, VIRTIO_PCI_STATUS, 0);
	kr = device_pci_config_write(master_dev, bus, slot, func, PCI_COMMAND,
				     cmd_reg | PCI_CMD_BUS_MASTER);
	if (kr != KERN_SUCCESS) {
		printf("virtio %u:%u.%u: the kernel refused the command register "
		       "(kr=%d) — bus mastering cannot be turned on; not "
		       "probing (#1216)\n", bus, slot, func, (int)kr);
		return -1;
	}
	vio_write8(st, VIRTIO_PCI_STATUS, VIRTIO_STATUS_ACKNOWLEDGE);
	vio_write8(st, VIRTIO_PCI_STATUS,
		   VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

	host_features = vio_read32(st, VIRTIO_PCI_HOST_FEATURES);
	if (vio_refused_p(st))
		return -1;		/* said by vio_refused (#570) */
	printf("virtio: host features = 0x%08X\n", host_features);
	vio_write32(st, VIRTIO_PCI_GUEST_FEATURES, 0);

	if (virtqueue_setup(st) < 0) {
		vio_write8(st, VIRTIO_PCI_STATUS, VIRTIO_STATUS_FAILED);
		return -1;
	}

	/* Driver OK */
	vio_write8(st, VIRTIO_PCI_STATUS,
		   VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
		   VIRTIO_STATUS_DRIVER_OK);

	/*
	 * 🔴 WHERE the device config is, ASKED rather than assumed (#520).  See
	 * virtio_config_offset(): a legacy virtio-pci device puts it at 20 when
	 * MSI-X is disabled and at 24 when it is enabled, and this driver read
	 * 20 unconditionally.
	 */
	st->config_off = virtio_config_offset(st);

	/*
	 * ⚠️ Both halves.  Capacity is 64 bits of 512-byte sectors and only the
	 * low one used to be read -- which is a 2 TiB ceiling that nothing here
	 * would have reported, since the number that came back was a perfectly
	 * plausible size.
	 */
	cap_lo = vio_read32(st, st->config_off + 0);
	cap_hi = vio_read32(st, st->config_off + 4);
	/*
	 * Before the check below, which would otherwise read all ones as a
	 * disk too large to address and print that reason instead of the
	 * real one (#570).
	 */
	if (vio_refused_p(st))
		return -1;
	if (cap_hi != 0) {
		printf("virtio: capacity %u:%08X sectors exceeds what this "
		       "driver addresses — refusing the disk\n",
		       cap_hi, cap_lo);
		return -1;
	}
	st->disk_sectors = cap_lo;

	printf("virtio: config at +0x%02X (msi-x %s), capacity = %u sectors "
	       "(%u MB)\n", st->config_off,
	       st->config_off == VIRTIO_PCI_CONFIG_MSIX ? "on" : "off",
	       st->disk_sectors, st->disk_sectors / 2048);
	{
		uint8_t status = vio_read8(st, VIRTIO_PCI_STATUS);

		/*
		 * The probe's LAST register access, and the latch is looked at
		 * after it like after every other (#570): a refusal here used to
		 * be printed as a status of 0xFF and the controller committed as
		 * up, one access after it had been declared stopped.
		 */
		if (vio_refused_p(st))
			return -1;
		printf("virtio: status = 0x%02X\n", status);
	}

	/*
	 * Register the interrupt line LAST, when nothing after it can fail.
	 *
	 * ⚠️ It used to be registered in the middle of the probe, and every
	 * return -1 after it -- a disk too large to address, and since #570 a
	 * refused register -- left a failed probe holding the line: the
	 * framework's failure path gives the device's claim back but not the
	 * line, and the kernel reclaims lines only when the task dies.  Nothing
	 * in the probe needs the interrupt (a request polls the used ring), so
	 * the line can wait for the controller to exist.
	 */
	/*
	 * #1132: a refusal is said, as ahci says its own.  A legacy virtio
	 * device has no interrupt enable to clear, and the ISR read after each
	 * request's end lowers its INTx, so a line not held costs its holder
	 * one notification per request at most.
	 */
	if (st->irq > 0 && st->irq < 16) {
		kr = device_intr_register(master_dev, st->irq, irq,
					  MACH_MSG_TYPE_MAKE_SEND);
		if (kr == KERN_SUCCESS)
			printf("virtio: IRQ %u registered\n", st->irq);
		else
			printf("virtio: IRQ %u not registered: 0x%x, %s -- its "
			       "requests polled (#1132)\n", st->irq,
			       (unsigned)kr,
			       kr == KERN_RESOURCE_SHORTAGE
			       ? "the line is registered already"
			       : kr == KERN_NO_ACCESS
			       ? "the line is another task's"
			       : "refused");
	}

	virtio_n_states++;		/* committed: this controller came up */

	*priv = st;
	return 0;
}

/* ================================================================
 * get_disks — virtio-blk has exactly 1 disk
 * ================================================================ */

static int
virtio_get_disks(void *priv, struct blk_disk_info *info, int max_disks)
{
	struct virtio_state *st = (struct virtio_state *)priv;

	if (max_disks < 1)
		return 0;

	info[0].total_sectors    = st->disk_sectors;
	info[0].ncq_supported    = 0;
	info[0].ncq_depth        = 0;
	info[0].max_transfer_bytes = DATA_BUF_SIZE;

	return 1;
}

/* ================================================================
 * Module ops callbacks
 * ================================================================ */

static int
virtio_mod_read_sectors(void *priv, int disk, uint32_t lba,
			unsigned int count,
			vm_offset_t *buf, unsigned int *buf_size)
{
	struct virtio_state *st = (struct virtio_state *)priv;
	unsigned int total = count * SECTOR_SIZE;
	unsigned int offset, chunk;
	kern_return_t kr;
	vm_offset_t out;

	(void)disk;

	kr = vm_allocate(mach_task_self(), &out, total, TRUE);
	if (kr != KERN_SUCCESS)
		return -1;

	for (offset = 0; offset < total; offset += chunk) {
		chunk = total - offset;
		if (chunk > DATA_BUF_SIZE)
			chunk = DATA_BUF_SIZE;

		if (virtio_blk_request(st, VIRTIO_BLK_T_IN,
				       lba + offset / SECTOR_SIZE,
				       0, chunk) < 0) {
			vm_deallocate(mach_task_self(), out, total);
			return -1;
		}
		memcpy((void *)(out + offset), (void *)st->data_uva, chunk);
	}

	*buf = out;
	*buf_size = total;
	return 0;
}

static int
virtio_mod_write_sectors(void *priv, int disk, uint32_t lba,
			 unsigned int count,
			 vm_offset_t buf, unsigned int size)
{
	struct virtio_state *st = (struct virtio_state *)priv;
	unsigned int total = count * SECTOR_SIZE;
	unsigned int offset, chunk;

	(void)disk;

	for (offset = 0; offset < total; offset += chunk) {
		chunk = total - offset;
		if (chunk > DATA_BUF_SIZE)
			chunk = DATA_BUF_SIZE;

		memcpy((void *)st->data_uva,
		       (void *)(buf + offset), chunk);
		if (virtio_blk_request(st, VIRTIO_BLK_T_OUT,
				       lba + offset / SECTOR_SIZE,
				       0, chunk) < 0)
			return -1;
	}
	return 0;
}

/*
 * ── Reading and writing the caller's own pages (#529) ─────────────────
 *
 * 🔴 THESE WERE NULL, AND THE HOLE WAS NOT WHERE IT LOOKED.  The block server
 * answers D_INVALID_OPERATION for a driver with no physical path, so
 * device_read_phys on this controller failed -- and this controller owns the
 * BOOT disk, the partition every server is loaded from.  Which means the whole
 * arrangement #432 built, where a client owns a page, gets a capability over
 * it, hands that to the block server and the disk writes into it, had never
 * been exercised on the one disk that matters.  It ran on the two AHCI test
 * disks and nowhere else.
 *
 * ⚠️ There was a plausible reason for the NULL and it is the wrong one.  A
 * legacy virtio device cannot be handed an IOVA -- that is the specification,
 * see device_dma_identity() in virtio_probe() -- so it is tempting to conclude
 * that it cannot take caller-supplied addresses either.  It is the opposite:
 * these entry points are handed PHYSICAL addresses, which is exactly and only
 * what this device can use.  The NULL was nobody having written it.
 *
 * 🔑 And the authorisation still happens.  blk_dma_for() asks the kernel to
 * match each page against the capabilities this controller holds, and a page
 * no capability covers does not come back.  What identity mapping gives up is
 * the isolation -- the device could physically reach elsewhere -- not the
 * permission check.
 *
 * The segment convention is AHCI's, because it is the caller's: one entry per
 * 4096 bytes of the transfer, each from its page of the list, the last one
 * carrying the remainder.  Pages past the bytes are not used (#712).
 */
static int
virtio_submit_phys(struct virtio_state *st, uint32_t type, uint32_t lba,
		   vm_address_t *phys_addrs, unsigned int n_pa,
		   unsigned int total_bytes)
{
	uint64_t	addr[VIRTIO_PHYS_SEGS_MAX];
	unsigned int	len[VIRTIO_PHYS_SEGS_MAX];
	unsigned int	i, left, n_seg;

	if (n_pa == 0 || total_bytes == 0)
		return -1;

	/*
	 * #712: one descriptor per 4096 bytes of the transfer, never one per
	 * page given.  A page past the bytes was a descriptor of length 0, and
	 * QEMU marks a device broken at a zero-sized buffer (hw/virtio/virtio.c,
	 * virtqueue_map_desc()): every request of every client then timed out.
	 * The server trims the list (blk_phys_list()); this is the driver not
	 * taking a longer one on trust, as AHCI already did not.
	 *
	 * ⚠️ And the pages have to account for the bytes.  A list too short for
	 * what was asked would otherwise submit a chain that transfers less
	 * than `total_bytes' and report success.
	 */
	n_seg = (unsigned int)(((uint64_t)total_bytes + 4095u) / 4096u);
	if (n_pa < n_seg) {
		printf("virtio: %u pages cover %llu bytes but %u were asked for "
		       "— refusing\n", n_pa,
		       (unsigned long long)n_pa * 4096u, total_bytes);
		return -1;
	}

	if (n_seg > VIRTIO_PHYS_SEGS_MAX) {
		printf("virtio: %u physical segments asked for and this driver "
		       "carries %u — refusing rather than transferring part of "
		       "the request\n", n_seg, VIRTIO_PHYS_SEGS_MAX);
		return -1;
	}

	left = total_bytes;
	for (i = 0; i < n_seg; i++) {
		unsigned int chunk = left > 4096u ? 4096u : left;

		addr[i] = (uint64_t)phys_addrs[i];
		len[i]  = chunk;
		left   -= chunk;
	}

	return virtio_blk_request_sg(st, type, (uint64_t)lba, addr, len, n_seg);
}

static int
virtio_mod_read_phys(void *priv, int disk, uint32_t lba, unsigned int count,
		     vm_address_t *phys_addrs, unsigned int n_pa,
		     unsigned int total_bytes)
{
	struct virtio_state *st = (struct virtio_state *)priv;

	(void)disk;
	(void)count;
	return virtio_submit_phys(st, VIRTIO_BLK_T_IN, lba,
				  phys_addrs, n_pa, total_bytes);
}

static int
virtio_mod_write_phys(void *priv, int disk, uint32_t lba, unsigned int count,
		      vm_address_t *phys_addrs, unsigned int n_pa,
		      unsigned int total_bytes)
{
	struct virtio_state *st = (struct virtio_state *)priv;

	(void)disk;
	(void)count;
	return virtio_submit_phys(st, VIRTIO_BLK_T_OUT, lba,
				  phys_addrs, n_pa, total_bytes);
}

static void
virtio_mod_irq_handler(void *priv)
{
	struct virtio_state *st = (struct virtio_state *)priv;

	vio_read8(st, VIRTIO_PCI_ISR);

	/*
	 * 🔴 A REFUSED CONTROLLER LEAVES ITS LINE MASKED (#570).  On a legacy
	 * virtio device the ISR read above is the acknowledge: it is what
	 * de-asserts INTx.  Once the latch is set that read no longer reaches
	 * the device, so a line that was asserted stays asserted -- and
	 * unmasking it anyway is #222's storm, mask, notify, unmask, for ever,
	 * on a controller that has said it stopped.  The kernel masked the line
	 * when it forwarded this interrupt, and it gives each line one owner,
	 * so leaving it masked silences this controller and nothing else.
	 */
	if (vio_refused_p(st))
		return;
	(void)device_intr_enable(st->master_device, st->irq);
}

/* ================================================================
 * Module ops vtable
 * ================================================================ */

/*
 * #1196: a request made available and not given back.  The used ring moves when
 * the device is done with the oldest, its data written before that.
 */
static int
virtio_mod_busy(void *priv)
{
	const struct virtio_state *st = priv;

	return ((volatile struct vring_avail *)st->vq_avail)->idx
	    != ((volatile struct vring_used *)st->vq_used)->idx;
}

const struct block_driver_ops virtio_blk_module_ops = {
	.name			= "virtio_blk",
	.match			= virtio_match,
	.probe			= virtio_probe,
	.get_disks		= virtio_get_disks,
	.read_sectors		= virtio_mod_read_sectors,
	.write_sectors		= virtio_mod_write_sectors,
	.irq_handler		= virtio_mod_irq_handler,
	.read_sectors_phys	= virtio_mod_read_phys,
	.write_sectors_phys	= virtio_mod_write_phys,
	.write_batch		= NULL,
	.busy			= virtio_mod_busy,
};
