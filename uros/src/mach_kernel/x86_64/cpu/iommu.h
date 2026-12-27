/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	iommu.h — what this machine has to police DMA with (#432, stage 1).
 *
 *	🔴 WITHOUT ONE OF THESE, "THE DRIVER RUNS IN USERSPACE" IS A ROBUSTNESS
 *	PROPERTY AND NOT A SECURITY ONE.
 *
 *	A userspace driver programs DMA by writing a physical address into a
 *	device register, and the device then writes wherever it was told.  No
 *	page table stands in the way, because the write is the device's and not
 *	the driver's; no capability stands in the way, because the capability
 *	system does not see it happen.  Today `device_dma_alloc' hands a driver
 *	the physical address of its buffer and the driver programs it, which
 *	means every isolation property we claim for the driver model is at
 *	present enforced by the driver being well behaved.
 *
 *	This file is the first of the three stages #432 describes, and it
 *	changes nothing: it finds the remapping hardware, reads what it can do,
 *	and says so.  The value of doing that on its own is that afterwards the
 *	sentence above is a MEASUREMENT rather than an assumption -- a boot can
 *	state whether this machine could enforce the claim, which is not a
 *	question the kernel could previously answer at all.
 *
 *	── Why the description here is not Intel's ───────────────────────────
 *
 *	Two vendors, two tables, one job.  Intel describes its units in a DMAR
 *	and AMD in an IVRS, and the two disagree about nearly every detail of
 *	encoding while agreeing about the shape of the answer: some number of
 *	remapping engines, each with registers somewhere, each covering some set
 *	of devices, plus regions of memory that certain devices must keep
 *	reaching or the machine breaks.
 *
 *	So the readers fill in this description and everything above them reads
 *	only this.  ⚠️ That the shape is right is a claim to be checked and not
 *	a hope, and the only thing that checks it is a second reader written
 *	against it -- which is why #432 asks for the second vendor to be a
 *	backend rather than a rewrite, and why the description below was
 *	designed against BOTH tables before either was read.
 *
 *	The two places they genuinely differ, and which this description had to
 *	absorb rather than flatten:
 *
 *	  - AMD names devices in RANGES and Intel one at a time, so a scope
 *	    carries a last bus/device/function as well as a first.  For Intel
 *	    they are equal, and a reader that forgets the range case gets one
 *	    device out of a hundred right.
 *
 *	  - Intel's capabilities are in the unit's own registers and AMD's are
 *	    partly in the table and partly in the registers.  Both are read from
 *	    the REGISTERS here, because a table is what the firmware says and a
 *	    register is what the silicon says, and stage 1 exists to find out
 *	    whether those two agree.
 */

#ifndef	_X86_64_CPU_IOMMU_H_
#define	_X86_64_CPU_IOMMU_H_

#include <stdint.h>

/*
 * Which of the two this machine turned out to have.
 *
 * ⚠️ IOMMU_NONE is an ANSWER.  A machine with no remapping hardware is not a
 * machine this kernel refuses to run on -- it is a machine on which stage 3
 * must decline to promise isolation, which is a decision that needs the
 * question asked out loud.
 */
enum iommu_vendor {
	IOMMU_NONE = 0,
	IOMMU_INTEL,			/* VT-d, described by a DMAR */
	IOMMU_AMD			/* AMD-Vi, described by an IVRS */
};

/*
 * What one entry in a unit's scope, or in a reserved region's scope, names.
 *
 * The last three are not PCI functions and cannot be programmed like one; they
 * are here because both vendors put them in the same lists, and dropping them
 * would leave a scope that is shorter than the table said without saying why.
 */
#define	IOMMU_SCOPE_ENDPOINT	1	/* a PCI function                    */
#define	IOMMU_SCOPE_BRIDGE	2	/* a bridge, and everything under it */
#define	IOMMU_SCOPE_IOAPIC	3
#define	IOMMU_SCOPE_HPET	4
#define	IOMMU_SCOPE_NAMESPACE	5	/* named in AML, not by a BDF        */

struct iommu_scope {
	uint8_t		kind;
	uint8_t		enumeration_id;	/* the I/O APIC's id, or the HPET's
					   number; meaningless otherwise     */
	uint16_t	segment;
	uint8_t		bus;
	uint8_t		dev;
	uint8_t		func;

	/*
	 * The end of the range, inclusive.  Equal to the three above unless the
	 * table named a range, which only AMD's does.
	 */
	uint8_t		last_bus;
	uint8_t		last_dev;
	uint8_t		last_func;

	/*
	 * How many hops the table took to reach it, and whether the numbers
	 * above are its own.
	 *
	 * 🔴 WHERE `located' IS CLEAR THEY ARE NOT.  Intel names a device
	 * behind bridges by a starting bus and a path of device/function
	 * pairs, and the bus it is on is the secondary bus of the last bridge
	 * of the path (Rev 5.20 §8.3.1).  Stage 1 recorded the first bridge
	 * and the depth, and nothing followed the path; #610 follows it, in
	 * the PCI tree (<cpu/pci_tree.h>).  Clear means that a bridge of the
	 * path is not there, or was never numbered: what is recorded is then
	 * the first of the path, and the device is behind none that answers.
	 */
	uint8_t		depth;
	uint8_t		located;

	/*
	 * #610: the buses behind it, first to last, where the table names a
	 * bridge and all that is downstream of it (IOMMU_SCOPE_BRIDGE) and the
	 * tree knows the bridge.  Zero otherwise: no bus behind a bridge is
	 * bus 0.
	 */
	uint8_t		below_first;
	uint8_t		below_last;

	/*
	 * #610: AMD's alias entries, 42h and 43h (Rev 3.11 Table 107): the
	 * device, or every device of the range, sends as `alias' and not as
	 * itself, so that DeviceID's table entry is the one its requests use.
	 */
	uint8_t		aliased;
	uint16_t	alias;

	/*
	 * #684: AMD's DTE setting byte for it (Rev 3.11 Table 106), from the
	 * entry that named it: which of INIT, ExtInt, NMI, LINT0 and LINT1 the
	 * device may assert (bits 0, 1, 2, 6, 7), its SysMgt (5:4) and
	 * ATCPermit (3).  Zero for VT-d's, whose table has no such byte.
	 */
	uint8_t		setting;
};

/*
 * What remapping INTERRUPTS needs from an engine, beyond whether it can (#598).
 *
 * Each of these decides something before the first entry is written: an
 * engine that cannot be made to forget an entry is one whose entries can never
 * change, and one that blocks every message until remapping is on is one whose
 * boot order is part of its correctness.
 */
struct iommu_interrupt_caps {
	/*
	 * The engine can be made to forget a cached entry.  🔴 Not implied by
	 * remapping on Intel: "Register-based invalidation cannot invalidate
	 * the interrupt entry cache" (Rev 5.20 §6.5.1), so it is the queue or
	 * nothing.  AMD does it with a command its command buffer always takes.
	 */
	int	can_forget;

	int	x2apic;			/* destinations wider than 8 bits    */
	int	required;		/* every message blocked while off   */
	int	x2apic_required;	/* every message blocked unless wide */
};

/*
 * One remapping engine.
 *
 * The first half is what the firmware's table said.  The second half is what
 * the engine's own registers answered, and `answered' says whether they were
 * readable at all -- a base address that names nothing reads as all-ones,
 * which is exactly what a misparsed table produces and is the only cheap way
 * to tell a correct walk from a plausible one.
 */
struct iommu_unit {
	uint16_t	segment;
	uint64_t	register_base;
	uint64_t	register_size;

	/*
	 * This unit is responsible for everything in its segment that no other
	 * unit claims.  Intel spells it INCLUDE_PCI_ALL, AMD spells it a device
	 * entry meaning `all'; there is at most one such unit per segment, and
	 * a machine with none has devices no engine polices.
	 */
	int		covers_rest;

	unsigned	scope_first;	/* index into the flat scope array */
	unsigned	scope_count;

	/*
	 * Where its registers were mapped, uncached, or zero if they were not.
	 *
	 * Kept because stage 2 writes them and stage 3 reads faults out of
	 * them continuously -- mapping afresh each time would rebuild a
	 * mapping that never changes, and the device region is a bump
	 * allocator that never gives anything back.
	 */
	uint64_t	register_va;

	/* ---- answered by the hardware ---- */
	int		answered;
	uint32_t	version;

	/*
	 * The widest address the engine will translate, in bits.  This is the
	 * ceiling on any IOVA stage 2 or 3 hands out, and it is not the CPU's
	 * -- an engine narrower than physical memory is a real configuration
	 * and the reason a buffer can be unreachable to a device that the
	 * processor can address perfectly well.
	 */
	unsigned	address_bits;

	/*
	 * Which page-table depths the engine will walk, as a bitmask of level
	 * counts: bit 3 means a three-level table, bit 4 a four-level one.
	 *
	 * 🔑 This is what decides the page-table format stage 3 has to build.
	 * It is reported now, three stages early, because building the wrong
	 * depth is not a bug that shows up as a wrong answer -- the engine
	 * simply refuses the root pointer, and there is nothing to read.
	 */
	uint32_t	page_levels;

	int		interrupt_remapping;
	struct iommu_interrupt_caps interrupt;	/* the rest of that answer */
	int		coherent_walk;	/* the engine's page walks snoop caches */

	/*
	 * The vendor's own capability words, kept raw.
	 *
	 * ⚠️ Deliberately not decoded past the fields above.  These are
	 * the evidence for that decode, and a reported number that came out of
	 * the same arithmetic as the decode would agree with it whether or not
	 * either was right.
	 */
	uint64_t	vendor_caps[2];
};

/*
 * Memory a device must go on reaching, whatever domain it is put in.
 *
 * ⚠️ These are the reason stage 2 is not simply "map everything for
 * everybody, then stop".  Firmware leaves devices running across the handover
 * -- a USB controller emulating a PS/2 keyboard, a graphics device scanning
 * out of a framebuffer it was given before we existed -- and the region it
 * reads is not in any list this kernel keeps.  Un-mapping it does not produce
 * an error: it produces a machine whose keyboard stops, and a fault log
 * entry, if we have got as far as a fault log.
 *
 * Intel calls them RMRRs and AMD calls them IVMDs.  🔴 AND THEY DO NOT MEAN
 * THE SAME THING (#610).  An RMRR is always memory its devices read and write.
 * An IVMD says which of the two they may do, and one that says neither says the
 * opposite: "the memory range is not to be mapped into the peripheral device
 * address space" (Rev 3.11 §5.2.2.2).  And an IVMD of type 20h names no device
 * because it is for every one, where a region with no scope read as for none.
 * Both were recorded as a base and a limit.
 *
 * What is done with them (#610): one its devices must reach is mapped one to
 * one into the domain a device is given, before the device is moved there, and
 * stays when its driver has gone (iommu_domain_release()); the addresses of its
 * buffers go round it; and no memory a device may never reach is granted to it.
 * A device whose regions a domain cannot hold is given none
 * (iommu_reserved_refusal()).
 */
struct iommu_reserved {
	uint16_t	segment;
	uint8_t		access;		/* IOMMU_RESERVED_*; zero is never */
	uint8_t		every;		/* for every device, and no scope */
	uint8_t		in_ram;		/* it touches memory handed out */
	uint64_t	base;
	uint64_t	limit;		/* inclusive, as Intel's table gives it */
	unsigned	scope_first;
	unsigned	scope_count;
};

#define	IOMMU_RESERVED_READ	0x1u
#define	IOMMU_RESERVED_WRITE	0x2u

/*
 * Find the remapping hardware and read what it can do.  Answers the vendor,
 * or IOMMU_NONE.
 *
 * Reads tables and registers, maps the units' register pages, and changes
 * nothing about how any device reaches memory.  Safe to call once; calling it
 * twice would map the registers a second time, so it does not repeat itself
 * and answers what it found the first time.
 *
 * ⚠️ Must be called after acpi_find_cpus(), which is what remembers the root
 * table, and after the pmap is up, because reading a unit's registers means
 * mapping them uncached.
 */
enum iommu_vendor iommu_discover(void);

enum iommu_vendor iommu_vendor(void);

/*
 * The OTHER vendor's table was present too.
 *
 * 🔴 Which vendor a machine has is decided at RUN TIME and by the firmware,
 * not at build time and not by the processor: both readers are always
 * compiled, each asks ACPI for its own table by name, and the one that finds
 * it claims the machine.  ⚠️ The CPU's vendor says nothing about it -- a VT-d
 * engine on an AMD processor is an ordinary thing to emulate and this kernel
 * reads it correctly, which is measured and not assumed.
 *
 * The first reader to succeed ends the search, on the assumption that a
 * machine has one or the other.  This is that assumption looked at: conforming
 * firmware writes one, so a machine with both is describing itself twice and
 * the kernel is believing half of it.  Answering yes does not change which
 * vendor was read -- it says the choice was made where there was something to
 * choose.
 */
int iommu_both_tables(void);

/*
 * ── What the TABLE said about the machine, not what an engine answered ──
 *
 * Kept apart from the per-unit fields deliberately.  These are the firmware's
 * description of the platform, and the per-unit ones are the silicon's
 * description of itself; when they disagree the disagreement is the finding,
 * and a description that had merged them could not have one.
 */

/*
 * How wide an address can travel to a device on this machine.  Zero when no
 * table said.
 *
 * ⚠️ NOT the same number as any unit's address_bits, and the difference is not
 * academic: this is how far a DMA can reach, that is how far an engine can
 * TRANSLATE.  An engine narrower than the platform is a device that can be
 * given an address it will reach and the engine cannot police.
 */
unsigned iommu_platform_address_bits(void);

/*
 * Whether the firmware says the platform can remap interrupts: 1 yes, 0 no,
 * and **-1 when the table does not say**.
 *
 * ⚠️ THREE ANSWERS, because two would make one of them a lie.  Intel's DMAR
 * carries a platform flag for this and AMD's IVRS carries nothing -- so
 * reporting "no" on an AMD machine would be the description asserting
 * something no firmware said, and the cross-check against the engines would
 * fire on every AMD boot for a disagreement that does not exist.
 *
 * A claim about the board, which an engine's own registers may not honour --
 * #457's MSI-X table is policed only where both agree, so both are recorded.
 */
int iommu_platform_interrupt_remapping(void);

/*
 * The firmware asks that x2APIC mode not be used.
 *
 * Recorded because ignoring it on a machine whose interrupt remapping cannot
 * express wide APIC ids gives interrupts that are accepted and delivered
 * nowhere -- a failure with nothing to read, which is the kind this kernel
 * pays most for.
 *
 * ⚠️ Only Intel's table can say this.  AMD's states which wide-id modes are
 * SUPPORTED rather than objecting to them, so there is nothing to translate
 * and the answer on an AMD machine is no -- meaning "nobody objected", not
 * "the firmware approves".
 */
int iommu_x2apic_discouraged(void);

/*
 * #683: whether the firmware asks system software not to enable DMA remapping
 * -- the DMAR's DMA_REMAP_OPT_OUT, bit 3 of its flags (VT-d 5.20 §8.1).  It is
 * honoured, and translation left off.  0 on AMD, whose IVRS has no such
 * request.
 */
int iommu_dma_remapping_discouraged(void);

/*
 * #683: why translation is declined, as a phrase the boot says, or 0 -- that
 * opt-out, an Intel engine of a PCI segment other than 0, which the one root
 * table this kernel builds, from segment 0, does not describe, or Intel engines
 * whose largest address widths differ, which that one table cannot give each
 * its own pass-through width (#1173 would give each engine a table).
 */
const char *iommu_translation_declined(void);

unsigned iommu_unit_count(void);
const struct iommu_unit *iommu_unit(unsigned index);

/*
 * #682: the drains this kernel's IOTLB invalidations ask of a unit's engine
 * (iommu_vtd_drains()): IOMMU_VTD_DRAIN_READS where it offers to drain reads,
 * IOMMU_VTD_DRAIN_WRITES where it offers to drain writes, on an Intel engine
 * of major version below 2.  0 for one of version 2 or later, which drains
 * without being asked, for one of version 1 that offers neither, and on AMD.
 */
#define	IOMMU_VTD_DRAIN_READS	0x1u
#define	IOMMU_VTD_DRAIN_WRITES	0x2u
unsigned iommu_unit_drains(unsigned index);

unsigned iommu_reserved_count(void);

/*
 * #610: why no device that must reach region `index' is given a domain, or zero
 * when one can be: the region is no range, or it touches the interrupt range,
 * which nothing may be mapped onto, or memory this system hands out, though
 * firmware must report it as reserved (VT-d Rev 5.20 §8.4), or it is past what
 * every engine translates, or larger than what a domain maps page by page, or
 * another says that some of it is never to be mapped.
 */
const char *iommu_reserved_refusal(unsigned index);
const struct iommu_reserved *iommu_reserved(unsigned index);

const struct iommu_scope *iommu_scope(unsigned index);

/*
 * The table said there were more than this kernel has room to record.
 *
 * 🔴 STAGE 3 MUST REFUSE TO PROMISE ISOLATION WHEN THIS IS SET, and that is
 * the whole reason it exists rather than a panic here.  A unit that was not
 * recorded is an engine nobody programs, which is a set of devices nobody
 * polices -- but discovering that while merely LOOKING at a machine is no
 * reason to stop the machine, and truncating the list without a word would
 * turn a describable limit into an invisible one.
 */
int iommu_truncated(void);

/*
 * The walk consumed the table exactly.
 *
 * 🔑 THE CHEAPEST THING IN THIS FILE, AND THE ONE THAT CHECKS THE MOST.  Both
 * tables are a header followed by variable-length structures, each declaring
 * its own length, and the table's header declares the total.  Those are two
 * independent statements about where the structures end, written by the
 * firmware and by this reader, and they agree only if every structure boundary
 * was understood -- a wrong struct size, a missed variant, a field read at the
 * wrong offset, all land the cursor somewhere other than the end.
 *
 * Which is worth having because the alternative check is "the numbers looked
 * plausible", and a misparsed table produces plausible numbers by
 * construction: they are real bytes from a real table, read one field over.
 *
 * ⚠️ A false answer is not a reason to disbelieve every field -- it is a reason
 * to disbelieve the ones after the first structure this reader did not
 * understand, which is a set nobody can name.  Treat it as fatal to the
 * description rather than to the machine.
 *
 * 🔴 AND A TRUE ONE IS EVIDENCE, NOT PROOF.  pavillion's IVRS ends a block
 * with four entries of 31 bytes, which the AMD reader stepped 32, 16, 4 and 8
 * at a time through the bytes of their UIDs -- and came out on the block's end
 * all the same, 124 bytes either way, having named a device no table named
 * (#681).  The two statements can agree by coincidence when the misread
 * structures are the last ones, so how each one is stepped is checked on its
 * own, by iommu_ivrs_check(), and a structure this reader cannot step stops the
 * walk instead of being guessed past.
 */
int iommu_walk_exact(void);

/*
 * Run each vendor's capability decode against values whose right answers were
 * established somewhere other than this kernel.  Answers non-zero when all of
 * them agree; `ran' and `wrong' may be zero if the counts are not wanted.
 *
 * 🔑 IT NEEDS NO IOMMU, AND THAT IS THE POINT.  The decode is the part most
 * likely to be quietly wrong -- it turns a vendor's bits into numbers that
 * look reasonable whatever they mean -- and it is also the part that a machine
 * without remapping hardware could otherwise say nothing about.  Pure
 * arithmetic over captured words runs on every board.
 *
 * ⚠️ It has already earned this: it caught a decode that read all five bits of
 * Intel's SAGAW when only three of them exist, on the same day it was written,
 * against a case no hardware we can run would ever have produced.
 */
int iommu_decode_check(unsigned *ran, unsigned *wrong, const char **which);

/*
 * The IVRS's device entries walked out of literal blocks, against the devices
 * AMD IOMMU Rev 3.11 says they name (#681).  Runs on every board, like the
 * decode check; `which', if not zero, names the first block walked wrong.
 */
int iommu_ivrs_check(unsigned *ran, unsigned *wrong, const char **which);

/*
 * #683: and the DMAR's remapping structures, walked out of literal blocks: a
 * DRHD or RMRR short of its fixed part makes the walk inexact, Size is read
 * from its four bits, each engine keeps its PCI segment (VT-d 5.20 §8.3), and a
 * scope's path is followed to its device (#610, §8.3.1).  Every board; `which',
 * if not zero, names the first block walked wrong.
 */
int iommu_dmar_check(unsigned *ran, unsigned *wrong, const char **which);

/*
 * #610: IVMD blocks read out of literal bytes -- a region's segment, its
 * devices, one, a range or every one, and what they may do there, never among
 * it.  Every board.
 */
int iommu_ivmd_check(unsigned *ran, unsigned *wrong);

/*
 * #683: and an engine's register window, reckoned for literal engines --
 * omen's two, QEMU's, and engines whose IOTLB registers or last fault record
 * lie past their DRHD's Size, which no engine booted so far has.  Every board;
 * `which', if not zero, names the first engine reckoned wrong.
 */
int iommu_vtd_window_check(unsigned *ran, unsigned *wrong, const char **which);

/*
 * #683: and whether sets of literal engines' largest address widths differ,
 * which declines translation -- every machine booted so far has had engines of
 * one width.  Every board; `which', if not zero, names the first set judged
 * wrong.
 */
int iommu_vtd_widths_check(unsigned *ran, unsigned *wrong, const char **which);

/*
 * #683: and protected memory a predecessor left on, turned off on a fabricated
 * engine -- QEMU's has no PMEN, and omen's firmware leaves it off.  Every
 * board.
 */
int iommu_vtd_pmen_check(unsigned *ran, unsigned *wrong);

/*
 * #681: whether an AMD engine's registers answered -- not all ones, which is
 * what space nobody decodes reads -- the test confirm_engine() makes before it
 * records an engine; and whether its capability's Enable bit was set, which is
 * said rather than asked, QEMU's engine leaving it clear.  Pure, the first,
 * and checked by iommu_amd_answer_check() on every board.
 */
int iommu_amd_registers_answer(uint64_t control, uint64_t features);
int iommu_amd_cap_enabled(unsigned unit);

/* #684: whether an AMD engine's IVHD said HATDis: it remaps, translates nothing. */
int iommu_amd_hat_disabled(unsigned unit);
int iommu_amd_answer_check(unsigned *ran, unsigned *wrong);

/*
 * An AMD command ring the engine stopped, restarted as Rev 3.11 §2.4 says, on
 * a fabricated engine -- QEMU's never stops (#611).  Runs on every board.
 */
int iommu_amd_command_check(unsigned *ran, unsigned *wrong);

/*
 * #611: a slot of an AMD unit's command ring, its first quadword -- the opcode
 * in 63:60 -- or zero where there is no ring.  The boot reads slot 0 after
 * the enable, the command it sent.
 */
uint64_t iommu_amd_ring_slot(unsigned unit, unsigned slot);

/*
 * Which engine is responsible for one device, or -1 if none is.
 *
 * 🔴 -1 IS THE ANSWER THAT MATTERS.  A device no engine covers is a device
 * nobody polices, and stage 3 must refuse to promise isolation for it rather
 * than translate for the others and stay quiet about this one.  The question
 * has to be askable before that stage can be honest, which is why it is here
 * and not there.
 *
 * ⚠️ It is a real state and not a malformed table.  QEMU's IVRS under KVM
 * names seven devices, no catch-all, and does not mention the I/O APIC at all
 * -- while the same QEMU under TCG does.  So "covered by nobody" is something
 * a firmware really writes, and something this had better be able to say.
 *
 * A bridge scope covers the bridge and everything BEHIND it, and a scope with a
 * longer path covers the device at its end, both read in the PCI tree (#610,
 * iommu_scope.located).  Where the tree does not follow the path the scope
 * covers nothing: that errs toward saying "unpoliced" about something that may
 * be policed, and the other direction would be the dangerous one.
 *
 * #610: and only a PCI function's or a bridge's scope covers anything.  An I/O
 * APIC's, an HPET's or a namespace's was taken as covering the function at its
 * numbers.  An uncovered device is now refused a domain: no grant, no identity
 * request, and iommu_domain_confined() says no of it.
 */
int iommu_unit_for(uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func);

/*
 * #610: whether a function's requests carry an id that is not its own alone,
 * and in *as the id they carry: what is behind a conventional PCI bridge sends
 * as the bridge, what is behind a PCI Express to PCI one may send as the first
 * function of the bus behind it (<cpu/pci_tree.h>), and the IVRS names others
 * (iommu_scope.aliased).
 *
 * 🔴 AN ENGINE FINDS A DOMAIN BY THE ID A REQUEST CARRIES.  Under the function's
 * own numbers alone its DMA would go on passing through, to the physical
 * address its IOVA happened to be, with iommu_domain_confined() saying yes of
 * it.  So all that share an id are one device to the calls below (#1179,
 * <cpu/iommu_group.h>): one domain, that every id of them is given, and one
 * remapped message's sender.  And where what shares it is not all known, a
 * function is given no domain and no message, as an uncovered one is.
 */
int iommu_shares_id(uint16_t bdf, uint16_t *as);

/*
 * ── Stage 2a: the tables, built and read back, hardware untouched ────
 *
 * What was built.  All zero when nothing was, which is the state on a machine
 * with no remapping hardware and on one where the frames could not be found.
 */
struct iommu_tables {
	uint64_t	root;		/* device table (AMD) or root table   */
	uint64_t	root_bytes;
	uint64_t	command;	/* AMD's command rings, a frame per
					   unit (#611), else zero             */
	uint64_t	event;		/* AMD's event log, else zero         */
	unsigned	devices;	/* device entries actually written    */
	unsigned	contexts;	/* Intel's per-bus tables, else zero  */
	unsigned	frames;		/* what it cost, in 4K frames         */
	int		verified;	/* every entry read back as written   */
};

/*
 * Build the translation tables with every device passing through, and read
 * them back.  Answers non-zero when they are built and verified.
 *
 * 🔴 NOT ONE REGISTER IS WRITTEN.  A machine that booted before this boots
 * after it, unchanged, which is why it lands separately from the step that
 * enables translation -- that step is the first in #432 that can stop a
 * machine, and it should not arrive in the same commit as the arithmetic it
 * depends on.
 *
 * ⚠️ Reading back is not a formality.  These structures are written once and
 * read only by hardware, so a wrong entry produces no wrong answer: it
 * produces a device that is not policed, or one that faults on everything,
 * and neither says which entry was wrong.  The read-back is the last moment
 * anything can be checked cheaply.
 */
int iommu_build_passthrough(void);

const struct iommu_tables *iommu_tables(void);

/*
 * ── #598: the interrupt tables, built and read back, hardware untouched ──
 *
 * Stage 2a's shape for interrupts: allocated, every entry written refusing
 * and read back, and not one register or device table entry touched -- so a
 * machine that booted before boots after.  Pointing the engines at them is
 * the step after, and the first that can stop an interrupt.
 *
 * On Intel, ONE table that every engine remapping interrupts will share: Rev
 * 5.20 §5.1.3 lets units share one, and then the indices are a single space
 * divided once for the machine.  The price is that changing an entry means
 * telling every engine to forget it, each through its own queue.
 *
 * On AMD a table belongs to a device (Rev 3.11 §2.2.2.1): one for each
 * DeviceID the IVRS names in a special entry -- I/O APIC, HPET, two of which
 * may share one -- and one closed table
 * for every other device, so that a device nobody gave an interrupt is refused
 * and logged rather than passed unmapped.  ⚠️ An IVRS that names no I/O APIC
 * is a real one -- QEMU's under KVM -- and leaves its pins with no table.
 *
 * All zero when nothing was built.  `engines' zero says why: no engine remaps
 * interrupts, which is a machine and not a failure.
 */
struct iommu_interrupt_tables {
	unsigned	engines;	/* engines that remap interrupts      */
	unsigned	tables;		/* built                              */
	unsigned	entries;	/* read back as written: not present  */
	unsigned	wrong;		/* read back as anything else         */
	unsigned	frames;		/* what they cost, in 4K frames       */
	uint64_t	intel_table;	/* the one every intel engine shares  */
	uint64_t	intel_irta;	/* ... and the word IRTA_REG will get */
	unsigned	named;		/* AMD: for the sources the IVRS names */
	unsigned	ioapics;	/* ... which are I/O APICs            */
	unsigned	hpets;		/* ... and HPETs, once per DeviceID   */
	int		x2apic;		/* #659: entries for 32-bit apic ids  */
};

/*
 * Build them, once.  Answers non-zero when every table was built and every
 * entry read back as written.
 *
 * #659: for x2APIC ids when the local APIC is planned for them
 * (lapic_x2apic_planned()) and every engine can take them -- Intel's EIM, AMD's
 * XTSup and GASup.  Then Intel's IRTA carries EIME and every entry a 32-bit
 * destination (Rev 5.20 §9.9), and with EIME set a message in the old format is
 * refused (§5.1.4).
 */
int iommu_build_interrupt_tables(void);

const struct iommu_interrupt_tables *iommu_interrupt_tables(void);

/*
 * #659: whether the entries were built for x2APIC ids; zero before they are
 * built, and where nothing was.  Remapping on is iommu_interrupts_remapped().
 */
int iommu_remaps_x2apic(void);

/*
 * #659: whether an interrupt routed now can name processor `apic_id': any id
 * once interrupts are remapped through entries for 32-bit ids, and otherwise
 * one up to LAPIC_XAPIC_ID_MAX -- the old format's words and an eight-bit
 * entry's destination, where 255 is the broadcast.  The one answer for
 * irq_target(), an MSI slot's claim, the reach test and the HPET's probe.
 */
int iommu_names_apic_id(uint32_t apic_id);

/*
 * #659: whether they could be -- every engine able to carry an x2APIC id, a
 * 16-byte store for the entries, and on Intel a DMAR that says the platform
 * can remap.  For lapic_plan_mode(), which on bare metal plans x2APIC mode only
 * where remapping could carry it, before any table is built.
 */
int iommu_can_remap_x2apic(void);

/*
 * ── #598: what a source writes, through remapping or around it ───────
 *
 * The question every source asks before it is programmed: an I/O APIC pin in
 * ioapic_route(), a device's MSI-X entry in device_md_msi_register().  While
 * nothing is remapped -- a boot told not to (iommu=), and every machine whose
 * engines cannot -- the answer is no, the source writes today's words, and
 * nothing here writes anything.
 *
 * 🔴 ONCE IT IS YES, A SOURCE THAT DOES NOT COME THROUGH HERE IS DEAD.  A
 * message in compatibility format is refused (Intel with CFI clear, fault
 * 25h), so every pin and every slot must name an entry this kernel wrote.
 */
int iommu_interrupts_remapped(void);

/*
 * Write the entry a pin or an MSI slot delivers through, and answer the words
 * the source must hold to select it: the two halves ioapic_route() writes,
 * or the address and data an MSI-X table entry is given.  🔴 The words come
 * IN holding the compatibility-format ones and go out holding the ones to
 * write -- on Intel the remappable format, on AMD the very same words, since
 * there the vector is the index and only the entry is written.  A caller
 * that passed fresh variables would hand a device garbage on AMD, and did.  The fields are the
 * ones the source would have written in compatibility format -- vector,
 * destination APIC id, trigger and polarity -- and the entry is made to stick
 * before this returns: one 16-byte store, flushed for an engine whose reads
 * do not snoop, and forgotten by every engine that remaps.
 *
 * On Intel the entry also names who may use it (#598 point 2): the I/O APIC's
 * source-id from the DMAR for a pin, the function's bus/device/function for
 * a slot -- or what is put in its place by a bridge above it, and then anything
 * behind that bridge may use it (#1179).  Answers zero, having written no
 * source's words, when the source
 * has no entry -- a pin past the map, an id wider than the entries carry
 * (eight bits, unless they were built for x2APIC ids: iommu_remaps_x2apic(),
 * #659), an I/O APIC no table names, a function whose ids are not all known.
 *
 * #619: and answers one with the words as they were, in the old format, for a
 * function that no engine covers: none of its messages meets an engine, and a
 * driver trusted with it has them as on a machine without one.
 */
int iommu_remap_pin(unsigned pin, uint8_t vector, uint32_t apic_id,
		    int level, int active_low, uint32_t *lo, uint32_t *hi);
int iommu_remap_msi(unsigned slot, uint16_t bdf, uint8_t vector,
		    uint32_t apic_id, uint64_t *address, uint32_t *data);
/*
 * The HPET's comparator, for its FSB message, by the HPET's ACPI sequence
 * number (#598): the same convention, the words being the FSB route
 * register's, and the source the one iommu_hpet_source() finds.  Zero when no
 * table names the HPET, or the comparator is past intel's range: then the
 * message has no entry, and the comparator stays on its I/O APIC pin.
 */
int iommu_remap_hpet(uint8_t number, unsigned comparator, uint8_t vector,
		     uint32_t apic_id, uint32_t *address, uint32_t *data);

/*
 * The slot given up: its entry stops remapping, so the device that held it
 * is refused rather than delivered to whoever is given the vector next.  The
 * function and the vector too, because on AMD the entry is the vector's in
 * that function's own table.
 */
/*
 * #684: answers whether the slot's entry is gone -- 0 when its write or its
 * invalidation failed, the entry possibly still live: that slot's vector is
 * not to be handed out again.
 */
int iommu_forget_msi(unsigned slot, uint16_t bdf, uint8_t vector);
int iommu_msi_entry_live(unsigned slot, uint16_t bdf, uint8_t vector);

/*
 * The requester id an I/O APIC's messages carry, from the firmware's table:
 * the DMAR's device scope, or the IVRS's special entry, whose enumeration id
 * is the MADT's id for that controller.  Answers zero when no table names it,
 * or names it only by a path through bridges this kernel does not walk.
 */
int iommu_ioapic_source(uint8_t id, uint16_t *source);

/*
 * The same for the HPET (#598), whose DMAR scope (type 4) and IVRS special
 * entry (variety 2) carry its sequence number, the ACPI HPET table's
 * `number'.  Zero means no table names it: its FSB message has no entry to
 * go through, and the comparator stays on its I/O APIC pin.
 */
int iommu_hpet_source(uint8_t number, uint16_t *source);

/*
 * ── What a boot asks of the engines: iommu= (#619) ───────────────────
 *
 * Both halves of remapping are on wherever the hardware has them, as PCID is
 * (#412): one binary, decided at boot, and said.  A word on the command line
 * takes one of them back, or both:
 *
 *	iommu=on		both, as with no word
 *	iommu=dma		DMA alone; interrupts as if no engine remapped
 *	iommu=interrupts	interrupts alone; devices reach all of memory
 *	iommu=off		neither, and the engines are left off
 *
 * ⚠️ Another value takes nothing back, and is said: a word misspelled must not
 * be what leaves every device open.
 *
 * They were asked for, with -I and -i, while the engines were new to this
 * kernel and a machine that did not survive them had to boot to say why.  What
 * is left of that is iommu=off.
 */
int iommu_dma_wanted(void);
int iommu_interrupts_wanted(void);
int iommu_word_unknown(void);

/* That, on literal command lines.  Non-zero when each is read right. */
int iommu_words_check(unsigned *ran, unsigned *wrong);

/*
 * ── #598 phase 4: remapping turned on ────────────────────────────────
 *
 * 🔴 THE FIRST STEP OF #598 THAT CAN STOP AN INTERRUPT.  Asked for with `-i'
 * until #619, and done now unless iommu= says otherwise.
 *
 * Where the platform and every engine say they can, and only all of them:
 * the DMAR's flag set, every engine reporting remapping and a queue, an
 * engine that demands extended interrupt mode (EIMER) only with entries
 * built for 32-bit ids (#659), a processor with a 16-byte
 * compare-and-exchange, and a table naming the I/O APIC whose pins will need
 * entries -- and, on bare metal, entries for 32-bit ids under a local APIC
 * already in x2APIC mode (#659, lapic_remapping_needs_x2apic_entries()).
 * Answers how many
 * engines remap.  On zero, `why' says what stopped it, and `asked' says
 * whether the machine could be asked at all: zero for one that cannot remap
 * the way this kernel does -- the boot says NOT ASKED -- and one for an
 * engine that was asked and did not confirm.
 */
unsigned iommu_enable_interrupt_remapping(const char **why, int *asked);

/*
 * The part that must come before translation is turned on, called first where
 * interrupts are to be remapped.  On AMD it writes every device table entry's
 * interrupt half, which an engine already on may have cached; on Intel there is
 * nothing to do before.  Answers zero when that could not be done, and then
 * remapping is not turned on.
 */
int iommu_prepare_interrupt_remapping(void);

/* Whether that engine remaps interrupts, as this kernel turned it on. */
int iommu_unit_remaps(unsigned unit);
int iommu_unit_cfis(unsigned unit);	/* #684: 1, 0, or -1 on AMD */

/*
 * #659: how many engines were remapping already -- left on by whoever ran
 * before, and turned off: before this kernel's table was given, since EIME may
 * not change under a running engine, and in a boot that remaps nothing because
 * every message is then in the old format, which such an engine may refuse
 * (iommu_turn_off_inherited_remapping()).  Intel's: AMD's engines are all
 * turned off before remapping programs them, remapping or not, and one left
 * running in a boot that programs none is #677's.
 */
unsigned iommu_remapping_found_on(void);

/*
 * #659: the boot that remaps no interrupt (iommu=dma, iommu=off) -- every
 * engine found remapping turned off, and how many remap now, read from their
 * own status for the boot to say.
 */
void iommu_turn_off_inherited_remapping(void);
unsigned iommu_engines_remapping(void);

/*
 * #683: the same for translation, Intel's -- how many engines a predecessor
 * left translating, turned off (before the root table was set, since
 * a root table set under a running engine must give the old one's results,
 * VT-d 5.20 §6.6); the boot that translates nothing turning every such engine
 * off; and how many translate now, from their own status.  0 on AMD (iommu.c
 * says why).
 */
unsigned iommu_translation_found_on(void);
void iommu_turn_off_inherited_translation(void);
unsigned iommu_engines_translating(void);

/*
 * #683: every engine taken over as found, in every boot and before anything
 * programs one -- protected memory turned off, the fault interrupt masked, a
 * predecessor's queue errors, fault records and overflow cleared -- and what
 * it found and what it left, in engines (records: in records).  Intel's; all
 * zero on AMD, whose enable decides its engine's state (#611, #677).
 */
struct iommu_takeover {
	unsigned	engines;
	unsigned	pmen_found, pmen_left;		/* protected memory on      */
	unsigned	fectl_found, fectl_left;	/* fault message unmasked   */
	unsigned	errors_found, errors_left;	/* IQE, ICE, ITE; left: any */
	unsigned	records, overflows;		/* a predecessor's faults   */
	unsigned	queues_off, queues_left;	/* a predecessor's queue on */
	unsigned	corrected;	/* descriptors it had refused, rewritten */
};

void iommu_take_over(struct iommu_takeover *out);

/*
 * ── Stage 2b: point the engines at those tables and let them run ─────
 *
 * 🔴 THE FIRST THING IN #432 THAT CAN STOP A MACHINE, and therefore the first
 * that was asked for rather than assumed, with `-I' until #619.  It is done now
 * unless iommu= says otherwise -- and on AMD where interrupts alone are to be
 * remapped too, because that vendor remaps only with its engine on, every
 * device passing through.  Isolation is not that (#684):
 * iommu_enable_translation() is what asks for it, and iommu_can_isolate() asks
 * that it was called.  A machine that cannot survive this can still be booted,
 * with iommu=off, to find out why.
 *
 * 🔑 And the word is what makes the cost measurable at all.  #432 asks for the
 * performance cost to be measured rather than assumed, and measuring it means
 * the same kernel, the same image and the same boot, run twice.  A build-time
 * switch would have given two kernels and a comparison between them.
 *
 * Every device passes through, so a machine on which this works behaves
 * exactly as it did -- which is the point of stage 2, and also why a machine
 * on which it does NOT work says so loudly rather than subtly.
 */
int iommu_enable_passthrough(void);

/*
 * #684: the same, for isolation: the one call after which a device may be
 * confined.  enable_amd() turns the engine on with iommu_enable_passthrough()
 * and asks for nothing.
 *
 * #610: and every id that nothing known sends is blocked before it: what a
 * device is confined by is its id, and one that comes to send under another, as
 * a function with SR-IOV does once its driver has turned that on, went round
 * its domain.  An id passes where a function has it, or sends as it, or the
 * tables name it by itself.  A function that turns up later is blocked until it
 * is granted memory.
 *
 * iommu_ids_passing() is how many ids pass, counted in the tables the engines
 * read; `unknown' is how many of them nothing known sends, and is to be none.
 */
int iommu_enable_translation(void);
unsigned iommu_ids_passing(unsigned *unknown);

/*
 * #610: which ids those are, on a literal configuration space and literal
 * scopes.  Non-zero when every one is right.
 */
int iommu_ids_check(unsigned *ran, unsigned *wrong);

/* Whether translation is on, and what the hardware says about it. */
int iommu_translating(void);

/*
 * Whether an address width, in bits, is one every unit can reach.
 *
 * Asked rather than derived by the caller because the answer is the MINIMUM
 * over the units and not the first one's: a buffer is reachable by a device
 * only if the engine covering that device can address it, and a machine may
 * have engines of different widths.
 */
int iommu_address_bits_ok(unsigned bits);

/*
 * ── Stage 3b: a translation table, and the walk that reads it back ───
 *
 * A domain is a page table and the id the engine knows it by.  Stage 2 gave
 * every device the same one and let it all pass through; this is the structure
 * that can say something different about one address than about another, and
 * it is the whole of what "isolation" eventually means.
 *
 * 🔴 THE VENDOR IS IN THE DOMAIN, not taken from the machine.  A page table is
 * arithmetic and memory, and asking the machine which format to build would
 * mean the AMD format is only ever built on AMD -- so the format that is wrong
 * is the one nobody here can run, which is the one nobody would find out about.
 * With the vendor named, both are built and walked on every boot.
 */
struct iommu_domain {
	uint64_t		root;	/* the top-level table, physical    */
	enum iommu_vendor	vendor;
	unsigned		levels;	/* how deep the walk starts         */
	uint16_t		id;	/* what an engine would call it     */
	unsigned		frames;	/* what the table has cost so far   */
	unsigned		pages;	/* 4 KiB pages mapped into it       */

	/*
	 * The next address this domain will hand out from IOMMU_IOVA_BASE up
	 * (#432 stage 3e).
	 *
	 * 🔴 A BUMP AND NO FREE LIST, deliberately: an address that is never
	 * handed out twice cannot be a stale mapping mistaken for a live one.
	 * The window is 2^39 bytes at the shallowest depth this kernel
	 * builds, 134 million pages -- about four years at one buffer a
	 * second, where this said nine thousand (#610) -- and grants are made
	 * once per region and device and kept, far fewer than one a second.
	 * Running out is REPORTED rather than wrapped, and the bound is the
	 * table's depth as well as the engines' widths (#610).
	 *
	 * #417: a device that cannot reach this window is given addresses
	 * below 4 GiB instead, from a window that hands freed ones out again
	 * -- IOMMU_IOVA_LOW_BASE.
	 */
	uint64_t		next_iova;
};

/*
 * An empty domain: one top-level table, nothing mapped, everything faulting.
 *
 * ⚠️ "Everything faulting" is true on both vendors here and it is NOT the same
 * statement as stage 2's -- a zeroed page-table entry denies on both, while a
 * zeroed DEVICE table entry denies on one and forwards on the other.  The
 * asymmetry is in the tables that name devices, not in the tables that map
 * addresses.
 */
int iommu_domain_create(struct iommu_domain *d, enum iommu_vendor vendor,
			uint16_t id, unsigned levels);

/*
 * Map `size' bytes at `iova' onto `pa', building whatever levels are missing.
 * Answers non-zero when the whole range is mapped.
 *
 * ⚠️ Fails PART WAY when it runs out of frames, and says so by answering zero
 * rather than by undoing what it did.  A domain that is not attached to any
 * device translates for nobody, so a half-built one is inert; the caller that
 * would attach it is the one that has to check, and stage 3c is where that
 * matters.
 */
int iommu_domain_map(struct iommu_domain *d, uint64_t iova, uint64_t pa,
		     uint64_t size, int read, int write);

/*
 * Translate one address the way the engine would: from the root, indexing each
 * level with the address's own bits, deciding from each ENTRY whether it is a
 * road or a destination.  Answers zero when there is no translation.
 *
 * 🔑 THIS IS THE ONLY THING THAT CAN CONTRADICT THE BUILDER.  These tables are
 * written once and read by hardware alone, so a builder that gets a field
 * wrong produces no wrong answer -- it produces a device reaching memory that
 * was never meant for it, and nothing on the machine says a word.  A walk that
 * starts from the root physical address and remembers nothing else is the one
 * reader available before the hardware becomes the reader.
 *
 * ⚠️ It must therefore not be the builder run backwards.  It shares the
 * decoders with it, and those are checked against bit patterns copied out of
 * the specifications rather than against the encoders -- which is what stops
 * the two halves from agreeing on the same mistake.
 */
int iommu_domain_walk(const struct iommu_domain *d, uint64_t iova,
		      uint64_t *pa, int *read, int *write);

/*
 * Build one domain per vendor, map a range into each, and walk every page of
 * it back.  `walked' counts the walks, `wrong' the ones that disagreed.
 *
 * 🔴 AND IT ABLATES ITSELF.  After the range verifies, it damages one directory
 * entry in each of the ways that vendor's format allows, walks again, and
 * requires the answer to CHANGE -- then restores it and requires it to change
 * back.  A check that has never been seen to fail is a check nobody has tested,
 * and this one is tested on every boot rather than once by whoever wrote it.
 */
int iommu_domain_check(unsigned *walked, unsigned *wrong);

/*
 * ── Stage 3d: what the engine says when it refuses a DMA ─────────────
 *
 * 🔴 THIS IS THE HALF OF #432 THAT MAKES THE OTHER HALF WORTH HAVING.  A
 * domain that blocks and says nothing turns one failure mode into another: a
 * driver that reached memory it should not have becomes a driver whose
 * transfer quietly did not happen, and the second is harder to diagnose than
 * the first, not easier.  The issue asks for "a diagnosable event, not
 * silence", and this is where the event is read.
 *
 * ⚠️ And it is a POLL, not an interrupt, on purpose for now.  An engine can
 * raise a message-signalled interrupt when it records a fault, and it should
 * -- but a reporter that only ever runs from an interrupt handler cannot be
 * asked "has anything gone wrong since the last time I asked", which is the
 * question a self-test needs and the question a driver's own retry path needs.
 * The interrupt, when it lands, will call this.
 */
enum iommu_fault_kind {
	IOMMU_FAULT_UNKNOWN = 0,
	IOMMU_FAULT_PAGE,		/* no translation, or no permission  */
	IOMMU_FAULT_ENTRY,		/* the device's own entry is unusable */
	IOMMU_FAULT_HARDWARE,		/* the engine failed to read a table  */
	IOMMU_FAULT_INTERRUPT,		/* an interrupt message refused (#598) */

	/*
	 * The engine stopped at one of this kernel's own commands (#681): AMD's
	 * ILLEGAL_COMMAND_ERROR and COMMAND_HARDWARE_ERROR, whose records name
	 * no device -- `source' is zero and means nothing, and `address' is the
	 * command's.  Such a record is charged to no device.
	 */
	IOMMU_FAULT_COMMAND
};

/*
 * One refusal, as the engine recorded it.
 *
 * 🔑 `reason' is the VENDOR'S OWN CODE, kept raw, and `kind' is the reading of
 * it.  Both, because the two answer different questions: the raw code is what
 * a specification can be looked up against, and the kind is what a caller can
 * branch on without knowing which vendor it is running on.  A structure that
 * carried only the reading would have thrown away the evidence for it.
 */
struct iommu_fault {
	uint64_t		address;   /* what the device asked for      */
	uint16_t		source;	   /* bus:dev.func that asked         */
	uint16_t		domain;	   /* or IOMMU_FAULT_NO_DOMAIN        */
	uint8_t			reason;	   /* the vendor's own code, raw      */
	uint8_t			kind;	   /* enum iommu_fault_kind           */
	uint8_t			write;	   /* 1 a write, 0 a read             */
	uint8_t			vendor;	   /* which encoding `reason' is in   */
	uint32_t		index;	   /* or IOMMU_FAULT_NO_INDEX         */
};

/*
 * The remapping entry a refused interrupt went through, when the record names
 * one (#598).
 *
 * ⚠️ Intel names it for most of its interrupt reasons and leaves it undefined
 * for five (Rev 5.20 §11.4.7.6, FI); AMD's event carries the address the
 * device wrote and no entry at all.  A sentinel and not zero, because zero is
 * the first entry of every table.
 */
#define	IOMMU_FAULT_NO_INDEX	0xFFFFFFFFu

/*
 * Intel's fault record does not carry one, AMD's does.
 *
 * ⚠️ A sentinel and not zero, because zero is a domain id an AMD record can
 * carry -- a DTE's DomainID is software's, all sixteen bits -- and reporting
 * "domain 0" for a record that said nothing would name a culprit in exactly
 * the case that matters.  This kernel hands out neither zero nor
 * IOMMU_DOMAIN_PASSTHROUGH, which is one and the domain everything starts in;
 * it said pass-through was zero (#610) -- nor this sentinel: the ids it hands
 * out stop below it, and below the one of the AMD devices that are blocked
 * (domain_id_pick()).
 */
#define	IOMMU_FAULT_NO_DOMAIN	0xFFFFu

/*
 * How many refusals this boot has seen, and the last IOMMU_FAULT_LOG of them.
 *
 * 🔑 A COUNT AND A RING, not one or the other.  The count is what a self-test
 * compares before and after, and it must not saturate; the ring is what says
 * WHICH, and it must not grow without bound in a kernel that has no allocator
 * running when the first fault can arrive.  A design with only the ring cannot
 * tell "none" from "more than fits", and that is the difference between a
 * driver that is fine and a driver that is faulting on every transfer.
 */
#define	IOMMU_FAULT_LOG		16

/*
 * Drain every engine's fault registers into the log.  Answers how many new
 * ones were found.
 *
 * ⚠️ DRAIN, not peek: the records are cleared as they are read, because an
 * engine with every record full stops recording and sets an overflow bit
 * instead -- so a reader that left them in place would see the first sixteen
 * faults of the boot forever and none of the ones being caused right now.
 */
unsigned iommu_fault_poll(void);

/*
 * How many times refusals may have gone uncounted, since boot: drains in
 * which an engine said it dropped some OR the kernel saw it may have -- a
 * full or filling log, an entry never written, a log that had stopped
 * (0873fc75, 898764d4; QEMU's AMD-Vi, as this kernel sets it up, never
 * raises EventOverflow, where QEMU's VT-d does raise PFO) -- and
 * refusals from devices the per-device count had no room to name (#599).
 * It only goes up.  A "may have": no count here says a refusal WAS lost.
 *
 * Reported rather than folded into the count, because the two are different
 * facts: the count says how many were read, and this says that the number is
 * a floor rather than a total.  It was a flag that stuck at the first
 * overflow.
 */
uint64_t iommu_fault_lost(void);

/*
 * Decode fault records whose right answers were established from the
 * specifications, on every boot and on every board.
 *
 * 🔑 Same argument as iommu_decode_check(), and a sharper one.  A fault record
 * is read exactly when something has already gone wrong, which is the worst
 * moment to find out that the reader has the source id in the wrong bits --
 * and a machine that never faults never exercises it at all.  The bit patterns
 * below are written from the figures, so the decode is tested on a machine
 * with no remapping hardware and on one that has never refused anything.
 *
 * `which', if not zero, names the first record decoded wrong (#681): a count
 * says that the reader is wrong, and the name says about what.
 */
int iommu_fault_decode_check(unsigned *ran, unsigned *wrong,
			     const char **which);

/*
 * #599: the per-device refusal count, asked about itself on a scratch table:
 * a table that is full counts a new device as unplaced rather than taking a
 * named one's slot, and a device refused twice counts two and keeps the last
 * address.  #1179: and so does a group, whichever of its ids was written down.
 */
int iommu_fault_ledger_check(unsigned *ran, unsigned *wrong);

/*
 * #599: the vendors' drains, run against fabricated engines at every boot: a
 * ring that wraps, a full one, an empty one flagged overflow, an entry never
 * written; VT-d records with and without PFO.  What may have been lost is
 * counted as lost, and nothing else is.
 */
int iommu_fault_drain_check(unsigned *ran, unsigned *wrong, unsigned *failed);

/*
 * #683: the takeover's part, on a fabricated Intel engine -- a predecessor's
 * fault records freed unread and none of them logged, its PFO cleared after
 * them, and an engine with nothing left alone.
 */
int iommu_fault_takeover_check(unsigned *ran, unsigned *wrong);

/*
 * Encode and decode the words interrupt remapping is made of, against values
 * written from the two specifications, on every boot and every board (#598).
 *
 * The same argument as the two above, and the same reason it has to run where
 * nothing is remapped: these words are written once and read only by an engine,
 * so a wrong bit is not a wrong answer -- it is an interrupt delivered to the
 * wrong processor, or one any device can trigger.  Intel's invalidation
 * descriptors are among them: a wrong bit in one leaves an entry or a
 * translation cached after the kernel takes it as forgotten, or a wait that
 * never sees its own answer (#682).
 */
int iommu_interrupt_check(unsigned *ran, unsigned *wrong);

/*
 * #598: the arithmetic of Intel's invalidation queue, on a fabricated engine,
 * at every boot and on every board -- where descriptors land, when the ring is
 * full, what a wait carries and what answers it.  A ring that counts its room
 * one slot wrong stops the engine with every descriptor still in it, or
 * overwrites one the engine has not read.
 */
int iommu_queue_check(unsigned *ran, unsigned *wrong);

/*
 * #598: what an intel engine's invalidation queue has done, for whoever prints:
 * whether it is on, how many waits it answered and descriptors it took, how
 * many times its tail went round the ring -- and, kept from the first time,
 * what stopped it, with the fault status and the two ends as they were then.
 * Answers zero for a unit that is not an intel engine this kernel enabled.
 */
enum iommu_queue_stop {
	IOMMU_QUEUE_RUNNING = 0,
	IOMMU_QUEUE_NO_ROOM,		/* more descriptors than free slots */
	IOMMU_QUEUE_SILENT,		/* the wait's number never arrived  */
	IOMMU_QUEUE_REFUSED		/* IQE or ITE: the engine stopped it */
};

struct iommu_queue_counts {
	int		on;		/* QIES read back set */
	uint64_t	waits, descriptors, turns;
	unsigned	stopped;	/* enum iommu_queue_stop */
	uint32_t	fsts;		/* at the stop */
	unsigned	head, tail;	/* at the stop */
};

int iommu_queue_counts(unsigned unit, struct iommu_queue_counts *out);

/*
 * Send `n' waits one at a time through an intel engine's queue and answer how
 * many came back -- for the boot, to take the tail round the ring on the real
 * engine.  Zero for a unit without a queue this kernel started.
 */
unsigned iommu_queue_exercise(unsigned unit, unsigned n);

/*
 * ── Stage 3d: a domain of its own, for one device ────────────────────
 *
 * 🔴 THIS IS WHERE #432 STOPS BEING A DESCRIPTION.  Everything before it built
 * tables, read them back and let every device pass through -- true statements
 * about arithmetic that changed nothing about what a device can reach.  From
 * here a device reaches what it was GRANTED and nothing else, which is the
 * property the userspace driver model has been claiming all along.
 *
 * The model is deliberately small: a device is named by its bus/device/
 * function, and its domain is created the first time anything is granted to
 * it.  There is no attach call in this header, because an interface that lets a
 * caller attach and grant in two steps is an interface that will be half-done
 * somewhere.
 *
 * 🔴 #1179: AND FUNCTIONS THAT SHARE AN ID HAVE ONE DOMAIN, since no engine can
 * tell them apart (<cpu/iommu_group.h>).  Each is named by its own numbers
 * still, and what it was granted is written down as its own: a revoke takes
 * that back, and the end of its claim all of it, and what the others were
 * granted stays.  ⚠️ But each reaches what any of them was granted, so who may
 * hold them is a question for the caller (device_md_dma_apart()).
 *
 * 🔴 #610: AND A CLAIM IS WHAT MOVES IT OFF PASS-THROUGH, iommu_device_close(),
 * and not the grant, which was: a driver that asked for no buffer had a device
 * that reached all of memory, with the address it wrote in the device's own
 * registers.
 */
#define	IOMMU_MAX_DEVICE_DOMAINS	16

/*
 * Where a domain's addresses start.
 *
 * 🔴 FOUR GIBIBYTES, AND THE VALUE IS PART OF THE POINT.  An IOVA has to be a
 * number the driver cannot mistake for the physical address of its buffer, and
 * the cheapest way to make that visible in a log is to put the window
 * somewhere no buffer of ours lives.  It also has to fit the shallowest page
 * table this kernel will build -- three levels reach 39 bits, and this needs
 * 33.
 *
 * ⚠️ NOT ZERO, and not near it.  A driver that programs a device with an
 * uninitialised field programs it with zero, and an IOVA space that begins at
 * zero would translate that instead of faulting on it.
 */
#define	IOMMU_IOVA_BASE		0x0000000100000000ULL

/*
 * #417: where a device that cannot reach the window above gets its addresses
 * -- one whose DMA has fewer bits than that, as AHCI without S64A or QEMU's
 * edu at its default of 28.  Linux's way: the address is placed below what
 * the device can reach.  From here up to the lowest of the device's reach and
 * the top of the RAM below 4 GiB, which iommu_set_low_window() is told at
 * boot.
 *
 * 🔑 NOT ZERO, for the reason IOMMU_IOVA_BASE gives: an uninitialised address
 * must fault.  And NOTHING ABOVE THAT RAM: between it and 4 GiB lie the PCI
 * windows, where a transfer may go to another device before it reaches any
 * engine, and the interrupt range, which an engine takes for an interrupt.
 *
 * ⚠️ This window DOES hand an address out again, once its grant is revoked
 * and the domain flushed -- a window this small, 28 bits being 65 536 pages,
 * cannot be a bump that never gives one back.  It goes round before it does:
 * a freed range comes back after everything above it in the window has been
 * handed out since.  A reused address reaches only this device's own buffers,
 * so the isolation between devices holds; what a narrow device loses is that a
 * stale address it kept always faults.
 */
#define	IOMMU_IOVA_LOW_BASE	0x0000000000100000ULL

/*
 * The top of the RAM below 4 GiB, exclusive, from the boot's memory map: the
 * low window ends below it (#417).  Zero, the value before it is said, closes
 * the low window: a device that cannot reach IOMMU_IOVA_BASE is then refused.
 */
void iommu_set_low_window(uint64_t top);

/*
 * #1181: and no address that is behind a bridge.
 *
 * 🔴 A BRIDGE SENDS UP WHAT IS OUTSIDE ITS WINDOWS.  "Accesses from the device
 * that are outside the ranges specified will be forwarded to the backbone"
 * (332691 §12.1.8), and one inside them is for what is behind the bridge: it
 * goes to a device's registers, or nowhere, and no engine translates it.  An
 * IOVA is a number of this kernel's, and nothing kept it from being such an
 * address.  The low window ends below the PCI windows under 4 GiB; the one from
 * IOMMU_IOVA_BASE goes up through those firmware puts above, as it does for a
 * card with more memory than fits below, and as it never hands an address out
 * twice it comes to them: a port's at 0x6000000000 is 380 GiB up.
 *
 * The boot says each root port's here, before a domain is opened: what is
 * behind a bridge further down is in its root port's too.  With no room for one
 * more the last is made to cover it, and more is kept from being handed out.
 */
#define	IOMMU_MAX_WINDOWS	16
void iommu_avoid_window(uint64_t first, uint64_t last);

/*
 * #417: the IOVA placement on scratch domains, no engine needed -- the window
 * above for a device that reaches it, the low one for a device that does not,
 * a freed address back only after the low window has gone round and never a
 * live one, the table's depth as a bound (#610), an identity domain held to the
 * device's reach, and a bridge's windows gone round (#1181).  Non-zero when every
 * case is right.
 */
int iommu_iova_check(unsigned *ran, unsigned *wrong);

/*
 * #610: what a revoke takes back, on a scratch domain in each table format, no
 * engine needed -- four grants each, every page of each out of the device's
 * reach and the page beside each still within it, one a scatter-gather grant
 * whose first frame lies just below the interrupt range.  Non-zero when every
 * case is right.
 */
int iommu_grant_take_back_check(unsigned *ran, unsigned *wrong);

/*
 * #610: a grant that fails once it has mapped, on a scratch domain in each
 * table format, no engine needed -- its flush refused, or its third frame in
 * the interrupt range, contiguous, scatter-gather or in an identity domain:
 * every page of it out of the device's reach before the flush that says so,
 * and none of it recorded; and one that could not be taken back recorded, its
 * range handed out to nothing else, until a revoke takes it.  Non-zero when
 * every case is right.
 */
int iommu_failed_grant_check(unsigned *ran, unsigned *wrong);

/*
 * #610: the memory firmware reserves for a device, on literal tables and on a
 * scratch domain in each table format, no engine needed -- whose a region is,
 * which a domain cannot hold, the pages mapped one to one and those beside them
 * not, addresses and grants that go round them, and a release that takes every
 * grant and leaves them.  Non-zero when every case is right.
 */
int iommu_region_check(unsigned *ran, unsigned *wrong);

/*
 * #610: the domain ids, on literal tables -- the ids an Intel engine holds by
 * its CAP.ND, and the id a new domain is given beside live ones: never zero or
 * pass-through's, never a live one, never one an engine cannot hold.  Non-zero
 * when every case is right.
 */
int iommu_domain_id_check(unsigned *ran, unsigned *wrong);

/*
 * #610: which engine covers a function, on literal tables, through the same
 * search iommu_unit_for() makes -- a named function, a range, the rest of a
 * segment, and none for an I/O APIC's, an HPET's or a namespace's numbers, the
 * first hop of a route, or another segment's scope.  Non-zero when every case
 * is right.
 */
int iommu_coverage_check(unsigned *ran, unsigned *wrong);

/*
 * #610: whose id a function sends as, on literal tables.  Non-zero when every
 * case is right.
 */
int iommu_alias_check(unsigned *ran, unsigned *wrong);

/*
 * #1179: two devices of a group in one domain, on a scratch one in each table
 * format, no engine needed: what one was granted is taken back and what the
 * other was stays, a buffer lent to both among it, by a revoke, by the end of
 * one's claim, and where the flush is refused; and in an identity domain, where
 * a page of both has one entry, with what each was let do.  Non-zero when every
 * case is right.
 */
int iommu_shared_domain_check(unsigned *ran, unsigned *wrong);

/*
 * #1179: and this machine's own groups, where it translates: each asked for what
 * the claims and the drivers of two of its functions ask, a page of `pa' granted
 * to each, and for a message through `slot', which nothing may be using yet.
 * Answers what went wrong, or zero, with *first the name of the group it was of;
 * and how many groups were tried, of how many functions in all, *first then the
 * first one's.  From a thread, before any driver.
 */
const char *iommu_groups_tried(unsigned slot, const uint64_t pa[2],
			       unsigned *tried, unsigned *functions,
			       uint16_t *first);

/*
 * #610: an attach whose invalidation fails, on entries of the boot's own in
 * each format -- made when nothing fails, what was there back and forgotten
 * when the invalidation fails once, back and said unsure when it fails twice.
 * #1179: of a device of three ids, whose entries are alike each time; and where
 * they were not alike before, none written.  Non-zero when every case is right.
 */
int iommu_attach_undo_check(unsigned *ran, unsigned *wrong);

/*
 * Make `size' bytes of physical memory at `pa' reachable by `bdf', and answer
 * the address the DEVICE must be programmed with.  Non-zero on success.
 *
 * #417: `limit' is the highest address the device can use, its DMA mask, and
 * the address answered is at or below it: from the window above where that
 * reaches, from IOMMU_IOVA_LOW_BASE up where it does not, and in an identity
 * domain the frame's own address, refused when it lies beyond.
 *
 * 🔴 THE ADDRESS THAT COMES BACK IS NOT THE PHYSICAL ONE, and that is this
 * stage's whole content (#432 stage 3e).  #457 closed with the clause "a
 * userspace driver server does DMA to a buffer it does not know the physical
 * address of", and until now it knew by construction.  The IOVA is meaningless
 * outside this device's domain: another device programmed with it reaches
 * nothing, and the processor cannot use it at all.
 *
 * 🔑 So the isolation stops depending on the driver being well behaved in a
 * second way.  Confining a device to what it was granted stops it reaching
 * elsewhere BY ACCIDENT; not telling it where its memory is stops it doing so
 * ON PURPOSE, because it no longer holds a number that means anything to any
 * other device.
 *
 * Answers IOMMU_GRANTED; IOMMU_NOT_GRANTED, with nothing of the range within
 * the device's reach; or IOMMU_STILL_MAPPED.  The caller must treat either of
 * the last two as a failed allocation -- there is no half-granted buffer that
 * is safe to hand to a device, and the fault it takes would name an address
 * the driver believes it owns.
 *
 * 🔴 #610: THE LAST IS A GRANT THAT FAILED ONCE IT HAD MAPPED, AND COULD NOT BE
 * TAKEN BACK: the device may still reach the range.  It is recorded as a grant
 * that stands, so the range is handed out to nothing else, and iommu_revoke()
 * of it tries again; until that answers IOMMU_REVOKED the memory must go to
 * nobody.
 */
#define	IOMMU_GRANTED		1
int iommu_grant(uint16_t bdf, uint64_t pa, uint64_t size, int read, int write,
		uint64_t limit, uint64_t *iova_out);

/*
 * The same for pages that are not physically contiguous: `n' frames, each
 * mapped at consecutive addresses starting from the one answered -- except in
 * an identity domain, where each frame is mapped at its own address and
 * *identity_out says so (#599): page i is then at pa[i].  A caller that
 * assumed the answer + i * 4096 there would program a device with the frames
 * that follow pa[0], which are somebody else's.
 *
 * 🔑 ONE CALL AND ONE CONTIGUOUS WINDOW, not n grants.  A scatter-gather
 * buffer is scattered in PHYSICAL memory and there is no reason for it to be
 * scattered in the device's -- so what the driver receives is one address and
 * a length, and the scattering stays a fact about the machine rather than
 * something every driver has to carry.  It is also what keeps the record of
 * the grant one entry instead of a thousand.
 *
 * Answers as iommu_grant() does.
 */
int iommu_grant_pages(uint16_t bdf, const uint64_t *pa, unsigned n,
		      int read, int write, uint64_t limit, uint64_t *iova_out,
		      int *identity_out);

/*
 * #417: whether an address given to `bdf' is an IOVA -- the machine isolates,
 * and the device's domain, opened or still to be, is not an identity one.
 * Where it is not, the address is the frame's own, and the memory itself has
 * to lie within the device's reach.
 */
int iommu_translates(uint16_t bdf);

/*
 * This device must be programmed with physical addresses: map its grants at
 * the address the memory is really at.  Answers non-zero when the domain was
 * opened that way.
 *
 * 🔴 STILL CONFINED -- where the device's DMA goes through the IOMMU, and that
 * is the whole distinction.  An identity domain contains only what was
 * granted, so every other address in the machine faults for this device
 * exactly as before -- what is lost is that the driver knows where its buffer
 * is.  #599: a device whose DMA bypasses the engine is confined by nothing,
 * domain or not; QEMU's legacy virtio does (428001fc).  #432 stage 3d is kept and stage 3e is given up, for a
 * device that cannot accept what 3e hands out.
 *
 * ⚠️ Before the first grant only.  A domain that already holds translated
 * buffers cannot become an identity one without moving them, and moving them
 * means a device reading through addresses that changed under it.
 */
int iommu_domain_identity(uint16_t bdf);

/*
 * #1216: whether that has been asked for this device, and stands.  Then its
 * domain says what it may reach and does not say that it reaches nothing else:
 * who asks whether something keeps it from a page is not answered by the domain.
 */
int iommu_domain_is_identity(uint16_t bdf);

/*
 * #610: this device has been claimed: from here on it reaches its reserved
 * memory and what it is granted, and nothing else.
 *
 * LEFT_OPEN where nothing here polices it: translation was not asked for, no
 * engine covers an id it sends under, what shares one is not all known, or no
 * domain can hold its reserved memory.  It reaches whatever address it is
 * given, as it did, and its grants are refused (iommu_domain_confined()).
 * CLOSE_FAILED where it should be closed and is not for certain -- an engine did
 * not confirm it, or there was no domain left to hold its reserved memory: it
 * is to be given to nobody.
 *
 * iommu_device_reach() is what it reaches now: ALL, whatever address it is
 * given; its GRANTS, in the domain of a driver's; or NOTHING but its reserved
 * memory -- claimed and granted nothing yet, or its last claim over -- which is
 * read in the entry its engine reads, and not in a record.
 *
 * #1179: of a function that shares its id, both are of all that do: a claim of
 * one closes them, and one reaches what any of them was granted.
 */
enum iommu_closed {
	IOMMU_CLOSE_FAILED,
	IOMMU_CLOSED,
	IOMMU_LEFT_OPEN
};

enum iommu_reach {
	IOMMU_REACHES_ALL,
	IOMMU_REACHES_GRANTS,
	IOMMU_REACHES_NOTHING
};

enum iommu_closed iommu_device_close(uint16_t bdf);
enum iommu_reach iommu_device_reach(uint16_t bdf);

/*
 * Take this device out of its domain and leave it reaching NOTHING -- but the
 * memory firmware reserved for it, which it must go on reaching with a driver or
 * without (#610): such a device stays in its domain, every grant taken back and
 * flushed, and its next grant finds it there.  Where a grant could not be taken
 * back it is blocked like any other, its reserved memory with the rest, and
 * that is said.
 *
 * #1179: and where a driver has another that shares its id, that one's domain
 * stays, with what it was granted, and this one's grants alone go.  ⚠️ It
 * reaches those of the other then: who lets it go keeps it from sending.
 *
 * 🔴 BLOCKED AND NOT PASS-THROUGH.  The caller is a revocation: something has
 * just decided this driver may no longer drive this device.  Restoring the
 * pass-through entry the device started in would make that revocation GIVE it
 * all of memory -- a widening dressed as a withdrawal, and one somebody
 * trusted.
 *
 * 🔑 THIS IS WHAT A MATERIALISED CAPABILITY OWES.  A capability that is
 * checked on every use is revoked by refusing the next one; a capability that
 * is turned into a MAPPING -- which is what a domain is, and what a page table
 * has always been -- can only be revoked by tearing the mapping down.  Without
 * this call the token could be revoked and the device would keep its reach,
 * which is the difference between a capability system and a capability-shaped
 * one.
 *
 * ⚠️ The page tables are left allocated.  Nothing walks them once the device's
 * entry stops pointing at them, and freeing them would mean establishing that
 * no engine holds a cached translation through them -- which the invalidation
 * here does establish, and which a later reuse would have to establish again.
 */
int iommu_domain_release(uint16_t bdf);

/*
 * Take a granted range back, naming it by the PHYSICAL address it was granted
 * from -- the first frame and the size, for a scatter-gather grant.  Answers
 * IOMMU_REVOKED when the range was there and is now unreachable,
 * IOMMU_NOT_GRANTED when this device was given no such range, and
 * IOMMU_STILL_MAPPED when it was and could not be taken back.
 *
 * 🔴 #610: THE LAST IS NOT A "NO".  It said 0 as the second does, and every
 * caller freed the pages after it whatever it said: a device that could still
 * reach them reached whoever was given them next.  Still mapped, they must not
 * be given to anybody; the grant stays recorded, so a later revoke tries again.
 *
 * 🔑 BY THE PHYSICAL ADDRESS AND NOT BY THE IOVA, because the caller is a free
 * path and what a free path has is the memory: device_dma_free is handed a
 * kernel address, extracts the frame under it, and knows nothing about what
 * any device was told.  Asking it for the IOVA would mean every caller keeping
 * a table the kernel already has.
 *
 * ⚠️ The domain STAYS, and the device stays in it.  A device whose last buffer
 * is freed is a device between transfers, not a device that should go back to
 * reaching all of memory -- and re-attaching pass-through under it would make
 * every free a window.
 */
#define	IOMMU_REVOKED		1
#define	IOMMU_NOT_GRANTED	0
#define	IOMMU_STILL_MAPPED	(-1)
int iommu_revoke(uint16_t bdf, uint64_t pa, uint64_t size);

/*
 * #610: whether any device's grant of [pa, pa + size) still stands -- the
 * record iommu_revoke() looks up, in every domain.  Non-zero when one does.
 */
int iommu_grant_stands(uint64_t pa, uint64_t size);

/*
 * Whether a device is in a domain of its driver's: one that shares its id with
 * another may have none while that has (#1179).
 *
 * 🔑 "No" IS the answer for most devices, and it does not say what the device
 * reaches: one nobody has claimed passes through, and one claimed and granted
 * nothing is closed (#610).  iommu_device_reach() says that.
 *
 * "No" as well for a device its last driver left in its domain with its
 * reserved memory alone (#610): the question is whether the domain is a
 * driver's.
 *
 * #599: asked under iommu_domain_lock.  It was iommu_domain_of(), which
 * handed out a pointer into device_domains[] with no lock, while a release
 * compacts that array.
 */
int iommu_domain_confined(uint16_t bdf);

/*
 * How many devices are in a domain of a driver's.  One left in its domain with
 * its reserved memory alone is not among them (#610).
 */
unsigned iommu_domain_count(void);

/*
 * #610: the reserved memory of this machine's own devices, for the check a
 * development kernel makes of it.  iommu_region_device() answers with each
 * function that a region it must reach names by itself, one a call from *at =
 * 0 on, where it is there and an engine polices it, and with whether a domain can
 * hold its regions -- until half the domains there can be are taken, since one
 * asked keeps its own, and then with no more.  iommu_region_pages()
 * answers how many pages its regions are, and in *held how many of them the
 * domain it is in now, or was left in, maps one to one with the access they
 * ask.
 */
enum iommu_region_device {
	IOMMU_REGION_NO_MORE,
	IOMMU_REGION_HELD,		/* a domain is given with them in it */
	IOMMU_REGION_REFUSED		/* and no domain is given at all */
};

enum iommu_region_device iommu_region_device(unsigned *at, uint16_t *bdf);
unsigned iommu_region_pages(uint16_t bdf, unsigned *held);

/*
 * The thread that drains every engine every 100 ms and prints what they
 * refused -- the only printer of the fault log once it is asked for (#599);
 * before that, iommu_fault_report_now() below, for a boot that stops first
 * (#598).  NOT ASKED, said once, when no engine translates.
 *
 * 🔴 THIS IS "a diagnosable event, not silence" (#432).  It was a poll run by
 * the idle loop, and #432 closed on "no refusal goes unreported": a processor
 * spinning in a driver never idles, so a refusal nobody asked about waited for
 * the spin to end, and a uniprocessor boot could wait for ever
 * (ahci [iommu-spin]: 129 refusals undrained after 2^32 cycles).  A thread
 * woken by a timer drains whether or not anything idles.  An engine's
 * message-signalled interrupt would add latency, not correctness, and is a
 * follow-up.
 */
void iommu_fault_reporter_start(void);

/*
 * #598: drain the engines and print what they recorded, now, in the caller's
 * context -- for a boot about to stop before the reporter's thread can exist
 * or run.  The burn-in's "the timer armed and never fired" was one: under -H
 * remapping the tick that never came is first an HPET message an engine
 * refused, and its reason (22h, 26h, an IO_PAGE_FAULT) stayed in the engine's
 * registers. Answers how many lines it printed, as the reporter counts them;
 * zero where no engine translates or remaps, or none recorded anything -- and
 * zero, with nothing printed, once iommu_fault_reporter_start() has run: the
 * reporter is then the one printer, whose cursors are its own.
 */
unsigned iommu_fault_report_now(void);

/*
 * What the log knows of one device's refusals, asked by the driver that owns
 * it: the engines are drained first, in the same hold.
 *
 * 🔑 PER DEVICE, because that is the question a DRIVER asks.  A transfer that
 * failed has two ordinary explanations -- the device is broken, or the
 * driver programmed an address it was never granted -- and they are told apart
 * by nothing the device reports.  This is the second one, answered.
 *
 * #599: `recorded' only goes up, `lost' is iommu_fault_lost(), and
 * `undrained' is how many of `recorded' this call had to drain -- refusals
 * nothing had read out of the engines by the time the driver asked.  It never
 * prints.
 *
 * #1179: of a device that shares its id, the refusals of all that do: whose one
 * was, no engine says.
 */
struct iommu_fault_answer {
	uint64_t	recorded;
	uint64_t	last_address;
	uint64_t	lost;
	uint64_t	undrained;
};
void iommu_fault_ask(uint16_t bdf, struct iommu_fault_answer *a);

/*
 * #598's C7: whether an engine here reads its tables from memory, so that each
 * line written must leave the processor's caches first (Intel, ECAP.C clear);
 * how many lines have been flushed for it since boot; and the check that a
 * scratch domain's one page flushes every line it should.
 */
int iommu_tables_uncached(void);
uint64_t iommu_table_lines_flushed(void);
int iommu_flush_check(unsigned *expected, unsigned *made);

/*
 * #598's C7 on AMD: whether a unit's device table is read with snooping, as
 * its IVHD recommends (the control register's Coherent bit is set to match),
 * and whether any unit's is not -- in which case every device table line this
 * kernel writes is flushed.  Page walks are snooped on AMD, SD being clear in
 * every entry written here.
 */
int iommu_amd_devtab_snooped(unsigned unit);
int iommu_amd_devtab_uncached(void);

/*
 * Why no device is confined on this machine, as the end of a sentence the boot
 * says, or 0 where a claimed device is (#619).
 *
 * ⚠️ Asked rather than assumed, because there are many separate ways for the
 * answer to be no and each of them is a real machine: no engine at all, one
 * that did not answer or did not turn on, a description that was truncated, a
 * firmware that asks for none, a boot told to (iommu=) -- interrupts alone on
 * AMD turn the engine on, and that confines nothing (#684) -- and on Intel a
 * processor without cmpxchg16b, which a present context entry is changed with
 * (#598's C20).  A grant that failed for one of those is not a bug in the
 * caller, and a caller that cannot tell them apart will report it as one.
 *
 * 🔑 The answer and its reason are one function, so the line the boot says and
 * what the DMA path does cannot come to disagree.
 */
const char *iommu_open_why(void);
int iommu_can_isolate(void);

#endif	/* _X86_64_CPU_IOMMU_H_ */
