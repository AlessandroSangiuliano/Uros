/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	device_machdep.h — what the device master needs from the machine (#457).
 *
 *	device_master.c is fourteen RPCs through which a user-space driver
 *	reaches hardware, and almost none of it is machine-dependent: the port
 *	checks, the task lookups, the mapping and the interrupt bookkeeping are
 *	the same everywhere.  What differs is nine operations, and they are
 *	named here so the RPC file can be read without knowing which machine it
 *	is on.
 *
 *	🔑 A contract and not a ladder of #if.  The file used to include
 *	<i386/pci/pci.h>, <i386/pci/pcibios.h>, <i386/ipl.h>, <i386/pio.h>,
 *	<i386/misc_protos.h> and <i386/ioapic.h> outside any conditional --
 *	which is why compiling it for x86-64 pulled in <mach/i386/vm_types.h>
 *	behind them, where vm_offset_t is thirty-two bits.  Six declarations in
 *	one place cost less than six conditionals in six, and the next machine
 *	inherits a list of what it has to answer rather than a diff to make.
 *
 *	⚠️ The two implementations are not the same shape underneath, and that
 *	is the point of naming the operation instead of the mechanism:
 *
 *	  configuration space   i386 reaches it through the BIOS-era tag;
 *	                        x86-64 through ECAM where the machine has one
 *	                        and the port pair where it does not
 *
 *	  masking an interrupt  i386 has an 8259 behind an I/O APIC that may or
 *	                        may not be in use; x86-64 has no 8259 in the
 *	                        picture at all and masks the pin
 *
 *	  claiming a line       i386 writes a handler, a unit and a priority
 *	                        into three parallel arrays the dispatch reads;
 *	                        x86-64 picks a vector, claims it in the IDT
 *	                        dispatch table and points an I/O APIC pin at it
 *
 *	  entering the          i386 must stop the other processors before it
 *	  debugger              does; x86-64's debugger stops them itself
 */

#ifndef	_DEVICE_DEVICE_MACHDEP_H_
#define	_DEVICE_DEVICE_MACHDEP_H_

#include <stdint.h>
#include <mach/kern_return.h>
#include <mach/machine/vm_types.h>

/*
 * One aligned 32-bit configuration register.
 *
 * ⚠️ Addressed by bus/device/function and not by a tag: a tag is a thing one
 * of the two mechanisms happens to have, and the RPC does not have one to
 * give.  Segment zero is implied -- the interface above has no field for a
 * segment either, which is #427's other half and is written down there.
 *
 * A read of a function that is not there answers 0xFFFFFFFF, because that is
 * what the bus returns.  A caller enumerating has to know that number.
 *
 * 🔴 ONE ACCESS IS ONE INDIVISIBLE STEP, on every target and against every
 * other configuration access on any processor.  The port mechanisms are
 * several port accesses (the address, then the data) and each target
 * serialises them under pci_cfg_port_lock, taken with interrupts off;
 * device_master.c's lock order names that lock as a leaf and calls these from
 * inside other sections on that basis.  No task can reach the ports:
 * device_md_io_reserved() names them, and every door to a port asks it -- the
 * claim, read and write RPCs on both targets (below port 0x10000 and above
 * it), and on i386 the I/O permission bitmap and the iopl device's emulated
 * reads too (#594).  i386 had no such lock until #597, and at -smp 4 its
 * reads answered about other devices.
 */
extern unsigned int	device_md_pci_read(unsigned int bus, unsigned int slot,
					   unsigned int func, unsigned int reg);
extern void		device_md_pci_write(unsigned int bus, unsigned int slot,
					    unsigned int func, unsigned int reg,
					    unsigned int value);

/*
 * Is this interrupt level-triggered?
 *
 * Asked because a level-triggered line has to be masked until the driver
 * says it has been serviced, and an edge-triggered one does not.  A machine
 * that cannot tell answers 0: treating a level line as edge loses interrupts,
 * treating an edge line as level does not, so the safe direction is the one
 * that keeps the mask in place.
 */
extern int		device_md_irq_is_level(unsigned int irq);

/* Stop and resume delivery of one interrupt. */
extern void		device_md_irq_mask(unsigned int irq);

/*
 * The pending count of a forwarded line, noted and taken (#538).
 *
 * 🔑 THE HANDLER INCREMENTS ON WHICHEVER PROCESSOR TOOK THE INTERRUPT, and
 * the drain thread reads-and-zeroes on its own.  splhigh() around the drain
 * masks that processor's interrupts and nobody else's, so a front noted on a
 * second processor between the read and the zero was simply lost -- and a
 * plain `++' against an exchange is no better, because an unlocked
 * read-modify-write can land its store after the exchange and count the
 * front twice.  Both halves are locked instructions: `lock add' to note,
 * `xchg' to take.
 *
 * Behind the machine because <sync/atomic.h> is x86-64's own and this table
 * is machine-independent; i386 spells the same two instructions inline.
 */
extern void		device_md_irq_pending_note(volatile unsigned int *p);
extern unsigned int	device_md_irq_pending_take(volatile unsigned int *p);
extern void		device_md_irq_unmask(unsigned int irq);

/*
 * One I/O port access, `size' bytes wide (1, 2 or 4).
 *
 * 🔑 Here rather than behind a per-machine <io.h>, because the operation is
 * what the RPC has and the instruction is what the machine has.  i386 spells
 * the port type i386_ioport_t and x86-64 has no such name; naming the access
 * means neither spelling reaches this file.
 *
 * ⚠️ A size that is not 1, 2 or 4 reads as zero and writes nothing.  The RPC
 * above validates it, and this is the second half of that check rather than a
 * repetition of it: a machine asked for a width it does not have must not
 * pick the nearest one.
 */
extern unsigned int	device_md_io_read(unsigned int port, unsigned int size);
extern void		device_md_io_write(unsigned int port, unsigned int size,
					   unsigned int value);

/*
 * A task has claimed, or given back, a range of legacy I/O ports (#497).
 *
 * 🔑 THE MACHINE IS THE ONLY THING THAT KNOWS WHAT IS AT AN ADDRESS.  The
 * range check that makes a claim mean anything is machine-independent -- a
 * port is a number and an owner is a task -- but the CONSEQUENCE is not: on
 * x86-64 a claim covering COM1 is the kernel's console being asked to step
 * back, because that is the chip it has been writing since the machine could
 * print.  A port number means nothing to device_master.c and everything here.
 *
 * ⚠️ Called after the claim is recorded and before the reply, so a driver
 * that gets KERN_SUCCESS knows the kernel has already stopped writing.  The
 * other order would hand a driver a chip the kernel was still using for as
 * long as the reply took.
 *
 * #1213: one at a time, and in the order in which the ranges were claimed and
 * given back: device_master.c holds a lock of its own from the change of its
 * table until these have returned.  With that mutex held and no other lock.
 */
extern int		device_md_io_claimed(unsigned int base,
					     unsigned int count,
					     unsigned int *klog_from);	/* 1: the kernel's own user of the range stepped back -- the console for COM1 (*klog_from = where its log continues), the break-key reader for the 8042 (#599) */
extern void		device_md_io_unclaimed(unsigned int base,
					       unsigned int count);

/*
 * #499: the framebuffer the loader lit, as the machine has it, for
 * device_framebuffer().  Answers 1 and fills `fb' when this target publishes
 * one; 0 where it does not -- no framebuffer, a text mode, or a target that
 * publishes none.
 */
struct device_md_framebuffer {
	uint64_t	addr;		/* physical */
	uint32_t	pitch;		/* bytes per scanline */
	uint32_t	width;		/* pixels */
	uint32_t	height;		/* pixels */
	uint32_t	bpp;		/* bits per pixel */
	uint8_t		red_pos, red_size;
	uint8_t		green_pos, green_size;
	uint8_t		blue_pos, blue_size;
};
extern int		device_md_framebuffer(struct device_md_framebuffer *fb);

/*
 * #499: the first mapping of the published framebuffer was made in `task', and
 * the last one is gone.  The machine's own user of the screen steps back and
 * comes back: on x86-64 the framebuffer console, which says so first.  The task
 * is passed for the log line only.  Called by device_master.c with no lock held,
 * after the mapping is recorded and after the record is gone.
 */
extern void		device_md_framebuffer_handed(unsigned long task);
extern void		device_md_framebuffer_returned(unsigned long task);

/*
 * #599: set the divisor of the 16550 at `base' under the lock the kernel's
 * own writes to that chip take, and read it back.  Answers 1 when done, 0
 * when this machine knows no such chip there.  The caller has checked the
 * claim.
 */
extern int		device_md_io_set_divisor(unsigned int base,
						 unsigned int divisor,
						 unsigned int *readback);

/*
 * #599: a chip whose registers are reached only by the task that claimed all
 * of them: answers 1 and the window to claim when [port, port + size) touches
 * one of those registers.  An unclaimed port is otherwise open to every holder
 * of the master port, and a task that wrote one register of COM1 -- LCR,
 * opening the divisor latch -- reached the console's chip without claiming
 * anything.  A register a probe must reach before it claims (COM1's scratch
 * register) is not one of them.
 */
extern int		device_md_io_window(unsigned int port,
					    unsigned int size,
					    unsigned int *base,
					    unsigned int *count);

/*
 * #599: a write that would open a 16550's divisor latch (LCR bit 7).  The
 * divisor is set only by device_io_port_set_divisor, under the lock the
 * kernel's own writes to the chip take.
 */
extern int		device_md_io_opens_latch(unsigned int port,
						 unsigned int size,
						 unsigned int data);

/*
 * #599: from device_master to the machine: whether some task holds a claim
 * covering `port'.  For a machine layer whose own user of a port stands back
 * while one does (i386's break-key reader and the 8042), asked after the
 * table changed, so the last to ask reads the last change.  Takes no lock:
 * an RCU read section, safe with interrupts off.
 */
extern int		device_io_port_held(unsigned int port);

/*
 * Whether a range of legacy ports touches one the kernel keeps for itself,
 * and whose it is (#508).  Returns the owner's name, or 0.
 *
 * 🔑 NOT EVERY CHIP A CLAIM CAN NAME IS A CHIP A DRIVER MAY HAVE.  COM1 is
 * lent (device_md_io_claimed() above: the console steps back); a ruler is
 * not, because the kernel's own sense of time is measured against it and a
 * task that could reprogram it could make every later measurement lie
 * without touching anything the kernel would notice.  Asked before a claim is
 * recorded, so a refused range never exists in the table even briefly.
 */
extern const char	*device_md_io_reserved(unsigned int base,
					       unsigned int count);

/*
 * What runs when the line fires.  Called with the interrupt number, in
 * interrupt context, on whichever processor took it.
 */
typedef void	(*device_md_intr_t)(int irq);

/*
 * Make `handler' the thing that runs for `irq', and put back whatever was
 * there before.
 *
 * 🔴 THERE IS NO PRIORITY ARGUMENT, and its absence is the design.
 *
 * i386 takes one -- take_irq(pic, unit, spl, intr) -- because there the level
 * is a number kept beside the handler in intpri[], consulted by the dispatch
 * in interrupt.S.  x86-64 cannot take one, because there a vector's priority
 * class IS its top four bits (<cpu/spl.h>): choosing the vector is choosing
 * the priority, and there is no second table to put a level in.  A machine
 * handed SPL6 there would have to either ignore it -- an argument that is not
 * an argument -- or route the line to a vector picked to match, which is
 * choosing hardware from a software constant.
 *
 * So the operation says which line and what runs, and the machine answers at
 * the level it has for devices.  That is what both of them meant anyway: the
 * only value this file's caller ever passed was SPL6, once, for every line.
 *
 * 🔑 And the machine remembers what it displaced.  It used to be the caller
 * that did, in three arrays of intr_t, unit and spl -- which is i386's idea of
 * a handler, its idea of an argument, and a priority this machine does not
 * have, all held in machine-independent code so that unregister could put
 * them back.  Saved here, the shape of what was there is the machine's
 * business and unregister needs no arguments beyond the line.
 *
 * Answers zero if the line cannot be claimed -- there is no vector for it, or
 * no controller to route it through -- and in that case nothing was displaced
 * and unregister must not be called.
 *
 * ⚠️ One handler per line.  Sharing an interrupt is a thing PCI does and this
 * cannot express; the caller above enforces one registration per line, and
 * the day that changes it changes here first.
 */
extern int		device_md_irq_register(unsigned int irq,
					       device_md_intr_t handler);
extern void		device_md_irq_unregister(unsigned int irq);

/*
 * The console driver saw the break key: stop here, if a debugger was asked
 * for.  Answers whether it did -- zero means none is armed and the driver
 * should deliver the byte as ordinary input.
 *
 * Returns when the operator continues, in the driver's own RPC context (#382).
 *
 * 🔑 The whole operation and not just "is the debugger armed", because what
 * has to happen around the entry is not the same on the two machines.  i386
 * stops the other processors HERE, before anything slow: with an NMI park
 * done later, one of them can start a TLB shootdown in the window and wait
 * for an acknowledgement from a processor that is about to stop.  x86-64's
 * debugger stops them itself on the way in, so a second park here would be a
 * park racing a park.  A predicate would have left that difference at the
 * call site, in machine-independent code, spelt as an #if.
 *
 * ⚠️ THIS ONE WAS NOT FOUND BY READING THE INCLUDES.  The other eight
 * announced themselves as <i386/...> at the top of device_master.c; this one
 * declared `ddb_kbd_break_enabled', `ddb_nmi_park' and
 * `lapic_send_nmi_all_excluding_self' as externs beside the code that used
 * them, where an enumeration of the file's includes cannot see them.  It
 * surfaced as three undefined symbols at link time, which is the check that
 * did work -- and the reason the header says eight anywhere is a mistake this
 * one corrected.
 */
extern int		device_md_debugger_break(void);

/*
 * ── An interrupt that is not a wire ──────────────────────────────────
 *
 * Claim a message-signalled interrupt: answer the address and the value a
 * device must be programmed to WRITE in order to raise it, and make
 * `handler' the thing that runs when it does.
 *
 * 🔑 Nothing is routed, because there is nothing to route.  A pin is a
 * property of the machine's wiring that the firmware describes and the
 * interrupt controller has to be told about; a message is an ordinary store
 * to an ordinary address, and what makes it an interrupt is only where that
 * address points.  Which is why this operation takes no device, no bus and no
 * line: it hands out an address and a value, and who writes them is the
 * caller's business.
 *
 * ⚠️ AND WHY IT IS THE KERNEL THAT PROGRAMS THE DEVICE.  The address is
 * ordinary as far as the device is concerned, so a driver that could write
 * its own MSI-X table could aim the device at any address in the machine --
 * the same hole #432 and #511 exist to close.  This operation exists so that
 * the caller above can be the kernel rather than the driver.
 *
 * 🔴 AND THE CALLER NEVER SEES THE ADDRESS.  It names a DEVICE and one of
 * that device's table entries; the machine finds the capability, allocates a
 * vector, decides the address and the value, and writes them into the
 * device's table itself.  An interface that answered an address instead would
 * be an interface whose caller could choose one -- and the caller above this
 * is an RPC a user-space driver reaches.
 *
 * `slot' comes back as an interrupt number in the caller's own numbering,
 * continuing the lines rather than starting a second space: from the
 * forwarding table's point of view a notification slot is a notification
 * slot, and whether it arrives on a pin or in a store is exactly what this
 * file exists to keep out of that table.  So device_intr_enable() and the
 * unregister below take it without knowing which kind it is.
 *
 * Which capability (#977): MSI-X first, when the device has a table.  A
 * device with no table and MSI's capability has one message, entry 0, and
 * nothing else; while a slot holds it, a second registration is refused
 * rather than pointed at another vector over the first.  Its message is in
 * its configuration space, and the machine writes it there as it writes a
 * table's entry.
 *
 * Answers KERN_SUCCESS with the slot; KERN_NOT_SUPPORTED when the device has
 * neither a table nor MSI's capability, or the machine has no
 * message-signalled interrupts at all, and for nothing else;
 * KERN_INVALID_ARGUMENT for an entry the device has not, or no handler or
 * slot to answer in; and KERN_FAILURE for every other refusal -- a plain
 * MSI a slot already holds, no vector left or none a device could be told,
 * no remapping entry.  The one answer meant "no" for all of them, and the
 * one user-space caller read every refusal as a board with no table: a
 * kernel that had spent its slots, or could not remap, passed the same
 * (#590).  ⚠️ i386 answers KERN_NOT_SUPPORTED always and means it: this
 * tree's i386 has no MSI at all, and a machine that cannot must say so
 * rather than accept a request it will not honour.
 */
extern kern_return_t	device_md_msi_register(unsigned int bus,
					       unsigned int dev,
					       unsigned int func,
					       unsigned int entry,
					       device_md_intr_t handler,
					       unsigned int *slot_out);

/*
 * Give a message-signalled slot back.
 *
 * 🔴 Unlike a line, this has to reach the DEVICE.  Masking a pin stops
 * delivery whatever the device does; here the address and the value are in
 * the device's own table, so the machine must put the mask back there -- and
 * it can, because it is the one that wrote them.  A device left armed at a
 * vector whose handler is gone raises an interrupt nobody claims.  For a
 * plain MSI, with no table and its one message, that is disabling it (#977).
 */
extern void		device_md_msi_unregister(unsigned int slot);

/*
 * ── What polices a device's DMA, if anything (#432) ──────────────────
 *
 * Whether this machine can confine a device to the memory it has been given.
 *
 * 🔴 A QUESTION AND NOT AN ASSUMPTION, because both answers are ordinary.  A
 * machine with no remapping hardware, or with translation left off, is a
 * machine on which a userspace driver reaches all of physical memory -- which
 * is what this tree did everywhere until now and still does on i386.  The
 * caller's job is to say so, not to pretend either way.
 */
extern int		device_md_dma_isolates(void);

/*
 * #1181: whether a request of either of two devices for the other's registers
 * comes to where it is policed.  Zero for two that a switch lets reach each
 * other by itself, or the device they are both functions of: a domain confines
 * what each does to memory, and says nothing of that.  And zero of a device
 * and itself when there may be such a one beside it.
 *
 * #1179: and zero for two whose requests carry one id, as behind a PCI bridge:
 * they have one domain, and each reaches in it what the other was granted.
 *
 * Non-zero where nothing isolates, i386 always: no device is kept from
 * anything there, and nothing says that it is.
 */
extern int		device_md_dma_apart(unsigned int a, unsigned int b);

/*
 * Make `size' bytes of physical memory at `pa' reachable by the device at
 * `bdf', and by nothing else new.  Answers DEVICE_MD_DMA_GRANTED when it is
 * done; DEVICE_MD_DMA_NOT_GRANTED when it is not, with nothing of it left
 * within the device's reach; and DEVICE_MD_DMA_STILL_MAPPED when it failed once
 * it had mapped and what it had mapped could not be taken back (#610).
 *
 * 🔴 #610: THE LAST IS A GRANT THAT STANDS, though it gave no address: the
 * device may reach the memory, and device_md_dma_revoke() of it tries again.
 * Who frees the memory must ask that, as of a grant that was made.
 *
 * 🔑 The device is named as a packed bus/device/function because that is the
 * name the HARDWARE knows it by: an IOMMU indexes its tables by the requester
 * id on the bus, not by any handle this kernel invented.  DEVICE_DMA_NO_BDF is
 * a caller with no device of its own and must not reach here -- there is
 * nothing to grant to.
 *
 * 🔴 AND `*dma_addr' IS NOT THE PHYSICAL ADDRESS when the machine confines
 * this device.  It is the address the DEVICE must be programmed with, which is
 * what the caller wanted all along -- and on a machine that polices nothing it
 * is the physical address, so one interface answers both and no caller has to
 * know which kind of machine it is on.
 *
 * ⚠️ The first grant for a device is what gives it a domain, so a failure here
 * can leave it in one missing part of what was asked for.
 * The caller must treat that as a failed allocation: a half-granted buffer is
 * one a device will fault on at an address its driver believes it owns.
 *
 * #417: `limit' is the highest address the device can use, the reach its
 * owner declared (device_dma_reach), and `*dma_addr' is at or below it -- the
 * engine places the address there, as Linux places one below a device's mask.
 *
 * i386 answers DEVICE_MD_DMA_NOT_GRANTED, zero, and device_md_dma_isolates()
 * answering zero is what says that is a property of the machine rather than a
 * failure.
 */
#define	DEVICE_MD_DMA_GRANTED		1
extern int		device_md_dma_grant(unsigned int bdf,
					    unsigned long pa,
					    unsigned long size,
					    int read, int write,
					    unsigned long limit,
					    unsigned long *dma_addr);

/*
 * The same for `n' frames that are not physically contiguous: they are made
 * reachable at CONSECUTIVE addresses starting from the one answered -- unless
 * the device's domain is an identity one, where each frame is reachable at its
 * own address and *identity is set (#599).  A caller computes page i as the
 * answer + i * PAGE_SIZE only when *identity is zero, and as pa[i] otherwise.
 *
 * 🔑 One call and one window.  A scatter-gather buffer is scattered in
 * physical memory and there is no reason for it to be scattered in the
 * device's -- so a driver receives one address and a length, and the
 * scattering stays a fact about the machine.  Answers as device_md_dma_grant()
 * does.
 */
extern int		device_md_dma_grant_pages(unsigned int bdf,
						  const unsigned long *pa,
						  unsigned int n,
						  int read, int write,
						  unsigned long limit,
						  unsigned long *dma_addr,
						  int *identity);

/*
 * #417: whether an address given to this device is translated -- an IOVA the
 * engine places -- rather than the frame's own.  Zero where nothing isolates,
 * i386 always, and for a device that asked for physical addresses.  Where it
 * is zero, memory placed for the device must itself lie within its reach.
 */
extern int		device_md_dma_translates(unsigned int bdf);

/*
 * Take a granted range back.  Answers DEVICE_MD_DMA_REVOKED when the device can
 * no longer reach it, DEVICE_MD_DMA_NOT_GRANTED when it was given no such range
 * -- i386 always, and wherever nothing isolates -- and DEVICE_MD_DMA_STILL_MAPPED
 * when it was and could not be taken back.
 *
 * 🔴 #610: STILL MAPPED MEANS THE PAGES ARE NOT FREED.  The device may go on
 * reaching them, so they go back to nobody; the grant stays recorded, and a
 * later revoke tries again.  The answer was "non-zero when the device can no
 * longer reach it", and zero said "not granted" and "still mapped" alike: every
 * caller freed the pages after it whatever it said.
 *
 * ⚠️ The device stays in its domain.  A device whose last buffer is freed is a
 * device between transfers, and putting it back on pass-through would make
 * every free a window in which it reaches everything again.
 */
#define	DEVICE_MD_DMA_REVOKED		1
#define	DEVICE_MD_DMA_NOT_GRANTED	0
#define	DEVICE_MD_DMA_STILL_MAPPED	(-1)
extern int		device_md_dma_revoke(unsigned int bdf,
					     unsigned long pa,
					     unsigned long size);

/*
 * #610: whether some device's grant of [pa, pa + size) still stands -- what
 * device_md_dma_revoke() would find to take back.  Non-zero when one does;
 * zero i386 always, and wherever nothing isolates.  A development kernel asks
 * it of memory it is about to free (dma_memory_give_back()).
 */
extern int		device_md_dma_still_granted(unsigned long pa,
						    unsigned long size);

/*
 * What the machine knows of this device's refused DMA requests (#599): how
 * many since boot and the last address refused, how many times refusals may
 * have gone uncounted, and how many of the count this call itself had to read
 * out of the engines.  All zero on a machine that refuses nothing because it
 * polices nothing.
 *
 * Answers 0 when `bdf' is not a device (above 0xFFFF), and nothing is
 * filled in; the caller refuses the question.  It used to answer "no
 * refusals" to it.
 */
struct device_md_faults {
	unsigned	count;		/* since boot, modulo 2^32 */
	unsigned long	last;		/* the last refused address, or 0 */
	unsigned	lost;		/* times refusals may have gone uncounted */
	unsigned	undrained;	/* read out of the engines by this call */
};
extern int		device_md_dma_faults(unsigned int bdf,
					     struct device_md_faults *a);

/*
 * Whether this device is in a domain right now, with what it was granted.
 *
 * 🔑 Not the same question as device_md_dma_isolates(), and the difference is
 * the one that matters: that one says the MACHINE could confine a device, this
 * one says THIS device has a domain -- its driver's, and not one that another
 * driver has for a device sharing its id (#1179).
 */
extern int		device_md_dma_confined(unsigned int bdf);

/*
 * #610: a device that is claimed is closed: it reaches nothing, but what
 * firmware reserves for it, until it is granted something.  It passed through
 * until its first grant, so a driver that asked for no buffer had a device that
 * reached all of memory.
 *
 * DEVICE_MD_DMA_LEFT_OPEN where nothing here can confine it -- no engine, none
 * asked to translate, none that covers it or can tell it from another -- and it
 * reaches whatever address it is given.  DEVICE_MD_DMA_CLOSE_FAILED where it
 * should be closed and is not for certain: it is to be given to nobody.
 *
 * device_md_dma_reach() is what it reaches now, <device/device_types.h>'s
 * DEVICE_DMA_UNCONFINED, DEVICE_DMA_IN_DOMAIN or DEVICE_DMA_CLOSED.
 *
 * #1179: a device that shares its id is closed with all that share it, and what
 * it reaches is what any of them does.
 */
#define DEVICE_MD_DMA_CLOSE_FAILED	0
#define DEVICE_MD_DMA_CLOSED		1
#define DEVICE_MD_DMA_LEFT_OPEN		2
extern int		device_md_dma_close(unsigned int bdf);
extern unsigned int	device_md_dma_reach(unsigned int bdf);

/*
 * Confine this device, but map its grants where the memory really is.
 *
 * ⚠️ Before its first grant only.  A domain that already holds translated
 * buffers cannot become an identity one without moving them, and moving them
 * means changing the addresses a device is reading through while it reads.
 */
extern int		device_md_dma_identity(unsigned int bdf);

/* #1216: whether that was asked for it, and stands. */
extern int		device_md_dma_is_identity(unsigned int bdf);

/*
 * Take this device out of its domain and leave it reaching nothing.
 *
 * 🔴 NOTHING, and not what it started with.  The caller is a revocation, and a
 * revocation that put the device back on pass-through would have widened its
 * reach rather than withdrawn it.
 *
 * #1179: but what others that share its id are granted, while one of them has a
 * driver: what this device was granted goes, and the domain stays.
 */
extern int		device_md_dma_release(unsigned int bdf);

#endif	/* _DEVICE_DEVICE_MACHDEP_H_ */
