/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	device_machdep.c — x86-64's answers to <device/device_machdep.h> (#457).
 *
 *	Six of the eight are thin, and deliberately: config space, the port
 *	accesses and the masking already existed and were reachable under a
 *	different name, so what was missing there was not machinery but the
 *	place where the device master could ask without knowing which machine
 *	it was on.
 *
 *	The last two are not thin.  Claiming a line here means choosing a
 *	vector, claiming it in the dispatch table and pointing an I/O APIC pin
 *	at it -- three things i386 does by writing a handler into an array the
 *	dispatch reads -- and it is where the one behaviour this machine has
 *	that i386 does not turns out to matter: a device interrupt can be
 *	deferred by the priority level, and a deferred interrupt has already
 *	been acknowledged.  See the trampoline.
 */

#include <device/device_machdep.h>
#include <device/device_types.h>	/* #610: DEVICE_DMA_CLOSED */

#include <mach/boolean.h>	/* <ddb/ddb.h> declares in boolean_t */

#include <cpu/acpi.h>
#include <cpu/iommu.h>	/* #432: what polices DMA, if anything */
#include <cpu/iommu_group.h>	/* #1179 */
#include <cpu/ioapic.h>
#include <cpu/lapic.h>	/* lapic_eoi, and which processor to route to */
#include <cpu/pci_acs.h>	/* #1181 */
#include <cpu/pci_cfg.h>
#include <cpu/pci_msix.h>	/* #457: a device's own table */
#include <cpu/pci_msi.h>	/* #977: a message without a table */
#include <cpu/smp.h>		/* #659: the boot processor's apic id */
#include <cpu/regs.h>	/* inb/outl and the other widths */
#include <ddb/ddb.h>	/* whether a debugger was asked for */
#include <ddb/fbcons.h>	/* #499: the framebuffer the loader lit */
#include <ddb/cons.h>	/* #497: who owns COM1 */
#include <time/pmtimer.h>	/* #508: a ruler is not lent */
#include <sync/atomic.h>	/* #538: atomic_add32 / atomic_swap32 */
#include <sync/lock.h>		/* #598: a function's slots, one lock */
#include <kern/misc_protos.h>	/* printf */
#include <trap/trap.h>	/* the vector table, and the replay path */

extern void	Debugger(const char *message);

unsigned int
device_md_pci_read(unsigned int bus, unsigned int slot, unsigned int func,
		   unsigned int reg)
{
	return pci_cfg_read(0, (uint8_t)bus, (uint8_t)slot, (uint8_t)func,
			    (uint16_t)reg);
}

void
device_md_pci_write(unsigned int bus, unsigned int slot, unsigned int func,
		    unsigned int reg, unsigned int value)
{
	pci_cfg_write(0, (uint8_t)bus, (uint8_t)slot, (uint8_t)func,
		      (uint16_t)reg, (uint32_t)value);
}

/*
 * The MADT's interrupt-source overrides carry a two-bit trigger-mode field:
 * 0 means "as the bus does it", 1 edge, 3 level.  For an ISA interrupt "as
 * the bus does it" is edge, which is why the default is not level.
 *
 * ⚠️ There is no 8259 in this answer.  i386 asks whether an I/O APIC is in
 * use before deciding whom to ask; here there is nothing else to ask, and a
 * machine with no I/O APIC has no interrupts routed at all -- which
 * ioapic_present() reports rather than this guessing from a level.
 */
int
device_md_irq_is_level(unsigned int irq)
{
	if (!ioapic_present())
		return 0;

	return (acpi_irq_flags((uint8_t)irq) & ACPI_TRIGGER_MASK)
		== ACPI_TRIGGER_LEVEL;
}


void
device_md_irq_pending_note(volatile unsigned int *p)
{
	(void)atomic_add32((volatile uint32_t *)p, 1u);
}

unsigned int
device_md_irq_pending_take(volatile unsigned int *p)
{
	return atomic_swap32((volatile uint32_t *)p, 0u);
}

unsigned int
device_md_io_read(unsigned int port, unsigned int size)
{
	extern unsigned int cons_port_in(unsigned int port);

	/* #599: COM1's registers go under the lock the divisor takes */
	if (port >= 0x3F8 && port < 0x3F8 + 7 && size == 1)
		return cons_port_in(port);
	switch (size) {
	case 1:	return inb((uint16_t)port);
	case 2:	return inw((uint16_t)port);
	case 4:	return inl((uint16_t)port);
	}
	return 0;
}

void
device_md_io_write(unsigned int port, unsigned int size, unsigned int value)
{
	extern void cons_port_out(unsigned int port, unsigned int value);

	/* #599: COM1's registers go under the lock the divisor takes */
	if (port >= 0x3F8 && port < 0x3F8 + 7 && size == 1) {
		cons_port_out(port, value);
		return;
	}
	switch (size) {
	case 1:	outb((uint16_t)port, (uint8_t)value); break;
	case 2:	outw((uint16_t)port, (uint16_t)value); break;
	case 4:	outl((uint16_t)port, (uint32_t)value); break;
	}
}

/*
 * COM1's eight registers, which is the one legacy range this machine's kernel
 * is also a writer of (#497).
 *
 * ⚠️ The whole window and not the base.  A driver claims 0x3F8..0x3FF and a
 * comparison against 0x3F8 alone would miss a claim that named the same chip
 * starting one register in -- the mistake check_io_port() records having made
 * about PCI windows, arriving here in its legacy form.
 */
#define	COM1_BASE	0x3F8u
#define	COM1_COUNT	8u

static boolean_t
covers_com1(unsigned int base, unsigned int count)
{
	return (base <= COM1_BASE
		&& base + count >= COM1_BASE + COM1_COUNT) ? TRUE : FALSE;
}

/*
 * #599: see <device/device_machdep.h>.  COM1 is the one window known here,
 * and its scratch register (0x3FF) is outside it: that is what a driver's
 * probe writes before it claims, and nothing the chip does depends on it.
 */
int
device_md_io_window(unsigned int port, unsigned int size, unsigned int *base,
		    unsigned int *count)
{
	if (port < 0x3F8 + 7 && 0x3F8 < port + size) {
		*base = 0x3F8;
		*count = 8;
		return 1;
	}
	return 0;
}

int
device_md_io_opens_latch(unsigned int port, unsigned int size,
			 unsigned int data)
{
	return port == 0x3FB && size == 1 && (data & 0x80u) != 0;
}

/* #599: see <device/device_machdep.h>; COM1 is the one 16550 known here. */
int
device_md_io_set_divisor(unsigned int base, unsigned int divisor,
			 unsigned int *readback)
{
	extern unsigned int cons_set_divisor(unsigned int divisor);

	if (base != 0x3F8)
		return 0;
	*readback = cons_set_divisor(divisor);
	printf("cons: COM1 divisor 0x%04x written, 0x%04x read back (#599)\n",
	       divisor, *readback);
	return 1;
}

/*
 * #499: the framebuffer the loader lit, which fbcons has kept since the boot
 * read it (fbcons_remember(), #568) -- whether or not fbcons could draw on it.
 */
int
device_md_framebuffer(struct device_md_framebuffer *fb)
{
	struct mb2_framebuffer lf;

	if (!fbcons_loader_framebuffer(&lf))
		return 0;
	fb->addr       = lf.addr;
	fb->pitch      = lf.pitch;
	fb->width      = lf.width;
	fb->height     = lf.height;
	fb->bpp        = lf.bpp;
	fb->red_pos    = lf.red_pos;
	fb->red_size   = lf.red_size;
	fb->green_pos  = lf.green_pos;
	fb->green_size = lf.green_size;
	fb->blue_pos   = lf.blue_pos;
	fb->blue_size  = lf.blue_size;
	return 1;
}

/* #499: the framebuffer console steps back, and comes back (cons.c). */
void
device_md_framebuffer_handed(unsigned long task)
{
	cons_fb_release(task);
}

void
device_md_framebuffer_returned(unsigned long task)
{
	cons_fb_reclaim(task);
}

int
device_md_io_claimed(unsigned int base, unsigned int count,
		     unsigned int *klog_from)
{
	if (!covers_com1(base, count)) {
		*klog_from = 0;
		return 0;
	}
	*klog_from = cons_port_release();
	return 1;
}

void
device_md_io_unclaimed(unsigned int base, unsigned int count)
{
	/*
	 * 🔑 THE KERNEL TAKES IT BACK, AND THAT IS NOT SYMMETRY FOR ITS OWN
	 * SAKE.  A driver that detaches leaves a machine whose only remaining
	 * writers are the klog ring and a framebuffer -- and a framebuffer is
	 * no use at all on the headless boxes this port has to run on (#373).
	 * The console resuming is what keeps an automated run readable after a
	 * driver has gone away.
	 *
	 * ⚠️ It does not reprogram the SPEED.  The driver may have changed the
	 * divisor; the console adopts whatever it finds, which is what it has
	 * always done on this target -- boot.S sets the speed and cons.c has
	 * never asked what it is.  #599: LCR -- word length, parity, stop bits
	 * and the latch -- is put back as the console had it when it let go,
	 * so the console never writes THR into a latch left open.
	 */
	if (covers_com1(base, count))
		cons_port_reclaim();
}

/*
 * The legacy ports this kernel keeps (#508): its rulers, the PCI
 * configuration ports (#597), the CMOS and the 8259s (#599), and the ISA DMA
 * controller (#620).
 *
 * The 8254's four registers and port 0x61, whose low bits gate channel 2 and
 * read its output -- that is how pit_delay_us() times an interval -- and the
 * ACPI power-management timer wherever the FADT put it, if it is a port.  The
 * HPET is not here because it is memory, and a task maps memory only inside
 * the regions of a PCI device it has claimed (check_mmio_phys()), which the
 * HPET is not.
 *
 * 🔑 No port stays open to a holder of the master device port that has not
 * claimed it (#620): check_io_claim() refuses a port nobody claimed.  So this
 * is not the line between open and closed ports -- it is what is refused
 * even to a claim.
 */
static const struct {
	unsigned int	base;
	unsigned int	count;
	const char	*owner;
} kernel_io[] = {
	{ 0x40, 4, "the 8254, the kernel's ruler" },
	{ 0x61, 1, "the 8254's channel-2 gate" },
	/*
	 * #597: pci_cfg_port_lock serialises the address/data pair, and a task
	 * reaching these ports would drive it as two RPCs, outside the lock.
	 * On an ECAM board the kernel does not use them at all, and they still
	 * reach every device's configuration space: kept either way.
	 */
	{ 0xCF8, 8, "the PCI configuration ports" },
	/*
	 * #599: the CMOS pair, serialised under time/rtc.c's cmos_pair_lock,
	 * whose index port is also the NMI mask; and the 8259s and their
	 * ELCR, which the kernel programs at boot and a task could unmask or
	 * redirect underneath it.
	 */
	{ 0x70, 2, "the CMOS, whose index port is also the NMI mask" },
	{ 0x20, 2, "the 8259 interrupt controllers" },
	{ 0xA0, 2, "the 8259 interrupt controllers" },
	{ 0x4D0, 2, "the 8259s' edge/level registers" },
	/*
	 * #620: the ISA DMA controller.  A task reaching it could program an
	 * 8237 channel to move bytes between a device and physical memory
	 * below 16 MB, with no claim and past every check that guards DMA;
	 * QEMU's PC boards emulate it, and LPC chipsets still carry it.  Both
	 * 8237s, and the page registers that give a channel its address bits
	 * above sixteen.  0x80 among them is the unused port pic.c writes to
	 * wait, which no task needs either.
	 */
	{ 0x00, 16, "the first 8237 DMA controller, which reaches memory" },
	{ 0xC0, 32, "the second 8237 DMA controller, which reaches memory" },
	{ 0x80, 16, "the 8237s' page registers" },
};

static int
io_overlaps(unsigned int base, unsigned int count,
	    unsigned int rbase, unsigned int rcount)
{
	return base < rbase + rcount && rbase < base + count;
}

const char *
device_md_io_reserved(unsigned int base, unsigned int count)
{
	unsigned int i;

	for (i = 0; i < sizeof(kernel_io) / sizeof(kernel_io[0]); i++)
		if (io_overlaps(base, count, kernel_io[i].base,
				kernel_io[i].count))
			return kernel_io[i].owner;

	if (pmtimer_present() && pmtimer_is_io()
	    && io_overlaps(base, count, (unsigned int)pmtimer_address(), 4))
		return "the ACPI PM timer, the kernel's ruler";

	return 0;
}

/*
 * ── Claiming a line ───────────────────────────────────────────────────
 *
 * 🔑 There is no vector allocator here, and there does not need to be one.
 * <trap/trap.h> gives 0x40..0x4F to the legacy interrupt requests and
 * <cpu/spl.h> makes a vector's priority its top four bits, so the sixteen
 * vectors of class four are exactly the sixteen lines and the map is
 * vector = 0x40 + irq.  An allocator would be a table deciding what the
 * arithmetic already says, and a second thing to keep in step with the
 * priority.
 *
 * ⚠️ Sixteen because class four holds sixteen vectors, which is a fact about
 * the hardware -- not because device_master.c forwards sixteen lines, which
 * is a fact about that file.  The two numbers agree today and are checked
 * separately, because a limit two files agree on is the limit that stops
 * being agreed on.
 *
 * ⚠️ And sixteen is the ISA lines only.  A PCI device on a Q35 arrives on a
 * global system interrupt of 16 or above, and reaching it needs the routing
 * table in the firmware's AML -- which nothing here interprets.  That is a
 * gap with a shape, not a rounding: see #457.
 */
#define	DEVICE_MD_IRQ_MAX	16
#define	DEVICE_MD_VECTOR(irq)	(IOAPIC_ISA_VECTOR_BASE + (irq))

/*
 * ⚠️ The ISA interrupt number is translated to a global system interrupt
 * before the pin is touched.  They are not the same number: the firmware may
 * say that ISA 0 arrives on GSI 2, and it usually does.  Masking pin 0
 * because the caller said 0 would leave the timer running and silence
 * something else.
 */
void
device_md_irq_mask(unsigned int irq)
{
	/*
	 * #599: a line, and only a line, has a pin.  device_master.c's task
	 * teardown asks this for every slot the task held, message-signalled
	 * ones (16..31) included, and GSI 16..23 are other devices' pins: a
	 * dead driver's MSI slot masked somebody else's line, and slot 24 and
	 * up panicked in the I/O APIC's redir_reg().  An MSI slot is disarmed
	 * in its device (device_md_msi_unregister) and its handler released;
	 * there is nothing to mask here.
	 */
	if (irq >= DEVICE_MD_IRQ_MAX)
		return;

	/*
	 * #600: the pin only if this line holds it.  Another line can arrive on
	 * the same pin, and the HPET takes ISA 0's and ISA 8's for the clock
	 * (<cpu/ioapic.h>): masking the pin for a line that does not hold it
	 * silences its owner -- the tick, for a dying driver of line 0 or 2.
	 */
	if (ioapic_present())
		ioapic_mask_owned(acpi_irq_to_gsi((uint8_t)irq),
				  IOAPIC_OWNER_LINE(irq));
}

void
device_md_irq_unmask(unsigned int irq)
{
	if (irq >= DEVICE_MD_IRQ_MAX)
		return;		/* no pin: see device_md_irq_mask() */
	if (ioapic_present())	/* only this line's pin: as mask's, #600 */
		ioapic_unmask_owned(acpi_irq_to_gsi((uint8_t)irq),
				    IOAPIC_OWNER_LINE(irq));
}

/*
 * ── A line held back by a raised level (#857) ────────────────────────
 *
 * trap_dispatch() defers an interrupt whose class is at or below the
 * processor's level, and acknowledges it at the local APIC so that the class
 * is not held busy for the length of the deferral (<cpu/spl.h>).  It tells
 * this file first, with the vector: what a line is belongs here, not there.
 *
 * Counted per line, for the census: once per occurrence is what a deferral
 * should cost.
 *
 * 🔴 A LEVEL LINE'S PIN IS MASKED BEFORE THE ACKNOWLEDGEMENT (#857).  It was
 * acknowledged with its pin open: the broadcast EOI cleared its Remote IRR,
 * and a device still asserting the line had it delivered again before the
 * processor ran another instruction -- deferred again, acknowledged again, and
 * the code that would lower the level never ran.  On the e1000e board, with
 * the AHCI controller holding line 11 up (#1132), the interrupt came in at the
 * sti inside device_intr_enable's unlock, before its splx(), and processor 1
 * lost more than half of clock_event's window 1 -- QEMU's I/O APIC lets a
 * guest through such a storm only by holding the pin for 10 ms after ten
 * thousand deliveries.
 * The mask that keeps a level line quiet was #222's, in the forwarder's top
 * half, which runs only at the replay.  So the pin is masked here, with the
 * owner's own mask kept apart from this one (ioapic.c's pin_held), and
 * device_md_irq_trampoline() gives it back once the replay has run the
 * handler -- unless the handler kept it masked, as the forwarder does until
 * device_intr_enable.  An edge line is acknowledged as it was: nothing comes
 * back for it until its next front.
 */
static volatile uint32_t	irq_deferrals[DEVICE_MD_IRQ_MAX];

void
urmach_device_md_irq_deferred(unsigned int vector)
{
	unsigned int	irq;

	if (vector < IOAPIC_ISA_VECTOR_BASE)
		return;
	irq = vector - IOAPIC_ISA_VECTOR_BASE;
	if (irq >= DEVICE_MD_IRQ_MAX)
		return;		/* a message-signalled slot: no pin */
	(void)atomic_add32(&irq_deferrals[irq], 1u);

	if (device_md_irq_is_level(irq))
		(void)ioapic_defer_mask_owned(acpi_irq_to_gsi((uint8_t)irq),
					      IOAPIC_OWNER_LINE(irq));
}

uint32_t
urmach_device_md_irq_deferrals(unsigned int irq)
{
	return irq < DEVICE_MD_IRQ_MAX ? irq_deferrals[irq] : 0;
}

/*
 * ── And sixteen more that are not lines ──────────────────────────────
 *
 * Message-signalled interrupts continue the numbering rather than starting a
 * second space: slots 16..31, vectors 0x50..0x5F.  The trampoline below needs
 * no case for them, because `vector - 0x40' indexes both halves -- which is
 * the whole point of a numbering that continues instead of restarting.
 *
 * ⚠️ The block above is the class ABOVE the pinned one, and <cpu/spl.h>'s
 * SPL_DEVICE was raised to five so that "the device level" means both kinds.
 * On this machine the vector IS the priority; putting these somewhere else in
 * the space would have been changing what a spl call excludes.
 */
#define	DEVICE_MD_MSI_BASE	16
#define	DEVICE_MD_MSI_MAX	16
#define	DEVICE_MD_SLOTS		(DEVICE_MD_IRQ_MAX + DEVICE_MD_MSI_MAX)

static device_md_intr_t	irq_handler[DEVICE_MD_SLOTS];

/*
 * One trampoline for all sixteen, because the frame carries the vector and
 * the vector carries the line.  Sixteen near-identical functions written by a
 * macro would be sixteen places for the arithmetic to be wrong in one of them.
 *
 * 🔴 THE ACKNOWLEDGEMENT IS NOT GIVEN ON THE REPLAY PATH.  A deferred
 * interrupt was acknowledged when it arrived -- trap_dispatch() does it, so
 * that the local APIC does not hold the class busy for the length of the
 * deferral -- and this handler is entered a second time when the level drops.
 * EOI clears the highest bit in service at the moment it is written, so a
 * second one here would dismiss whatever interrupt the processor is actually
 * in, early and silently.
 *
 * This was the first handler in the tree that could genuinely be deferred:
 * the cross-processor messages live at class fifteen, which SPLHI is
 * deliberately below, and so did the timer until #522 moved it to class
 * fourteen, where SPLHI defers it too (#717).  <cpu/spl.h> said a handler
 * could not be made deferrable without being read; this is what reading one
 * found.
 */
static void
device_md_irq_trampoline(struct trap_frame *frame)
{
	unsigned int		irq = (unsigned int)frame->vector
					- IOAPIC_ISA_VECTOR_BASE;
	device_md_intr_t	handler;

	/*
	 * The vector is the one field a replayed frame is allowed to carry
	 * (trap_replay_vector()), which is what lets this trampoline be
	 * reached both ways.
	 */
	if (irq < DEVICE_MD_SLOTS) {
		handler = irq_handler[irq];
		if (handler != 0)
			handler((int)irq);
	}

	if (!trap_in_replay())
		lapic_eoi();

	/*
	 * #598 point 3: and a level line's controller told directly.  The
	 * processor's broadcast EOI clears the pin's Remote IRR only when the
	 * interrupt arrived marked level and its vector is the redirection
	 * entry's -- and QEMU's amd-iommu delivers a remapped message marked
	 * edge whatever it was (hw/i386/amd_iommu.c, lines 2094-2098 in 11.1.1,
	 * set no trigger mode), so no broadcast comes and the line is silent
	 * after its first interrupt.  The handler ran first, so the device has
	 * been told; a level line the forwarder masked stays masked.
	 */
	if (irq < DEVICE_MD_IRQ_MAX && device_md_irq_is_level(irq)) {
		ioapic_eoi((uint8_t)frame->vector);

		/*
		 * #857: the pin the deferral masked, given back now that the
		 * handler has run -- the only place both roads in meet.  Left
		 * masked if the handler masked it for its own flow control,
		 * which ioapic.c knows apart from the deferral's mask.
		 */
		if (trap_in_replay())
			(void)ioapic_replay_unmask_owned(
			    acpi_irq_to_gsi((uint8_t)irq),
			    IOAPIC_OWNER_LINE(irq));
	}
}

/*
 * #659: the processor a device interrupt is given.  The one registering it,
 * as it always was, when the words in use can name it: any id once the
 * remapping entries carry 32-bit ids, up to LAPIC_XAPIC_ID_MAX otherwise -- a
 * redirection entry's destination, a message's address (#598's C16), where
 * 255 is the broadcast.  Where they cannot, the boot processor, said once: a
 * free line refused because of where the asking thread ran was
 * irq_claim_test's [1] WRONG on a processor numbered 256 (QEMU's
 * sockets=2,cores=256, x2APIC left on by the firmware, nothing remapped).  Zero
 * when neither fits.
 */
static int	irq_target_said;

static int irq_target(uint32_t *apic_id)
{
	uint32_t self = lapic_id(), boot = cpu_to_apic(0);

	if (iommu_names_apic_id(self)) {
		*apic_id = self;
		return 1;
	}
	if (!iommu_names_apic_id(boot))
		return 0;

	if (__sync_bool_compare_and_swap(&irq_target_said, 0, 1))
		printf("device_md: apic id %u cannot be named without "
		       "interrupts remapped to 32-bit ids, so a device "
		       "interrupt registered there goes to the boot "
		       "processor, apic id %u (#659)\n", self, boot);
	*apic_id = boot;
	return 1;
}

/*
 * ⚠️ Nothing is ever displaced on this machine, and the contract's promise to
 * put back what was there is kept by there being nothing.  i386 means it --
 * ddb's keyboard handler claims IRQ 1 in the kernel and the userspace driver
 * takes the line over from it -- but no in-kernel driver here claims a device
 * line: the clock is on the local APIC's own timer, not a pin -- and when
 * it is on the HPET instead (#593), its pins are the clock's and refused
 * below, not shared (#600).  The day one does, this is where the saving goes,
 * and the overwrite below becomes wrong in a way that would otherwise be
 * silent.
 */
int
device_md_irq_register(unsigned int irq, device_md_intr_t handler)
{
	uint32_t	gsi, target;
	unsigned	holder;

	if (irq >= DEVICE_MD_IRQ_MAX || handler == 0)
		return 0;

	if (!ioapic_present())
		return 0;

	/*
	 * The pin, which is not the line number.  The firmware is entitled to
	 * say that ISA 0 arrives on GSI 2, and on a PC it does.
	 */
	gsi = acpi_irq_to_gsi((uint8_t)irq);
	if (!ioapic_owns(gsi))		/* the range, not the count: #598's C12 */
		return 0;
	if (!irq_target(&target))	/* C16, #659 */
		return 0;

	/*
	 * Handler, then vector, then pin -- each one is only reachable through
	 * the next, so this order is the one where nothing is reachable before
	 * it is ready.  Routing is what makes the interrupt arrive, and on a
	 * machine with more than one processor it can arrive before this
	 * function returns.
	 *
	 * 🔴 #600: AND THE PIN IS CLAIMED, NOT TAKEN.  With LegacyReplacement on,
	 * ISA 0's pin carries the HPET comparator every processor's tick comes
	 * from, and ISA 8's carries nothing, because the RTC no longer
	 * interrupts (IA-PC HPET 1.0a, 2.4.2.1): the HPET holds both (#593).
	 * This used to refuse lines 0 and 8 by their numbers, and line 2 --
	 * which a PC's MADT does not mention, so it arrives on ISA 0's pin too
	 * -- was routed over the tick.  The claim asks by the pin, and refuses
	 * any line whose pin somebody else holds, the clock or another line.
	 * Said, since a refusal a driver cannot read looks like a device that
	 * never interrupts.
	 */
	irq_handler[irq] = handler;
	trap_set_handler(DEVICE_MD_VECTOR(irq), device_md_irq_trampoline);
	if (!ioapic_claim_route(gsi, IOAPIC_OWNER_LINE(irq),
				(uint8_t)DEVICE_MD_VECTOR(irq), target,
				acpi_irq_flags((uint8_t)irq), &holder)) {
		irq_handler[irq] = 0;
		if (holder == IOAPIC_OWNER_UNROUTED)
			printf("device_md_irq_register: REFUSED -- ISA line %u "
			       "arrives on GSI %u, whose remapping entry could "
			       "not be written, and interrupts are remapped: "
			       "the pin stays masked (#684)\n", irq, gsi);
		else if (holder == IOAPIC_OWNER_CLOCK)
			printf("device_md_irq_register: REFUSED -- ISA line %u "
			       "arrives on GSI %u, the HPET's: this kernel "
			       "switched LegacyReplacement on for its clock, and "
			       "it stays on (#593, #600)\n", irq, gsi);
		else
			printf("device_md_irq_register: REFUSED -- ISA line %u "
			       "arrives on GSI %u, which ISA line %u holds "
			       "(#600)\n", irq, gsi,
			       holder - IOAPIC_OWNER_LINE(0));
		return 0;
	}

	return 1;
}

void
device_md_irq_unregister(unsigned int irq)
{
	if (irq >= DEVICE_MD_IRQ_MAX)
		return;

	/*
	 * And the mirror: the pin first, because until it is masked the line
	 * can still deliver, and it must deliver to something.  Masked and
	 * given back only if this line holds it (#600): a line that was refused,
	 * or whose pin the clock took, would otherwise mask its owner's.
	 */
	if (ioapic_present())
		ioapic_release(acpi_irq_to_gsi((uint8_t)irq),
			       IOAPIC_OWNER_LINE(irq));

	/*
	 * #598: the handler goes and the trampoline stays, as for a message
	 * slot (msi_release_vector()).  Masking stops the pin, not an
	 * interrupt it already sent: one pending while the caller holds the
	 * level high arrives after this returns, and must find something to
	 * acknowledge it rather than an unclaimed vector.
	 */
	irq_handler[irq] = 0;
}

/*
 * The console break (#382, and #428 for the debugger it reaches).
 *
 * ⚠️ NO PARK HERE, and its absence is the answer rather than a gap.  i386
 * stops the other processors before entering, because its debugger does not;
 * this one does it itself on the way in -- ddb_stop_others(), with the owner
 * taken by compare-and-swap so that two processors arriving together cannot
 * both think they are the operator.  Parking them here as well would be a
 * park racing the park that follows it.
 *
 * ⚠️ And the flag is `-r' and not i386's `-K'.  Two debuggers, two arming
 * flags, and the flag belongs to the debugger rather than to the console
 * driver that noticed the key.
 */
int
device_md_debugger_break(void)
{
	if (!ddb_enabled())
		return 0;

	Debugger("console break");
	return 1;
}

/*
 * ── An interrupt that is not a wire ──────────────────────────────────
 *
 * 🔑 The whole of "delivering" an MSI is an ordinary 32-bit store to an
 * ordinary physical address.  What makes it an interrupt is only where that
 * address points: 0xFEE00000 and up is the region the local APICs answer, and
 * the bits of the address say WHICH processor while the bits of the value say
 * WHICH vector.  There is nothing to route and no controller to program --
 * which is exactly why a device with MSI needs no entry in the firmware's
 * interrupt routing table, and why sixteen ISA lines stop being the ceiling.
 *
 * ⚠️ And exactly why an MSI-X table a driver could write is the same hole as
 * a DMA engine a driver could aim: from the device's side this is a store, and
 * the address it stores to is whatever the table says.  A driver that could
 * write 0x0 there would have the device scribble on page zero instead; one
 * that could write another processor's APIC address would deliver interrupts
 * nobody asked for.  It is the kernel that programs the table (#432, #511).
 *
 * The encodings below are the architecture's, in its "compatibility" format,
 * which is the one that exists on every x86 with a local APIC:
 *
 *   address   0xFEE00000 | (destination APIC id << 12)
 *             the low bits select redirection hints this does not use --
 *             physical destination, no redirection, for the reason
 *             ioapic_route() gives: an interrupt handled twice is worse than
 *             one handled slowly, and lowest-priority delivery hands the
 *             choice to the hardware before there is a scheduler with an
 *             opinion.
 *
 *   data      the vector, with delivery mode 000 (fixed) and the trigger bits
 *             clear.  ⚠️ An MSI is always edge -- the spec says level-trigger
 *             in the data word is for a bridge translating a wire, and a real
 *             MSI has no wire to be level ON.  So the #381 note about masking
 *             an edge line applies here in full.
 */
#define	MSI_ADDRESS_BASE	0xFEE00000ULL

/*
 * A message's address for a processor: its APIC id in bits 19:12, eight of
 * them.  An id they do not name one processor by is refused: past them a mask
 * would have cut it to its low byte and delivered to whichever processor has
 * that (#598's C16), and 255 is the broadcast (LAPIC_XAPIC_ID_MAX, #659).
 */
int msi_destination(uint32_t apic_id, unsigned long long *address)
{
	if (apic_id > LAPIC_XAPIC_ID_MAX)
		return 0;
	*address = MSI_ADDRESS_BASE | ((unsigned long long)apic_id << 12);
	return 1;
}

static volatile unsigned int	msi_next;	/* slots are handed out in order */
static uint32_t			msi_target[DEVICE_MD_MSI_MAX];	/* #659 */

/*
 * Claim a vector and say what a device must write to reach it.
 *
 * 🔑 Exported for the boot self-test and for device_md_msi_register() below,
 * and for nothing else.  It hands out an ADDRESS, which is the thing the
 * contract above refuses to hand out -- the difference between the two is
 * exactly who is trusted with it, and the answer is "this file and the test
 * that has no device".
 *
 * #659: msi_claim_vector() gives the slot to irq_target()'s processor;
 * msi_claim_vector_to() to the one named, for the self-test that aims a slot
 * at the highest APIC id, and refuses one the words in use cannot name.
 */
int
msi_claim_vector(device_md_intr_t handler, unsigned int *slot_out,
		 unsigned long long *addr_out, unsigned int *data_out)
{
	uint32_t	target;

	if (!lapic_present() || !irq_target(&target))
		return 0;
	return msi_claim_vector_to(target, handler, slot_out, addr_out,
				   data_out);
}

int
msi_claim_vector_to(uint32_t target, device_md_intr_t handler,
		    unsigned int *slot_out, unsigned long long *addr_out,
		    unsigned int *data_out)
{
	unsigned int	slot;
	unsigned int	vector;
	unsigned long long address;

	if (handler == 0 || slot_out == 0 || addr_out == 0 || data_out == 0)
		return 0;

	/*
	 * ⚠️ No local APIC means no address that means anything.  Answering an
	 * address anyway would hand back a number a device would faithfully
	 * write to, and the write would land in whatever is at 0xFEE00000 on a
	 * machine that has no APIC there.
	 */
	if (!lapic_present())
		return 0;

	/*
	 * Before a slot is spent on it: a processor the message can name
	 * (#659, iommu_names_apic_id()).  An id above LAPIC_XAPIC_ID_MAX is
	 * named only by the slot's remapping entry for 32-bit ids, written by
	 * msi_remap_vector(), which every programmer of a device calls next
	 * (<cpu/pci_msix.h>) -- so the address handed out for one is the old
	 * format's base, which names APIC id 0.  On hardware not a guess that
	 * can land: with entries for 32-bit ids, Intel refuses a message in the
	 * old format (EIME, Rev 5.20 §5.1.4), and AMD finds no entry for a slot
	 * nobody remapped.  QEMU passes a message in the old format through
	 * whatever EIME says (intel_iommu.c, vtd_interrupt_remap_msi()), so
	 * there a forgotten msi_remap_vector() lands on APIC id 0.
	 */
	if (!iommu_names_apic_id(target))
		return 0;
	if (target > LAPIC_XAPIC_ID_MAX)
		address = MSI_ADDRESS_BASE;
	else if (!msi_destination(target, &address))
		return 0;

	/*
	 * Handed out in order and never reclaimed by search, because a search
	 * would need the table to say which slots are free and the handler
	 * pointer is not that: a slot whose handler is zero may be one that was
	 * never used or one a device is still programmed to write to.  ⚠️ Which
	 * makes unregister leave the slot spent -- see below.
	 */
	/*
	 * #599: taken with a compare-and-swap.  It was a read and an
	 * increment, and two processors allocating at once got the same slot.
	 * device_master.c calls this under its irq_forward_lock now, but the
	 * boot self-test does not, and a counter safe only for some callers is
	 * a proof kept in another file.
	 */
	for (;;) {
		unsigned int	n = msi_next;

		if (n >= DEVICE_MD_MSI_MAX)
			return 0;
		if (__sync_bool_compare_and_swap(&msi_next, n, n + 1)) {
			slot = DEVICE_MD_MSI_BASE + n;
			break;
		}
	}
	vector = DEVICE_MD_VECTOR(slot);
	msi_target[slot - DEVICE_MD_MSI_BASE] = target;	/* #659: all 32 bits */

	/*
	 * The handler before the address, for the reason register does it in
	 * that order for a line: the address is what makes the interrupt
	 * possible, and a caller that programmed a device with it could see the
	 * first one arrive before this call returns.
	 */
	irq_handler[slot] = handler;
	trap_set_handler(vector, device_md_irq_trampoline);

	*slot_out = slot;
	*addr_out = address;
	*data_out = vector;

	return 1;
}

/*
 * 🔴 THE SLOT IS SPENT, NOT FREED, and that is a decision rather than an
 * omission.
 *
 * Giving up a line means masking a pin: after that the controller will not
 * deliver, whatever the device does.  There is no equivalent here.  The
 * address and the value are in the device's own table, this side cannot see
 * them, and nothing this function does can stop a device that still has them
 * from writing.  Handing the slot to a second caller would mean two
 * subsystems sharing a vector, one of which does not know the other exists.
 *
 * So the handler goes -- an arriving message finds nothing to run and is
 * acknowledged, which is a lost interrupt and not a wild call -- and the slot
 * is not reused.  Sixteen of them, and reclaiming one honestly means the
 * kernel owning the device's table, which is where #457 is going anyway.
 *
 * 🔴 #598: AND THE TRAMPOLINE STAYS, which is what keeps that promise.  This
 * used to take the vector's handler away as well, so an arriving message
 * found no trampoline to acknowledge it: an unclaimed vector, and an
 * unclaimed vector halts the machine.  A device can have a message on its
 * way when its driver lets go -- the card in irq_claim_test's [12] did, under
 * KVM -- and device_md_irq_trampoline() already acknowledges a slot with no
 * handler.
 */
static void
msi_release_vector(unsigned int slot)
{
	if (slot < DEVICE_MD_MSI_BASE || slot >= DEVICE_MD_SLOTS)
		return;

	irq_handler[slot] = 0;
}

/*
 * ── And the operation the contract actually names ────────────────────
 *
 * The caller names a device and one of its table entries.  This finds the
 * capability, claims a vector, decides the address and the value, and writes
 * them into the device's table -- so no address ever crosses back, which is
 * the whole reason the contract is shaped that way (<device/device_machdep.h>).
 *
 * ⚠️ The device is REMEMBERED, because unregister has to reach it.  Giving up
 * a line means masking a pin and the controller stops delivering whatever the
 * device does; here the address is in the device's own table and the only way
 * to stop it is to put the mask back there.  Which this side can do, and only
 * because it is the side that wrote them.
 */
static struct pci_msix	msi_device[DEVICE_MD_MSI_MAX];
static unsigned int	msi_entry_of[DEVICE_MD_MSI_MAX];

/*
 * #977: and the slots given to a function's plain MSI, which has no table:
 * cap is nonzero while the slot is one.  A slot is one of the two kinds at
 * most.  A function's MSI is one message, so a second registration of it is
 * refused rather than pointed at another vector over the first.
 */
static struct pci_msi	msi_plain[DEVICE_MD_MSI_MAX];

/*
 * #598: <cpu/pci_msix.h> says why every programmer of a device calls these.
 * The slot's remapping entry is the slot's: its index in the map is the
 * slot's number among the MSI slots, and its vector is the slot's.  Its
 * destination is the one msi_claim_vector() chose, all 32 bits of it (#659):
 * it was read back out of the address's eight, which cannot hold an x2APIC id.
 */
int
msi_remap_vector(unsigned int slot, unsigned int bus, unsigned int dev,
		 unsigned int func, unsigned long long *address,
		 unsigned int *data)
{
	uint64_t	ra = *address;
	uint32_t	rd = *data;

	if (!iommu_interrupts_remapped())
		return 1;
	if (slot < DEVICE_MD_MSI_BASE || slot >= DEVICE_MD_SLOTS
	    || !iommu_remap_msi(slot - DEVICE_MD_MSI_BASE,
				(uint16_t)((bus << 8) | (dev << 3) | func),
				(uint8_t)*data,
				msi_target[slot - DEVICE_MD_MSI_BASE],
				&ra, &rd))
		return 0;

	*address = ra;
	*data = rd;
	return 1;
}

int
msi_entry_live(unsigned int slot, unsigned int bus, unsigned int dev,
	       unsigned int func)
{
	if (slot < DEVICE_MD_MSI_BASE || slot >= DEVICE_MD_SLOTS)
		return 0;
	return iommu_msi_entry_live(slot - DEVICE_MD_MSI_BASE,
				    (uint16_t)((bus << 8) | (dev << 3) | func),
				    (uint8_t)DEVICE_MD_VECTOR(slot));
}

/* #684: answers whether the slot's remapping entry is gone. */
int
msi_unremap_vector(unsigned int slot, unsigned int bus, unsigned int dev,
		   unsigned int func)
{
	if (slot < DEVICE_MD_MSI_BASE || slot >= DEVICE_MD_SLOTS)
		return 1;
	return iommu_forget_msi(slot - DEVICE_MD_MSI_BASE,
				(uint16_t)((bus << 8) | (dev << 3) | func),
				(uint8_t)DEVICE_MD_VECTOR(slot));
}

/*
 * ── #598's C10: a slot attached to its function, and detached ─────────
 *
 * A function's MSI-X enable is one bit for all its entries, so detaching one
 * asks "was that the function's last?" before clearing it -- and attaching
 * used to arm and enable first and record the slot after.  Asked between the
 * two, on another processor, the question answered yes and cleared the enable
 * under an entry just armed: an interrupt nobody asked to silence.  So the
 * record comes first, and the two halves take one lock of this file's own.
 * device_master.c holds irq_forward_lock around its calls as well, and a
 * layer right only because of a lock in another file is right by accident.
 *
 * A leaf, taken by callers at splhigh() with irq_forward_lock held, and by
 * the boot's tests: nothing below it takes this lock again.
 */
static hw_lock_data_t	msi_function_lock;

void
msi_attach(unsigned int slot, const struct pci_msix *m, unsigned int entry,
	   unsigned long long addr, unsigned int data)
{
	unsigned int i = slot - DEVICE_MD_MSI_BASE;

	hw_lock_lock(&msi_function_lock);
	msi_device[i] = *m;
	msi_entry_of[i] = entry;

	/*
	 * The table before the enable, so the device cannot be let loose on an
	 * entry that has not been written yet -- and the entry is armed by
	 * pci_msix_arm()'s last store, which is what makes "written" a moment
	 * rather than a stretch.
	 */
	pci_msix_arm(m, entry, addr, data);
	pci_msix_enable(m);
	hw_lock_unlock(&msi_function_lock);
}

int
msi_detach(unsigned int slot, struct pci_msix *gone)
{
	unsigned int	i = slot - DEVICE_MD_MSI_BASE, j;
	int		last = 1, had;

	hw_lock_lock(&msi_function_lock);
	had = msi_device[i].table != 0;
	if (had) {
		*gone = msi_device[i];

		/*
		 * 🔴 The DEVICE first, and the handler second -- the caller
		 * releases the vector after this.  Between the two an arriving
		 * message finds a handler that still knows what to do with it;
		 * the other order leaves a window where the device is still
		 * armed at a vector nobody claims, and an unclaimed vector
		 * halts the machine.
		 */
		pci_msix_disarm(&msi_device[i], msi_entry_of[i]);
		msi_device[i].table = 0;

		/*
		 * 🔴 AND THE FUNCTION'S OWN ENABLE BIT, which nothing used to
		 * put back (#520).  Disarming the entry stops the interrupt;
		 * it leaves the device MSI-X-enabled, and a device left in a
		 * state its driver did not choose is a device whose registers
		 * may not be where the driver looks for them.  A legacy
		 * virtio-pci device moves its configuration by four bytes on
		 * exactly this bit.
		 *
		 * ⚠️ Only when this was the LAST entry of that function.  The
		 * enable is per function and the entries are per vector, so
		 * clearing it with another vector still armed would silence an
		 * interrupt nobody asked to silence.  Compared by bus address
		 * rather than by mapping, because two slots of one device are
		 * two records of the same function.
		 */
		for (j = 0; j < DEVICE_MD_MSI_MAX; j++)
			if (msi_device[j].table != 0
			    && msi_device[j].segment == gone->segment
			    && msi_device[j].bus == gone->bus
			    && msi_device[j].dev == gone->dev
			    && msi_device[j].func == gone->func) {
				last = 0;
				break;
			}

		if (last)
			pci_msix_disable(gone);
	}
	hw_lock_unlock(&msi_function_lock);
	return had;
}

/*
 * #977: a plain MSI attached to its slot, and detached, under the same lock
 * and in the same order as the two above: the record first, the device
 * after.  Zero from attach, and nothing recorded or written, when the
 * function's MSI is another slot's already or the message does not fit it.
 */
/* Whether the function's MSI is a slot's already; msi_function_lock held. */
static int
msi_plain_taken(const struct pci_msi *p)
{
	unsigned int j;

	for (j = 0; j < DEVICE_MD_MSI_MAX; j++)
		if (msi_plain[j].cap != 0
		    && msi_plain[j].segment == p->segment
		    && msi_plain[j].bus == p->bus
		    && msi_plain[j].dev == p->dev
		    && msi_plain[j].func == p->func)
			return 1;
	return 0;
}

/*
 * The same, asked before a vector is claimed, so that a refusal spends no
 * slot.  msi_attach_plain() asks again under the lock it holds while it
 * records, and that answer is the one that counts.
 */
static int
msi_plain_held(const struct pci_msi *p)
{
	int held;

	hw_lock_lock(&msi_function_lock);
	held = msi_plain_taken(p);
	hw_lock_unlock(&msi_function_lock);
	return held;
}

static int
msi_attach_plain(unsigned int slot, const struct pci_msi *p,
		 unsigned long long addr, unsigned int data)
{
	unsigned int	i = slot - DEVICE_MD_MSI_BASE;
	int		ok;

	hw_lock_lock(&msi_function_lock);
	ok = !msi_plain_taken(p);
	if (ok) {
		msi_plain[i] = *p;
		if (!pci_msi_arm(p, addr, data)) {
			msi_plain[i].cap = 0;
			ok = 0;
		}
	}
	hw_lock_unlock(&msi_function_lock);
	return ok;
}

static int
msi_detach_plain(unsigned int slot, struct pci_msi *gone)
{
	unsigned int	i = slot - DEVICE_MD_MSI_BASE;
	int		had;

	hw_lock_lock(&msi_function_lock);
	had = msi_plain[i].cap != 0;
	if (had) {
		*gone = msi_plain[i];
		/*
		 * 🔴 The device before the handler, as msi_detach() says.  And
		 * its enable goes with it: the function has the one message,
		 * and without per-vector masking disabling is the only stop.
		 */
		pci_msi_disarm(&msi_plain[i]);
		msi_plain[i].cap = 0;
	}
	hw_lock_unlock(&msi_function_lock);
	return had;
}

/*
 * #977: a function with no MSI-X table and MSI's capability has one message,
 * entry 0.  It got no message at all, and its driver took its INTx line --
 * which is refused when another task's device raises the same line (#972).
 * The vector and its remapping entry are claimed as for a table's entry.
 * #590: a function with neither, the one answer that means it, is
 * KERN_NOT_SUPPORTED; an entry other than 0 is one it has not.
 */
static kern_return_t
msi_register_plain(unsigned int bus, unsigned int dev, unsigned int func,
		   unsigned int entry, device_md_intr_t handler,
		   unsigned int *slot_out)
{
	struct pci_msi		p;
	unsigned int		slot = 0, data = 0;
	unsigned long long	addr = 0;

	if (!pci_msi_probe(0, (uint8_t)bus, (uint8_t)dev, (uint8_t)func, &p))
		return KERN_NOT_SUPPORTED;
	if (entry != 0)
		return KERN_INVALID_ARGUMENT;
	if (msi_plain_held(&p))
		return KERN_FAILURE;
	if (!msi_claim_vector(handler, &slot, &addr, &data))
		return KERN_FAILURE;
	if (!msi_remap_vector(slot, bus, dev, func, &addr, &data)) {
		msi_release_vector(slot);
		return KERN_FAILURE;
	}
	if (!msi_attach_plain(slot, &p, addr, data)) {
		if (!msi_unremap_vector(slot, bus, dev, func))
			printf("msi_register_plain: WRONG -- slot %u's remapping "
			       "entry could not be forgotten: the function may "
			       "still reach its vector (#684)\n", slot);
		msi_release_vector(slot);
		return KERN_FAILURE;
	}
	*slot_out = slot;
	return KERN_SUCCESS;
}

kern_return_t
device_md_msi_register(unsigned int bus, unsigned int dev, unsigned int func,
		       unsigned int entry, device_md_intr_t handler,
		       unsigned int *slot_out)
{
	struct pci_msix		m;
	unsigned int		slot = 0, data = 0;
	unsigned long long	addr = 0;

	if (slot_out == 0 || handler == 0)
		return KERN_INVALID_ARGUMENT;

	/* #977: MSI-X first, and plain MSI where there is no table. */
	if (!pci_msix_probe(0, (uint8_t)bus, (uint8_t)dev, (uint8_t)func, &m))
		return msi_register_plain(bus, dev, func, entry, handler,
					  slot_out);

	if (entry >= m.vectors)
		return KERN_INVALID_ARGUMENT;

	if (!msi_claim_vector(handler, &slot, &addr, &data))
		return KERN_FAILURE;

	/*
	 * #598: and as the device must be given it.  A slot that cannot have a
	 * remapping entry is not given out: its message in the old format
	 * would be refused.
	 */
	if (!msi_remap_vector(slot, bus, dev, func, &addr, &data)) {
		msi_release_vector(slot);
		return KERN_FAILURE;
	}

	msi_attach(slot, &m, entry, addr, data);

	*slot_out = slot;
	return KERN_SUCCESS;
}

void
device_md_msi_unregister(unsigned int slot)
{
	struct pci_msix	gone;
	struct pci_msi	plain;
	unsigned int	bus = 0, dev = 0, func = 0;
	int		detached = 0, forgot = 1, live = 0;	/* #684 */

	if (slot < DEVICE_MD_MSI_BASE || slot >= DEVICE_MD_SLOTS)
		return;

	/*
	 * #598: and the slot's remapping entry, after the device stops using
	 * it -- so that the device, told to stop and not doing so, is refused
	 * instead of reaching whoever holds the vector next.  #977: a table's
	 * entry or a plain MSI, whichever the slot was given.
	 */
	if (msi_detach(slot, &gone)) {
		bus = gone.bus;
		dev = gone.dev;
		func = gone.func;
		detached = 1;
	} else if (msi_detach_plain(slot, &plain)) {
		bus = plain.bus;
		dev = plain.dev;
		func = plain.func;
		detached = 1;
	}

	/*
	 * #684: what the forget answered, and the entry read back from the
	 * table: the two halves have to agree.  A forget whose failure was
	 * dropped calls an entry gone that is still live.
	 */
	if (detached) {
		forgot = msi_unremap_vector(slot, bus, dev, func);
		live = msi_entry_live(slot, bus, dev, func);
	}
	if (forgot && live)
		printf("device_md_msi_unregister: WRONG -- slot %u's remapping "
		       "entry is still live, though its forget said it was "
		       "gone (#684)\n", slot);

	/*
	 * #684: and said when its entry could not be forgotten -- its write or
	 * its invalidation failed, and the device may still reach the vector.
	 * The handler goes all the same: slots are handed out in order and never
	 * again (msi_claim_vector_to()), so the vector reaches no new owner, and
	 * a handler kept for a driver that unregistered would be called for a
	 * device it no longer runs.  The trampoline acknowledges a slot with no
	 * handler.
	 */
	if (!forgot)
		printf("device_md_msi_unregister: WRONG -- slot %u's remapping "
		       "entry could not be forgotten: the device may still "
		       "reach its vector (#684)\n", slot);
	msi_release_vector(slot);
}

/*
 * ── What polices this machine's DMA (#432 stage 3d) ──────────────────
 *
 * The three calls device_master.c needs to confine a device, and the whole of
 * what the machine-independent side has to know about remapping hardware: it
 * asks whether there is any, and grants and revokes ranges by physical
 * address.  Which vendor, how many engines, what a page table looks like and
 * how an engine is made to forget are all below this line.
 *
 * 🔑 A DEVICE IS NAMED BY ITS BUS ADDRESS AND NOTHING ELSE.  That is the name
 * an IOMMU indexes by, so it is the name that crosses here -- no handle, no
 * pointer, nothing this kernel invented and would then have to translate.
 */
int
device_md_dma_isolates(void)
{
	return iommu_can_isolate();
}

/*
 * #1179: nor are two that one domain is for, wherever they are.  Each is asked
 * about by the id that it sends as: of the same group as its own -- but of one
 * in no group, which was not there when they were read or did not fit, the id
 * whose domain its requests go through.  And of a device and itself, one that
 * shares its id with any.
 */
static int
one_domain(uint16_t a, uint16_t b)
{
	uint16_t as_a, as_b;
	int shares = iommu_shares_id(a, &as_a);

	(void) iommu_shares_id(b, &as_b);
	return iommu_can_isolate() && (a != b || shares)
	    && iommu_group_of(as_a) == iommu_group_of(as_b);
}

int
device_md_dma_apart(unsigned int a, unsigned int b)
{
	return a > 0xFFFFu || b > 0xFFFFu
	    || (pci_acs_apart((uint16_t)a, (uint16_t)b)
		&& !one_domain((uint16_t)a, (uint16_t)b));
}

/*
 * 🔑 SAID ONCE PER DEVICE, on the grant that gives it a domain: from that instant
 * it reaches memory, what it was given and nothing else, where it had reached
 * none since its claim (#610) -- and it happens deep inside an RPC, at a moment
 * no boot log would otherwise mention.  Printing it on every grant would bury
 * it; printing it when the count of devices in one goes up names each once.
 */
static void
domain_said(uint16_t bdf, unsigned before, uint64_t iova)
{
	const uint16_t *ids;

	if (iommu_domain_count() == before)
		return;
	printf("iommu: %02x:%02x.%u is now in %s, "
	       "and sees its first buffer at 0x%lx — an address that "
	       "is not where the memory is\n",
	       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
	       (unsigned)(bdf & 7),
	       iommu_groups_ids(iommu_groups(), &bdf, &ids) == 1
	       ? "a domain of its own" : "the one domain of its group",
	       (unsigned long)iova);
}

int
device_md_dma_grant(unsigned int bdf, unsigned long pa, unsigned long size,
		    int read, int write, unsigned long limit,
		    unsigned long *dma_addr)
{
	uint64_t iova = 0;
	unsigned before;
	int ok;

	/*
	 * ⚠️ The width is checked here rather than trusted from the caller.  A
	 * bdf is sixteen bits on the bus and the RPC that carries it is a
	 * natural_t, so a caller with a stale idea of the encoding would index
	 * the device table with a number that is not a device -- which on AMD
	 * lands in a 65536-entry table and reaches whatever entry that is.
	 */
	if (bdf > 0xFFFFu)
		return 0;

	before = iommu_domain_count();
	ok = iommu_grant((uint16_t)bdf, (uint64_t)pa, (uint64_t)size,
			 read, write, (uint64_t)limit, &iova);
	if (ok != IOMMU_GRANTED)			/* #610 */
		return ok == IOMMU_STILL_MAPPED ? DEVICE_MD_DMA_STILL_MAPPED
						: DEVICE_MD_DMA_NOT_GRANTED;

	domain_said((uint16_t)bdf, before, iova);

	if (dma_addr != 0)
		*dma_addr = (unsigned long)iova;

	return DEVICE_MD_DMA_GRANTED;
}

int
device_md_dma_grant_pages(unsigned int bdf, const unsigned long *pa,
			  unsigned int n, int read, int write,
			  unsigned long limit, unsigned long *dma_addr,
			  int *identity)
{
	uint64_t iova = 0;
	unsigned before;
	int ok, id = 0;

	if (bdf > 0xFFFFu)
		return 0;

	/*
	 * 🔑 The list arrives as unsigned long and the engine wants uint64_t,
	 * and on this machine those are the same width -- which is exactly why
	 * the cast is written rather than the array passed straight through.
	 * The day a target has them differ, this is the line that will not
	 * compile instead of the one that silently reads half of each entry.
	 */
	_Static_assert(sizeof(unsigned long) == sizeof(uint64_t),
		       "the page list is handed to the iommu unconverted");

	before = iommu_domain_count();
	ok = iommu_grant_pages((uint16_t)bdf, (const uint64_t *)pa, n,
			       read, write, (uint64_t)limit, &iova, &id);
	if (ok != IOMMU_GRANTED)			/* #610 */
		return ok == IOMMU_STILL_MAPPED ? DEVICE_MD_DMA_STILL_MAPPED
						: DEVICE_MD_DMA_NOT_GRANTED;

	domain_said((uint16_t)bdf, before, iova);

	if (dma_addr != 0)
		*dma_addr = (unsigned long)iova;
	if (identity != 0)
		*identity = id;

	return DEVICE_MD_DMA_GRANTED;
}

int
device_md_dma_translates(unsigned int bdf)
{
	if (bdf > 0xFFFFu)
		return 0;

	return iommu_translates((uint16_t)bdf);
}

int
device_md_dma_revoke(unsigned int bdf, unsigned long pa, unsigned long size)
{
	if (bdf > 0xFFFFu)
		return DEVICE_MD_DMA_NOT_GRANTED;

	switch (iommu_revoke((uint16_t)bdf, (uint64_t)pa, (uint64_t)size)) {
	case IOMMU_REVOKED:
		return DEVICE_MD_DMA_REVOKED;
	case IOMMU_STILL_MAPPED:
		return DEVICE_MD_DMA_STILL_MAPPED;	/* #610 */
	default:
		return DEVICE_MD_DMA_NOT_GRANTED;
	}
}

int
device_md_dma_still_granted(unsigned long pa, unsigned long size)
{
	return iommu_grant_stands((uint64_t)pa, (uint64_t)size);	/* #610 */
}

int
device_md_dma_faults(unsigned int bdf, struct device_md_faults *a)
{
	struct iommu_fault_answer f;

	if (bdf > 0xFFFFu)
		return 0;

	/*
	 * 🔴 DRAINED HERE, and in the same hold as the count is read, so the
	 * answer is current.  #599: the reporter thread drains every 100 ms as
	 * well -- `undrained' says how many this call still found -- and it is
	 * the one that prints; a driver's question never does.
	 */
	iommu_fault_ask((uint16_t)bdf, &f);

	a->count = (unsigned)f.recorded;
	a->last = (unsigned long)f.last_address;
	a->lost = (unsigned)f.lost;
	a->undrained = (unsigned)f.undrained;
	return 1;
}

int
device_md_dma_confined(unsigned int bdf)
{
	if (bdf > 0xFFFFu)
		return 0;

	return iommu_domain_confined((uint16_t)bdf);	/* #599: locked */
}

int
device_md_dma_close(unsigned int bdf)
{
	if (bdf > 0xFFFFu)
		return DEVICE_MD_DMA_LEFT_OPEN;

	switch (iommu_device_close((uint16_t)bdf)) {
	case IOMMU_CLOSED:	return DEVICE_MD_DMA_CLOSED;
	case IOMMU_LEFT_OPEN:	return DEVICE_MD_DMA_LEFT_OPEN;
	case IOMMU_CLOSE_FAILED: break;
	}
	return DEVICE_MD_DMA_CLOSE_FAILED;
}

unsigned int
device_md_dma_reach(unsigned int bdf)
{
	if (bdf > 0xFFFFu)
		return DEVICE_DMA_UNCONFINED;

	switch (iommu_device_reach((uint16_t)bdf)) {
	case IOMMU_REACHES_GRANTS:	return DEVICE_DMA_IN_DOMAIN;
	case IOMMU_REACHES_NOTHING:	return DEVICE_DMA_CLOSED;
	case IOMMU_REACHES_ALL:		break;
	}
	return DEVICE_DMA_UNCONFINED;
}

int
device_md_dma_identity(unsigned int bdf)
{
	if (bdf > 0xFFFFu)
		return 0;

	return iommu_domain_identity((uint16_t)bdf);
}

int
device_md_dma_is_identity(unsigned int bdf)
{
	if (bdf > 0xFFFFu)
		return 0;

	return iommu_domain_is_identity((uint16_t)bdf);
}

int
device_md_dma_release(unsigned int bdf)
{
	if (bdf > 0xFFFFu)
		return 0;

	return iommu_domain_release((uint16_t)bdf);
}
