/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * AMD-Vi, read out of the IVRS (#432, stage 1).
 *
 * The same job as cpu/iommu_vtd.c and almost none of the same encoding.  What
 * the two share is the answer -- some engines, each covering some devices,
 * plus memory certain devices must go on reaching -- and that is exactly what
 * <cpu/iommu.h> was shaped to hold.  Writing this reader is what tested that
 * shape; the description did not change to admit it, which is the property
 * #432 asked for when it said the second vendor should be a backend.
 *
 * The three places it pushed back, and where the differences went:
 *
 *   - AMD names devices in RANGES.  A scope carries a last bus/device/function
 *     for this reason and Intel simply sets it equal to the first.
 *
 *   - A device entry's LENGTH is encoded in the top two bits of its type byte
 *     for the fixed lengths, four bytes and eight, so a fixed entry this
 *     reader does not understand is still stepped over exactly.  Types 80h
 *     and up are of variable length, and each says its own where its table
 *     puts it: one this reader does not know stops the walk (#681).  Intel
 *     puts every length in a field of its own.
 *
 *   - There is no version register at a known offset.  What there is instead
 *     is better, and is used below.
 */

#include <stdint.h>

#include <cpu/acpi.h>
#include <cpu/iommu_backend.h>
#include <cpu/iommu_group.h>	/* a group has one interrupt table, #1179 */
#include <cpu/lapic.h>		/* LAPIC_XAPIC_ID_MAX, #659 */
#include <cpu/pci_cfg.h>
#include <cpu/regs.h>		/* cpu_pause */
#include <device/pci.h>		/* PCI_VENDOR_ID, #598 */
#include <pmap/bootmem.h>
#include <pmap/layout.h>
#include <pmap/pmap.h>
#include <kern/misc_protos.h>
#include <sync/lock.h>		/* hw_lock: the command ring's own, #598 */

/* ------------------------------------------------------------------ */
/*  The table                                                           */
/* ------------------------------------------------------------------ */

struct ivrs_table {
	struct acpi_header	header;
	uint32_t		iv_info;
	uint64_t		reserved;
	/* IVHD and IVMD blocks follow */
} __attribute__((packed));

_Static_assert(sizeof(struct ivrs_table) == 48,
	       "the IVRS header is forty-eight bytes before its blocks");

/*
 * How wide a physical address is on this machine, out of IVinfo.
 *
 * ⚠️ This one field is checked by what it ANSWERS rather than by the
 * specification alone: a width read at the wrong offset comes out as zero or
 * as something absurd, and a plausible width is a strong statement that the
 * field is where this thinks it is.  It is the only field in this file read
 * from IVinfo, precisely because the rest of that word is a set of bits whose
 * positions moved between revisions of the document -- see the note on the
 * feature registers below.
 */
#define	IVINFO_PA_SIZE(w)	((unsigned)(((w) >> 8) & 0x7F))

struct ivrs_block {
	uint8_t		type;
	uint8_t		flags;
	uint16_t	length;
} __attribute__((packed));

/*
 * An engine.  Three type numbers for the same block, differing in what sits
 * between the fixed part and the device entries: type 0x10 has nothing there,
 * 0x11 and 0x40 carry a copy of the engine's feature register.
 *
 * 🔑 Which is why the device entries do not start at a constant offset, and
 * why getting that wrong would not be caught by a length check -- the block's
 * own length would still add up while every device in it was read out of the
 * feature words.
 */
#define	IVRS_IVHD_10		0x10
#define	IVRS_IVHD_11		0x11
#define	IVRS_IVHD_40		0x40

#define	IVHD_ENTRIES_10		24	/* no feature image  */
#define	IVHD_ENTRIES_11		40	/* two feature words */

struct ivhd_header {
	struct ivrs_block	block;
	uint16_t		device_id;	/* the engine's OWN pci bdf */
	uint16_t		cap_offset;	/* ... and its capability   */
	uint64_t		base;		/* its registers            */
	uint16_t		segment;
	uint16_t		info;
	uint32_t		attributes;
} __attribute__((packed));

_Static_assert(sizeof(struct ivhd_header) == IVHD_ENTRIES_10,
	       "an IVHD's fixed part is where its type-0x10 entries begin");

/*
 * Memory a device must go on reaching -- AMD's answer to Intel's RMRR.  Three
 * type numbers: for all devices, for one, and for a range.
 */
#define	IVRS_IVMD_ALL		0x20
#define	IVRS_IVMD_ONE		0x21
#define	IVRS_IVMD_RANGE		0x22

struct ivmd_header {
	struct ivrs_block	block;
	uint16_t		device_id;
	uint16_t		aux;
	uint16_t		segment;	/* types 21h and 22h, #610 */
	uint8_t			reserved[6];
	uint64_t		start;
	uint64_t		length;		/* bytes, not a limit */
} __attribute__((packed));

_Static_assert(sizeof(struct ivmd_header) == 32, "an IVMD is thirty-two bytes");

/* Table 113's flags. */
#define	IVMD_FLAG_READ		0x02u	/* IR */
#define	IVMD_FLAG_WRITE		0x04u	/* IW */
#define	IVMD_FLAG_EXCLUSION	0x08u	/* and the three others are ignored */

int iommu_amd_ivmd(const uint8_t *p, const uint8_t *end,
		   struct iommu_ivmd *out)
{
	const struct ivmd_header *m = (const void *)p;

	if (p + sizeof(*m) > end || m->block.length < sizeof(*m)
	    || p + m->block.length > end
	    || (m->block.type != IVRS_IVMD_ALL && m->block.type != IVRS_IVMD_ONE
		&& m->block.type != IVRS_IVMD_RANGE))
		return 0;

	/*
	 * ⚠️ AMD gives a LENGTH where Intel gives a limit, and <cpu/iommu.h>
	 * holds a limit.  Converted here rather than by making the description
	 * hold both, because a field that means two things depending on who
	 * filled it is a field every reader gets right once.
	 *
	 * A zero-length region would make the limit one below the base;
	 * recorded as base..base instead, so that a region nobody can map is
	 * still a region somebody can see.
	 */
	out->base = m->start;
	out->limit = m->length ? m->start + m->length - 1 : m->start;

	/*
	 * #610: "Type 20h: field reserved" of both the DeviceID and the
	 * segment, since it is for every device.
	 */
	out->every = m->block.type == IVRS_IVMD_ALL;
	out->segment = out->every ? 0 : m->segment;
	out->first = out->every ? 0 : m->device_id;
	out->last = out->every ? 0xFFFFu
		  : m->block.type == IVRS_IVMD_RANGE ? m->aux : m->device_id;

	out->access = 0;
	if (m->block.flags & (IVMD_FLAG_READ | IVMD_FLAG_EXCLUSION))
		out->access |= IOMMU_RESERVED_READ;
	if (m->block.flags & (IVMD_FLAG_WRITE | IVMD_FLAG_EXCLUSION))
		out->access |= IOMMU_RESERVED_WRITE;
	return 1;
}

/*
 * Device entries, Rev 3.11 §5.2.2.1, Table 103.  The top two bits of the type
 * byte give the length of types 00h-7Fh: 00b four bytes, 01b eight.  Types
 * 80h-FFh are "1xb, variable length", and the bits say nothing more of them --
 * each defined one carries its own length where its table puts it.  The only
 * one defined is F0h, a device named in ACPI by its HID (Table 110): twenty-two
 * bytes, then a UID whose length is at offset 21, and "if the UID field is not
 * present, the length of the ACPI HID device entry is 22 bytes".
 *
 * 🔴 THIS READ THE TOP BITS OF EVERY TYPE, and stepped a variable-length entry
 * as 16 or 32 bytes (#681).  pavillion's IVRS ends its type-40h block with
 * four F0h entries of 31 bytes, its UARTs, \_SB.FUR0 to FUR3: walked 32 bytes
 * at a time, the second entry's DeviceID was read as a type, a UID's "B" as an
 * alias select, and the ".F" after it as DeviceID 0x462E, which the boot
 * listed as 70:5.6 among the devices its engine covers -- and the walk still
 * came out at the block's end, 124 bytes either way, so "the walk consumed the
 * table exactly" said so by coincidence.
 *
 * ⚠️ So a variable-length type the specification does not define is not
 * stepped over at all: nothing in it says where it ends, and a guess would be
 * the defect above again.  It stops the walk, and the walk is inexact.
 */
#define	IVHD_ENTRY_FIXED_MAX	0x7F
#define	IVHD_DEV_ACPI_HID	0xF0
#define	IVHD_ACPI_HID_BASE	22	/* the entry without its UID      */
#define	IVHD_ACPI_HID_UID_LEN	21	/* where the UID's length is      */

/*
 * The length of the entry at `p', or zero where it cannot be stepped: a
 * variable-length type nobody defined, or an F0h whose fixed part runs past
 * `end' -- its length is one of the bytes that would be read past it.  The
 * caller has made sure of `p[0]'.
 */
static unsigned ivhd_entry_length(const uint8_t *p, const uint8_t *end)
{
	if (p[0] <= IVHD_ENTRY_FIXED_MAX)
		return 4u << (p[0] >> 6);
	if (p[0] != IVHD_DEV_ACPI_HID || p + IVHD_ACPI_HID_BASE > end)
		return 0;
	return IVHD_ACPI_HID_BASE + p[IVHD_ACPI_HID_UID_LEN];
}

#define	IVHD_DEV_PAD		0x00
#define	IVHD_DEV_ALL		0x01
#define	IVHD_DEV_SELECT		0x02
#define	IVHD_DEV_RANGE_START	0x03
#define	IVHD_DEV_RANGE_END	0x04
#define	IVHD_DEV_ALIAS_SELECT	0x42
#define	IVHD_DEV_ALIAS_RANGE	0x43
#define	IVHD_DEV_EXT_SELECT	0x46
#define	IVHD_DEV_EXT_RANGE	0x47
#define	IVHD_DEV_SPECIAL	0x48

#define	IVHD_SPECIAL_IOAPIC	1
#define	IVHD_SPECIAL_HPET	2

/* ------------------------------------------------------------------ */
/*  The silicon                                                         */
/* ------------------------------------------------------------------ */

/*
 * There is no version register here, and what stands in for one is better.
 *
 * The engine is itself a PCI function, and the IVHD names both its bus,
 * device and function AND the offset of its capability in that function's
 * configuration space.  That capability holds the engine's register base --
 * so the table and the silicon each state the same address independently, and
 * comparing them is a stronger check than any single register read: a
 * misparsed IVHD gets a wrong device, a wrong capability offset and a wrong
 * base, and all three would have to be wrong in the same direction to agree.
 *
 * ⚠️ And it fails SAFE.  If the capability layout below is not what this
 * thinks, the comparison fails and the engine is reported as not having
 * answered -- which is the honest outcome, and is what a guess must produce
 * when it is wrong rather than a number that looks read.
 */
#define	PCI_CAP_ID_AMD_IOMMU	0x0F
#define	AMD_CAP_BASE_LOW	0x04	/* bit 0 enables; base is bits 31:14 */
#define	AMD_CAP_BASE_HIGH	0x08
#define	AMD_CAP_ENABLE		0x1u	/* RW1S, reset 0b, Capability Offset 04h */

/* #681: each engine's capability Enable bit, as found, for the boot to say. */
static uint8_t	amd_cap_enabled[IOMMU_MAX_UNITS];

/* #684: each engine's HATDis, from its IVHD: it remaps and translates nothing. */
static uint8_t	amd_hat_disabled[IOMMU_MAX_UNITS];

int iommu_amd_hat_disabled(unsigned unit)
{
	return unit < IOMMU_MAX_UNITS && amd_hat_disabled[unit];
}

int iommu_amd_cap_enabled(unsigned unit)
{
	return unit < IOMMU_MAX_UNITS && amd_cap_enabled[unit];
}

int iommu_amd_registers_answer(uint64_t control, uint64_t features)
{
	return control != ~0ULL && features != ~0ULL;
}

/*
 * ── The engine's own registers ────────────────────────────────────────
 *
 * Field positions from AMD I/O Virtualization Technology (IOMMU)
 * Specification, 48882-PUB Rev 3.11, Apr 2026 -- MMIO Offset 0030h and MMIO
 * Offset 0018h.
 *
 * 🔴 THE REVISION IS PART OF THE CITATION, AND NOT AS BOOKKEEPING.  Rev 2.62
 * (Feb 2015) calls bits 2 and 5 of this register Reserved.  Rev 3.11 calls bit
 * 2 XTSup and bit 5 GAPPISup, and the real AMD machine this was written on has
 * bit 2 SET -- so a decode written from the older document would have reported
 * "no x2APIC support" on hardware that has it, silently and forever.  A
 * specification is a moving object and a register is not.
 *
 * ⚠️ The document itself is not in this tree: it is AMD's, distributed under
 * its own agreement.  What is here is the citation and the field positions,
 * which are facts about the silicon.
 */
#define	AMD_REG_CONTROL		0x18
#define	AMD_REG_EXT_FEATURE	0x30

/* MMIO Offset 0030h, IOMMU Extended Feature Register, bits 15:0. */
#define	AMD_EFR_PREFSUP(e)	(((e) >> 0) & 1)	/* PREFETCH command   */
#define	AMD_EFR_PPRSUP(e)	(((e) >> 1) & 1)	/* peripheral page rq */
#define	AMD_EFR_XTSUP(e)	(((e) >> 2) & 1)	/* x2APIC in the IRT  */
#define	AMD_EFR_NXSUP(e)	(((e) >> 3) & 1)
#define	AMD_EFR_GTSUP(e)	(((e) >> 4) & 1)	/* guest translation  */
#define	AMD_EFR_IASUP(e)	(((e) >> 6) & 1)	/* INVALIDATE_ALL     */
#define	AMD_EFR_GASUP(e)	(((e) >> 7) & 1)	/* guest virtual APIC */
#define	AMD_EFR_HESUP(e)	(((e) >> 8) & 1)	/* hardware error regs*/
#define	AMD_EFR_PCSUP(e)	(((e) >> 9) & 1)	/* perf counters      */

/*
 * HATS, bits 11:10 -- the deepest host page table this engine will walk.
 *
 *	00b = 4 levels   01b = 5 levels   10b = 6 levels   11b = Reserved
 *
 * 🔑 It is a MAXIMUM and not a fixed depth: DTE[Mode] selects 1 through 6 per
 * device, and 000b means translation disabled altogether.  Which is why stage
 * 2's identity domain needs no page table on this vendor at all -- the
 * passthrough is a mode, not an identity mapping somebody has to build.
 *
 * ⚠️ The reserved encoding is REFUSED rather than clamped.  A newer engine
 * that reports 11b means something this file has not read about, and answering
 * "4 levels" to that would be inventing the safest-looking number.
 */
#define	AMD_EFR_HATS(e)		(((e) >> 10) & 3)
#define	AMD_EFR_GATS(e)		(((e) >> 12) & 3)	/* same encoding, guest */

/*
 * MMIO Offset 0018h[Coherent], bit 10.
 *
 * ⚠️ NOT the same kind of thing as Intel's ECAP[C], and the description holds
 * both in one field, so the difference is stated here rather than lost.  Intel
 * reports a CAPABILITY -- whether the engine's page walks snoop the caches.
 * AMD's is a CONTROL, read/write, reset to 1, and it covers the engine's reads
 * of the DEVICE TABLE.  So a zero here does not mean the hardware cannot
 * snoop; it means somebody turned it off, and the tables this kernel writes
 * would have to be flushed before the engine is told about them.
 */
#define	AMD_CONTROL_COHERENT(c)	(((c) >> 10) & 1)

/*
 * ── #598's C7 on this vendor: the device table, and only it ──────────
 *
 * Page walks follow a DTE's SD, which no entry this kernel writes sets, and
 * the interrupt tables and the command buffer are always coherent (§2.2.5).
 * What the control register's Coherent bit decides is whether the engine
 * snoops its reads of the DEVICE TABLE, and the IVHD recommends a value for
 * it: Table 92, flag bit 5, "The recommended value is 1b".  QEMU's IVHD sets
 * HtTunEn, IotlbSup, PrefSup and PPRSup, and not this.  So the bit is set as
 * recommended, and a device table read without snooping has every line this
 * kernel writes into it flushed before the engine is told.
 */
#define	AMD_CTL_COHERENT	(1ULL << 10)
#define	IVHD_FLAG_COHERENT	(1u << 5)

static uint8_t	amd_devtab_snooped[IOMMU_MAX_UNITS];	/* as recommended */

/* #611: and every flag of the IVHD, the Control word's recommendations. */
static uint8_t	amd_ivhd_flags[IOMMU_MAX_UNITS];

int iommu_amd_devtab_snooped(unsigned unit)
{
	return unit < IOMMU_MAX_UNITS && amd_devtab_snooped[unit];
}

int iommu_amd_devtab_uncached(void)
{
	if (iommu_vendor() != IOMMU_AMD)
		return 0;
	for (unsigned i = 0; i < iommu_unit_count(); i++)
		if (iommu_unit(i)->answered && !iommu_amd_devtab_snooped(i))
			return 1;
	return 0;
}

static int is_ivhd(uint8_t type)
{
	return type == IVRS_IVHD_10 || type == IVRS_IVHD_11
	    || type == IVRS_IVHD_40;
}

/*
 * The highest IVHD type in the table that describes the engine at `base'.
 *
 * 🔴 AN IVRS DESCRIBES ONE ENGINE SEVERAL TIMES.  The types are not different
 * engines and not variants of one: they are the same physical unit written out
 * again for a reader of a different vintage, and an operating system is meant
 * to take the highest it understands and ignore the rest.
 *
 * Reading them as separate units is not a cosmetic error.  QEMU's amd-iommu
 * emits two, and this file reported two engines at 0xfed80000 with identical
 * scopes and identical feature words -- which is arithmetically impossible,
 * two engines cannot share an address, and is exactly how the mistake
 * announced itself.  Downstream it would have been worse than a wrong count:
 * stage 3 programs each unit, and programming one engine twice through two
 * descriptions of it is a machine whose second write undoes the first.
 *
 * ⚠️ Highest rather than first, and that is not a preference.  Type 0x10
 * carries no copy of the engine's feature register and 0x11 and 0x40 do, so
 * "the first one" would be the description with the least in it -- and the
 * loss would only surface at stage 2, in a field that was simply absent.
 * Choosing here costs a second pass over bytes already in the direct map.
 */
static uint8_t highest_type_for(const uint8_t *from, const uint8_t *end,
				uint64_t base)
{
	uint8_t best = 0;

	while (from + sizeof(struct ivrs_block) <= end) {
		const struct ivrs_block *b = (const struct ivrs_block *)from;
		const struct ivhd_header *h = (const struct ivhd_header *)from;

		if (b->length < sizeof(*b) || from + b->length > end)
			break;

		if (is_ivhd(b->type) && b->length >= sizeof(*h)
		    && h->base == base && b->type > best)
			best = b->type;

		from += b->length;
	}

	return best;
}

/*
 * The feature register, turned into the four things the description holds.
 *
 * Pure, and separate from the reading, so it can be checked without an AMD
 * machine -- see <cpu/iommu_backend.h>.
 */
void iommu_amd_decode(uint64_t efr, uint64_t control, int hat_disabled,
		      unsigned *address_bits, uint32_t *page_levels,
		      int *interrupt_remapping, int *coherent)
{
	unsigned hats = AMD_EFR_HATS(efr);
	unsigned deepest;

	/*
	 * #684: an engine whose IVHD says HATDis translates nothing -- "Host
	 * Address Translation is not supported.  Value in MMIO Offset
	 * 0030h[HATS] is not meaningful" (Rev 3.11 Table 98) -- and remaps
	 * interrupts as any engine does.  QEMU's dma-translation=off makes
	 * exactly that engine, HATS 11b and HATDis in its IVHD, and this read
	 * HATS 11b alone as a refusal of everything, remapping included: that
	 * then refused the one thing the engine was built to do.  "For hardware
	 * implementations of the IOMMU, this bit must be 0b."
	 */
	if (hat_disabled) {
		*address_bits = 0;
		*page_levels = 0;
		*interrupt_remapping = 1;
		*coherent = AMD_CONTROL_COHERENT(control);
		return;
	}

	/*
	 * 11b is reserved.  Refused, which the caller reads as "the register
	 * said something this could not read" -- a width of zero is not a
	 * width.
	 */
	if (hats == 3) {
		*address_bits = 0;
		*page_levels = 0;
		*interrupt_remapping = 0;
		*coherent = 0;
		return;
	}

	deepest = 4 + hats;			/* 00b->4, 01b->5, 10b->6 */

	/*
	 * Every depth up to the maximum, because DTE[Mode] chooses one per
	 * device and any value from 1 to the limit is legal.  Intel's SAGAW
	 * names a set instead of a ceiling, which is why the description holds
	 * a bitmask and not a number: the two vendors answer different
	 * questions and the mask is what both can say.
	 */
	*page_levels = 0;
	for (unsigned l = 1; l <= deepest; l++)
		*page_levels |= 1u << l;

	/*
	 * The device virtual address space each depth reaches, from the
	 * DTE[Mode] table: four levels is 48 bits, five is 57, six is 64.
	 */
	*address_bits = deepest == 6 ? 64u : (deepest == 5 ? 57u : 48u);

	/*
	 * 🔑 Always, on this vendor, and it is not an assumption.  An AMD-Vi
	 * engine has an interrupt remapping table architecturally -- every DTE
	 * carries an interrupt table root pointer -- which is why the register
	 * has no bit for "is there one" and has one for whether that table can
	 * hold x2APIC destinations.  XTSup is the refinement, not the switch.
	 */
	*interrupt_remapping = 1;

	*coherent = AMD_CONTROL_COHERENT(control);
}

/*
 * What remapping interrupts would need from this engine (#598).
 *
 * 🔑 Forgetting an entry is a command, and not an optional one.
 * INVALIDATE_INTERRUPT_TABLE (Rev 3.11 §2.4.5) is stated with no condition,
 * where the PREFETCH command beside it is "when supported" by a feature bit --
 * so every engine that has a command buffer, which is every engine, takes it.
 *
 * ⚠️ And nothing here can say "required".  Every field of the feature register
 * (MMIO 0030h) is a support bit, so there is no counterpart to Intel's IRREQ
 * or EIMER to read -- zero is what the register says, not a default.
 *
 * #659: x2APIC ids take XTSup AND GASup.  "In systems with x2APIC enabled,
 * software must set MMIO 0x18[XTEn]=1 and MMIO 0x18[GAEn]=1", for the 128-bit
 * entry whose destination has 32 bits (Rev 3.11 §2.2.5.3), and GAEn is one of
 * the control bits whose "writes ... are ignored when MMIO Offset 0030h[GASup]
 * = 0" (MMIO 0018h, bit 17).  An engine with XTSup alone would take XTEn and
 * keep reading four-byte entries with eight bits of destination.
 */
void iommu_amd_interrupt_decode(uint64_t efr,
				struct iommu_interrupt_caps *out)
{
	out->can_forget = 1;
	out->x2apic = (int)(AMD_EFR_XTSUP(efr) && AMD_EFR_GASUP(efr));
	out->required = 0;
	out->x2apic_required = 0;
}

/*
 * ── The device table entry, which is stage 2's first structure ────────
 *
 * 32 bytes per device id, from Table 7 of Rev 3.11.  Only the fields a
 * pass-through or a blocked entry needs are named; the rest stay zero and are
 * reserved or belong to features this kernel does not use yet.
 *
 * 🔴 A ZEROED DEVICE TABLE IS NOT A CLOSED DOOR.  V=0 means "all addresses are
 * forwarded without translation; individual control fields are ignored" -- so
 * an entry nobody filled in is a device with unrestricted access to memory,
 * which is precisely today's behaviour and precisely what stage 3 exists to
 * end.  Blocking takes MORE bits than allowing: V=1, TV=1, and both permission
 * bits CLEAR.  Getting that backwards produces a table that looks configured
 * and enforces nothing.
 */
#define	AMD_DTE_V		(1ULL << 0)	/* the entry is valid       */
#define	AMD_DTE_TV		(1ULL << 1)	/* ... and so is its mode   */
#define	AMD_DTE_MODE_SHIFT	9		/* 000b = translation off   */
#define	AMD_DTE_IR		(1ULL << 61)	/* reads permitted          */
#define	AMD_DTE_IW		(1ULL << 62)	/* writes permitted         */
#define	AMD_DTE_ROOT_MASK	0x000FFFFFFFFFF000ULL	/* bits 51:12       */
/* DomainID is bits 79:64, which is the low sixteen bits of the second word. */

/*
 * Pass-through: the device reaches memory exactly as it does today, but
 * through an entry the kernel wrote and can change.
 *
 * 🔑 Mode 000b with V and TV SET, rather than the simpler V=0.  Both forward
 * the address untranslated; only this one goes through the permission bits and
 * carries a domain id, so it is the entry stage 3 narrows rather than a
 * different entry stage 3 would have to replace.  Behaviourally identical to
 * today and structurally one step from the answer, which is what #432's stage
 * 2 asks for.
 */
void iommu_amd_dte_passthrough(uint16_t domain, uint64_t out[4])
{
	out[0] = AMD_DTE_V | AMD_DTE_TV | (0ULL << AMD_DTE_MODE_SHIFT)
	       | AMD_DTE_IR | AMD_DTE_IW;
	out[1] = domain;
	out[2] = 0;
	out[3] = 0;
}

/*
 * ── Stage 3c: one device, translating through a table of its own ─────
 *
 * Rev 3.11 Table 7.  Mode is the DEPTH of the page table, stated directly:
 * 001b is one level, 100b is four, and 000b is the translation-disabled case
 * the pass-through entry above uses.  Where Intel encodes an address width and
 * leaves the depth implied, this names the depth and leaves the width implied
 * -- the same asymmetry as the page-table entries, one level up.
 *
 * ⚠️ 111b is reserved AND REPORTED: "Mode=111b is reported as an event when
 * V=1 and TV=1."  So a depth this kernel could not encode does not fail
 * quietly here; it arrives in the event log, which is stage 3e's subject.
 *
 * ⚠️ The root pointer is IGNORED when Mode is 000b, which is why the
 * pass-through entry can leave it zero and why this one cannot be written by
 * adding a pointer to that one.
 */
void iommu_amd_dte_domain(uint16_t domain, unsigned levels, uint64_t root_pa,
			  uint64_t out[4])
{
	out[0] = AMD_DTE_V | AMD_DTE_TV
	       | ((uint64_t)(levels & 7u) << AMD_DTE_MODE_SHIFT)
	       | (root_pa & AMD_DTE_ROOT_MASK)
	       | AMD_DTE_IR | AMD_DTE_IW;
	out[1] = domain;
	out[2] = 0;
	out[3] = 0;
}

/*
 * Blocked: the device is described, and allowed nothing -- a table with nothing
 * in it, and neither permission bit besides, which every walk ANDs in (#610,
 * iommu_backend.h).  Three levels, which every engine that translates walks:
 * HATS counts from four.
 *
 * ⚠️ Not the same as an empty entry, and that is the whole point of having
 * this beside the one above.
 */
#define	AMD_BLOCKED_LEVELS	3u

void iommu_amd_dte_blocked(uint64_t empty_pa, uint64_t out[4])
{
	out[0] = AMD_DTE_V | AMD_DTE_TV
	       | ((uint64_t)AMD_BLOCKED_LEVELS << AMD_DTE_MODE_SHIFT)
	       | (empty_pa & AMD_DTE_ROOT_MASK);
	out[1] = IOMMU_AMD_DOMAIN_CLOSED;
	out[2] = 0;
	out[3] = 0;
}

/*
 * ── Stage 2a: the device table, built and read back ──────────────────
 *
 * One entry per 16-bit device id: 65536 entries of 32 bytes, two megabytes,
 * which is the whole of what the Device Table Base register can describe and
 * the whole of what this machine's own IVRS needs -- its device entries name
 * ranges reaching ff:1f.7.
 *
 * 🔴 EVERY ENTRY IS WRITTEN, and the allocator's zeroing is not allowed to
 * mean anything.  An all-zero entry has V=0, which forwards without
 * translation; a table that was merely allocated is a table that permits
 * everything, and it would look identical to one that had been configured.
 */
#define	AMD_DEVICE_IDS		65536u
#define	AMD_DTE_WORDS		4u		/* 32 bytes */
#define	AMD_DEVICE_TABLE_FRAMES	((AMD_DEVICE_IDS * AMD_DTE_WORDS * 8u) / 4096u)

_Static_assert(AMD_DEVICE_TABLE_FRAMES == 512,
	       "the device table is two megabytes, which is its architectural maximum");

/* Entries [first, first + count) of a device table written: out of the caches. */
static void amd_devtab_written(volatile uint64_t *dt, unsigned first,
			       unsigned count)
{
	uintptr_t at, end;

	if (!iommu_amd_devtab_uncached())
		return;
	at = (uintptr_t)&dt[(uint64_t)first * AMD_DTE_WORDS] & ~(uintptr_t)63;
	end = (uintptr_t)&dt[(uint64_t)(first + count) * AMD_DTE_WORDS];
	for (; at < end; at += 64u)
		iommu_flush_line((const volatile void *)at);
}

/* #610: the table of a device that reaches nothing: one page, and no entry. */
static uint64_t	amd_empty_table;

int iommu_amd_build(void)
{
	uint64_t table, command, event, empty;
	volatile uint64_t *dt, *none;
	uint64_t want[AMD_DTE_WORDS];
	unsigned written = 0;

	table = boot_frames_alloc(AMD_DEVICE_TABLE_FRAMES);
	if (table == 0)
		return 0;

	/*
	 * The command buffer and the event log, one frame each, which is the
	 * smallest either may be.  Allocated here rather than in stage 2b
	 * because an engine cannot be enabled without them and finding that
	 * out with translation half on is not a discovery anyone wants.
	 *
	 * #599: one event log PER UNIT, frames side by side.  Every unit was
	 * pointed at the same frame, and two engines writing one ring each
	 * overwrite the other's entries and move a head the other does not
	 * own.  Units numbered 1 and above have never run: QEMU refuses a
	 * second vIOMMU.
	 *
	 * #611: and one command ring per unit, for the same reason the other
	 * way round: two engines reading one ring, each with its own head and
	 * tail, execute each other's commands -- or skip them -- and the only
	 * thing that kept it working was that every command completed before
	 * another unit was touched, under one lock.  Unit i's ring is
	 * iommu_amd_command_ring(command, i).
	 */
	command = boot_frames_alloc(iommu_unit_count() ? iommu_unit_count() : 1);
	event = boot_frames_alloc(iommu_unit_count() ? iommu_unit_count() : 1);
	empty = boot_frames_alloc(1);
	if (command == 0 || event == 0 || empty == 0)
		return 0;

	none = (volatile uint64_t *)(uintptr_t)phys_to_direct(empty);
	for (unsigned i = 0; i < 512; i++)
		none[i] = 0;
	for (unsigned i = 0; i < 512; i++)
		if (none[i] != 0)
			return 0;
	iommu_table_frame_written(empty);		/* C7 */
	amd_empty_table = empty;

	dt = (volatile uint64_t *)(uintptr_t)phys_to_direct(table);
	iommu_amd_dte_passthrough(IOMMU_DOMAIN_PASSTHROUGH, want);

	for (unsigned i = 0; i < AMD_DEVICE_IDS; i++) {
		dt[i * AMD_DTE_WORDS + 0] = want[0];
		dt[i * AMD_DTE_WORDS + 1] = want[1];
		dt[i * AMD_DTE_WORDS + 2] = want[2];
		dt[i * AMD_DTE_WORDS + 3] = want[3];
		written++;
	}

	/*
	 * ⚠️ ALL of them read back, not a sample.  A sample is exactly the
	 * check that misses the one entry a loop got wrong, and these are
	 * written once and read only by hardware -- there is no later moment
	 * when a wrong one produces a wrong answer instead of an unpoliced
	 * device.
	 */
	for (unsigned i = 0; i < AMD_DEVICE_IDS; i++)
		if (dt[i * AMD_DTE_WORDS + 0] != want[0]
		    || dt[i * AMD_DTE_WORDS + 1] != want[1]
		    || dt[i * AMD_DTE_WORDS + 2] != want[2]
		    || dt[i * AMD_DTE_WORDS + 3] != want[3])
			return 0;
	amd_devtab_written(dt, 0, AMD_DEVICE_IDS);	/* C7 */

	iommu_record_tables(table, (uint64_t)AMD_DEVICE_TABLE_FRAMES * 4096u,
			    command, event, written, 0,
			    AMD_DEVICE_TABLE_FRAMES + 1u +
			    2u * (iommu_unit_count() ? iommu_unit_count() : 1));
	return 1;
}

/*
 * ── Stage 2b: point the engine at the table and let it run ───────────
 *
 * Rev 3.11, MMIO Offsets 0000h, 0008h, 0010h and 0018h.  The bases carry the
 * physical address in bits 51:12 and their own length beside it: the device
 * table as (n+1) 4-Kbyte pages in bits 8:0, the two buffers as a power of two
 * in bits 59:56, where 1000b is the 256-entry minimum and anything smaller is
 * reserved.
 */
#define	AMD_REG_DEVTAB		0x00
#define	AMD_REG_CMDBUF		0x08
#define	AMD_REG_EVTLOG		0x10
#define	AMD_REG_CMDBUF_HEAD	0x2000
#define	AMD_REG_CMDBUF_TAIL	0x2008

#define	AMD_BASE_MASK		0x000FFFFFFFFFF000ULL
#define	AMD_BUFLEN_256		(8ULL << 56)	/* 4 Kbytes, the minimum */

/*
 * What AMD_BUFLEN_256 means in bytes, which the drain has to know to wrap.
 *
 * 🔑 One constant and not two, because the length is written into a register
 * as a power-of-two CODE and read back by the reader as a MODULUS -- two
 * spellings of one fact, and the kind that gets changed in one place.
 */
#define	AMD_EVENT_LOG_BYTES	4096u

#define	AMD_CTL_IOMMU_EN	(1ULL << 0)
#define	AMD_CTL_EVENTLOG_EN	(1ULL << 2)
#define	AMD_CTL_CMDBUF_EN	(1ULL << 12)
#define	AMD_CTL_GA_EN		(1ULL << 17)	/* #659: 128-bit entries */
#define	AMD_CTL_XT_EN		(1ULL << 50)	/* #659: 32-bit ids in them */

/*
 * #611: the rest of MMIO Offset 0018h that enable decides by name, and the
 * IVHD flags that recommend four of them (Tables 92, 98 and 101, the same bits
 * in all three types: "Recommended setting for ... to system software").
 */
#define	AMD_CTL_HT_TUN_EN	(1ULL << 1)
#define	AMD_CTL_PASS_PW		(1ULL << 8)
#define	AMD_CTL_RES_PASS_PW	(1ULL << 9)
#define	AMD_CTL_ISOC		(1ULL << 11)
#define	AMD_CTL_SMIF_EN		(1ULL << 22)
#define	AMD_CTL_SLF_WB_DIS	(1ULL << 23)
#define	AMD_CTL_SMIF_LOG_EN	(1ULL << 24)
#define	AMD_CTL_BLK_STOP_MRK_EN	(1ULL << 41)

#define	IVHD_FLAG_HT_TUN_EN	(1u << 0)
#define	IVHD_FLAG_PASS_PW	(1u << 1)
#define	IVHD_FLAG_RES_PASS_PW	(1u << 2)
#define	IVHD_FLAG_ISOC		(1u << 3)

/*
 * MMIO Offset 2020h.  Here rather than beside the event log's drain, because
 * the enable now reads it first (#611).
 */
#define	AMD_REG_STATUS		0x2020
#define	AMD_STATUS_EVT_RUN	(1ULL << 3)	/* RO: events are being logged */
#define	AMD_STATUS_CMDBUF_RUN	(1ULL << 4)	/* RO: commands are fetched */

uint64_t iommu_amd_control_word(uint64_t found, uint8_t ivhd_flags, int x2apic)
{
	uint64_t c;

	/*
	 * Kept as the firmware left them, and only these: the SMI filter's
	 * two, its policy for the system management mode and not this
	 * kernel's to undo (§2.1.5.1); BlkStopMrkEn, set at reset where the
	 * engine has the feature and reserved where it has not -- so the
	 * value found is the right one either way; and SlfWBdis, which Rev
	 * 3.11 names and does not describe.
	 */
	c = found & (AMD_CTL_SMIF_EN | AMD_CTL_SMIF_LOG_EN
		     | AMD_CTL_BLK_STOP_MRK_EN | AMD_CTL_SLF_WB_DIS);

	/* As the engine's own IVHD recommends. */
	if (ivhd_flags & IVHD_FLAG_HT_TUN_EN)
		c |= AMD_CTL_HT_TUN_EN;
	if (ivhd_flags & IVHD_FLAG_PASS_PW)
		c |= AMD_CTL_PASS_PW;
	if (ivhd_flags & IVHD_FLAG_RES_PASS_PW)
		c |= AMD_CTL_RES_PASS_PW;
	if (ivhd_flags & IVHD_FLAG_ISOC)
		c |= AMD_CTL_ISOC;
	if (ivhd_flags & IVHD_FLAG_COHERENT)		/* C7 */
		c |= AMD_CTL_COHERENT;

	/* What this kernel runs: the command ring and the event log. */
	c |= AMD_CTL_CMDBUF_EN | AMD_CTL_EVENTLOG_EN;

	/* #659: x2APIC ids in 128-bit entries -- GAEn and XTEn together. */
	if (x2apic)
		c |= AMD_CTL_GA_EN | AMD_CTL_XT_EN;

	/*
	 * Everything else is zero, decided and not inherited.  No interrupt
	 * of the engine's own -- EventIntEn, ComWaitIntEn, PprIntEn, GAIntEn,
	 * IntCapXTEn: this kernel polls.  No peripheral page requests, guest
	 * translation, guest APIC log or mode, vIOMMU, hardware A/D updates,
	 * MARC or tiered memory migration, none of which it handles.  One
	 * event log and one device table: DualEventLogEn and DevTblSegEn
	 * clear, since a segmented table would have its other segments read
	 * through base registers nobody wrote.  NumIntRemapMode 00b, 512
	 * interrupts a function, which the tables built here never exceed;
	 * IRTCacheDis clear, the interrupt tables being invalidated as they
	 * change; InvTimeOut 000b.  IommuEn is the caller's, and last.
	 */
	return c;
}

/*
 * #611: wait for the engine to stop fetching commands and logging events, once
 * CmdBufEn and EventLogEn are clear -- §2.4: "CmdBufRun must be 0b to modify
 * the command buffer registers properly", and of the event log "If EventLen or
 * EventBase is changed while EventLogRun = 1, the IOMMU behavior is
 * undefined".  Bounded: an engine that does not stop is refused.
 */
static int amd_engine_stopped(volatile uint8_t *regs)
{
	for (unsigned spin = 0; spin < 10000000u; spin++) {
		uint64_t status = *(volatile uint64_t *)(regs + AMD_REG_STATUS);

		if (!(status & (AMD_STATUS_CMDBUF_RUN | AMD_STATUS_EVT_RUN)))
			return 1;
		cpu_pause();
	}
	return 0;
}

static int amd_ir_x2apic(void);
static int amd_invalidate_all(unsigned unit, volatile uint8_t *regs,
			      const struct iommu_tables *t);	/* #611 */

/*
 * 🔴 OFF AGAIN, every engine up to `last', when one is refused (#659).  A
 * refusal that left IommuEn set left the engine translating and remapping
 * through tables the kernel then counts as not in use: every device
 * interrupt the boot routes in the old format target-aborted by entries it
 * believes are not there.  And the engines turned on before it would keep
 * entries of a size it may not share -- "Software must program all IOMMUs in
 * a system to use the same size of IRTE" (Rev 3.11 §2.2.5.2).
 */
static void amd_engines_off(unsigned last)
{
	for (unsigned j = 0; j <= last && j < iommu_unit_count(); j++) {
		const struct iommu_unit *u = iommu_unit(j);
		volatile uint8_t *regs =
			(volatile uint8_t *)(uintptr_t)u->register_va;

		if (regs == 0)
			continue;
		*(volatile uint64_t *)(regs + AMD_REG_CONTROL) =
			*(volatile uint64_t *)(regs + AMD_REG_CONTROL)
			& ~AMD_CTL_IOMMU_EN;
	}
}

int iommu_amd_enable(void)
{
	const struct iommu_tables *t = iommu_tables();
	unsigned enabled = 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs;
		uint64_t control;

		if (!u->answered || u->register_va == 0) {
			amd_engines_off(i);
			return 0;
		}

		regs = (volatile uint8_t *)(uintptr_t)u->register_va;

		/*
		 * 🔴 OFF FIRST, and not as ceremony.  Firmware may have left
		 * this engine translating for its own devices, with its own
		 * device table and its own caches -- and pointing a running
		 * engine at a new table is asking it to use one description
		 * while remembering another.  On QEMU it is always off; on the
		 * machine this was written on the firmware runs it.
		 */
		control = *(volatile uint64_t *)(regs + AMD_REG_CONTROL);

		/*
		 * #611: and the command ring and the event log off with it,
		 * and stopped, before their registers are written.  This
		 * cleared IommuEn alone and rewrote the bases under a
		 * CmdBufEn and an EventLogEn a firmware may have left on --
		 * "If EventLen or EventBase is changed while EventLogRun = 1,
		 * the IOMMU behavior is undefined" (MMIO Offset 0010h).
		 */
		*(volatile uint64_t *)(regs + AMD_REG_CONTROL) = control
			& ~(AMD_CTL_IOMMU_EN | AMD_CTL_CMDBUF_EN
			    | AMD_CTL_EVENTLOG_EN);
		if (!amd_engine_stopped(regs)) {
			amd_engines_off(i);
			return 0;
		}

		*(volatile uint64_t *)(regs + AMD_REG_DEVTAB) =
			(t->root & AMD_BASE_MASK)
			| ((t->root_bytes / 4096u) - 1u);

		*(volatile uint64_t *)(regs + AMD_REG_CMDBUF) =
			(iommu_amd_command_ring(t->command, i) & AMD_BASE_MASK)
			| AMD_BUFLEN_256;			/* #611 */
		*(volatile uint64_t *)(regs + AMD_REG_EVTLOG) =
			((t->event + (uint64_t)i * AMD_EVENT_LOG_BYTES)
			 & AMD_BASE_MASK) | AMD_BUFLEN_256;	/* #599 */

		/*
		 * The ring pointers, written rather than trusted.  They reset
		 * to zero and writing the base is documented to reset them,
		 * but "documented to reset" and "observed to be zero" are two
		 * different statements and only one of them costs two stores.
		 */
		*(volatile uint64_t *)(regs + AMD_REG_CMDBUF_HEAD) = 0;
		*(volatile uint64_t *)(regs + AMD_REG_CMDBUF_TAIL) = 0;

		/*
		 * ⚠️ The buffers BEFORE the engine.  An engine enabled without
		 * an event log has nowhere to report the first thing that goes
		 * wrong, which is precisely the moment one wants it -- and
		 * #432 asks for a blocked DMA to be diagnosable rather than
		 * silent.
		 *
		 * #611: and the whole word decided, by iommu_amd_control_word():
		 * this kept every bit a firmware had set but the six it named,
		 * the engine's own interrupt enables, its logs and its device
		 * table segmentation among them.  #659's two are in it: x2APIC
		 * mode "must set MMIO 0x18[XTEn]=1 and MMIO 0x18[GAEn]=1"
		 * (Rev 3.11 §2.2.5.3), GAEn for the 128-bit entry the tables
		 * were built with, XTEn for its 32-bit destination, and
		 * IntCapXTEn not, the engine's own interrupts being none this
		 * kernel asks for.
		 */
		control = iommu_amd_control_word(control, amd_ivhd_flags[i],
						 amd_ir_x2apic());
		*(volatile uint64_t *)(regs + AMD_REG_CONTROL) = control;

		control |= AMD_CTL_IOMMU_EN;
		*(volatile uint64_t *)(regs + AMD_REG_CONTROL) = control;

		/*
		 * Read back, because a write that was accepted and ignored is
		 * the failure this cannot afford to call success.  A device
		 * table meant to be snooped that is not would be read stale:
		 * nothing was flushed for it.  GAEn is a bit whose writes are
		 * ignored without GASup (#659): 128-bit entries read as four
		 * four-byte ones would be entries nobody wrote.  A refusal
		 * turns this engine off again, and every one before it.
		 */
		control = *(volatile uint64_t *)(regs + AMD_REG_CONTROL);
		if (!(control & AMD_CTL_IOMMU_EN)
		    || (amd_ir_x2apic()
			&& (control & (AMD_CTL_GA_EN | AMD_CTL_XT_EN))
			   != (AMD_CTL_GA_EN | AMD_CTL_XT_EN))
		    || (iommu_amd_devtab_snooped(i)
			&& !(control & AMD_CTL_COHERENT))) {
			amd_engines_off(i);
			return 0;
		}

		/*
		 * #611: and every cache the engine may hold from a firmware's
		 * run, right after IommuEn -- before it, the engine reads no
		 * commands ("When disabled, the IOMMU reads no commands",
		 * MMIO Offset 0018h) -- and before anything is remapped or
		 * translated through the tables.  This invalidated nothing.
		 */
		if (!amd_invalidate_all(i, regs, t)) {
			amd_engines_off(i);
			return 0;
		}

		enabled++;
	}

	return enabled > 0;
}

/*
 * ── Stage 3: the page table itself ───────────────────────────────────
 *
 * Tables 17 and 18 of Rev 3.11.  Present in bit 0, the address in 51:12,
 * read and write permission in 61 and 62 -- and, in bits 11:9, the thing that
 * makes this NOT the processor's page table wearing different names:
 *
 *	Next Level.  Every entry says what LEVEL the table it points at is,
 *	so a directory may point two levels down and the walker skips the
 *	steps between.  000b and 111b mean the entry is a translation rather
 *	than a directory.
 *
 * 🔑 Intel's second-stage entries carry no such field: there the level is the
 * depth you reached it at.  So a builder that treated the two as one format
 * with different bit positions would produce an AMD table whose every
 * directory claimed to point at a translation.
 *
 * ⚠️ Permission is ANDed down the walk, and skipped levels count as ones.  A
 * directory with IR and IW clear therefore blocks its whole subtree, which is
 * how a range is denied without unmapping it -- and a directory built without
 * them set permits nothing, which is the mistake that looks like a table that
 * simply does not work.
 */
#define	AMD_PT_PR		(1ULL << 0)
#define	AMD_PT_NEXT_SHIFT	9
#define	AMD_PT_ADDR_MASK	0x000FFFFFFFFFF000ULL
#define	AMD_PT_IR		(1ULL << 61)
#define	AMD_PT_IW		(1ULL << 62)

#define	AMD_PT_NEXT_TRANSLATION	0ULL	/* 000b: this entry IS the mapping */

/* One 4-Kbyte page, with the permissions the caller asks for. */
uint64_t iommu_amd_pte(uint64_t pa, int read, int write)
{
	return AMD_PT_PR
	     | (pa & AMD_PT_ADDR_MASK)
	     | (AMD_PT_NEXT_TRANSLATION << AMD_PT_NEXT_SHIFT)
	     | (read ? AMD_PT_IR : 0)
	     | (write ? AMD_PT_IW : 0);
}

/*
 * A directory pointing at a table of level `next_level'.
 *
 * ⚠️ Always permissive.  The permissions that matter are the leaf's and the
 * DTE's; a directory that withheld them would silently narrow everything below
 * it, and the place to deny a range is the range, not the road to it.
 */
uint64_t iommu_amd_pde(uint64_t next_table_pa, unsigned next_level)
{
	return AMD_PT_PR
	     | (next_table_pa & AMD_PT_ADDR_MASK)
	     | ((uint64_t)(next_level & 7u) << AMD_PT_NEXT_SHIFT)
	     | AMD_PT_IR | AMD_PT_IW;
}

/*
 * ── Stage 3b: the same entry, read the way the engine reads it ───────
 *
 * Rev 3.11 §2.2.3, and every refusal below is a sentence from it rather than a
 * precaution:
 *
 *	"A page translation entry is a page table entry with the Next Level
 *	 field set to 0h or 7h.  A page directory entry is a page table entry
 *	 with the Next Level field not equal to 0h or 7h."
 *
 *	"If a page table entry contains nonzero bits in any of the fields
 *	 marked reserved, if the Next Level field is greater than or equal to
 *	 the current page table entry table's level [...] translation
 *	 terminates with an IO_PAGE_FAULT."
 *
 * 🔑 The second of those is the one worth having.  A directory whose Next Level
 * did not decrease would send the walk back into a table it had already read,
 * with different address bits, onto a real entry -- and the answer would be a
 * physical address, wrong, and indistinguishable from a right one.
 *
 * ⚠️ OF THAT SENTENCE, ONLY THE NEXT LEVEL HALF IS APPLIED (#681: this quoted
 * the whole of it as though it were).  No reserved bit is asked about --
 * 58:52 of a translation, 58:57 being reserved where the engine has no tiered
 * memory migration, and 60:52 of a directory (Tables 17 and 18) -- so an entry
 * with one set is read here as a mapping where the engine would fault.  The
 * encoders above set none of them, which is what this decode is asked about.
 */
int iommu_amd_pt_decode(uint64_t entry, unsigned level,
			struct iommu_pt_step *step)
{
	unsigned next;

	if ((entry & AMD_PT_PR) == 0)
		return 0;

	next = (unsigned)((entry >> AMD_PT_NEXT_SHIFT) & 7u);

	step->next = entry & AMD_PT_ADDR_MASK;
	step->read = (entry & AMD_PT_IR) != 0;
	step->write = (entry & AMD_PT_IW) != 0;

	/*
	 * ⚠️ Present with neither permission is a real state here, and it is
	 * not absence: the page is mapped and every access to it is refused.
	 * Intel cannot say this at all, which is why the two decoders answer
	 * differently to the same idea.
	 */
	if (next == AMD_PT_NEXT_TRANSLATION) {
		/*
		 * ⚠️ "if a page translation entry's physical address is not
		 * aligned to a multiple of the appropriate page size for the
		 * current page table entry page table's level [...] translation
		 * terminates with an IO_PAGE_FAULT."  At level 1 the address
		 * field cannot be misaligned; above it, it can, and an engine
		 * refuses such an entry rather than rounding it down.
		 */
		if ((step->next & (iommu_level_span(level) - 1ULL)) != 0)
			return 0;

		step->level = 0;
		return 1;
	}

	/*
	 * 7h is the translation that carries its own page size, encoded as the
	 * position of the first zero bit of the address.  REFUSED rather than
	 * decoded: nothing here builds one, so decoding it would be a page-size
	 * search that no boot ever runs -- and an unrun decode is the kind that
	 * is wrong for years.
	 */
	if (next == 7)
		return 0;

	if (next >= level)
		return 0;

	step->level = next;
	return 1;
}

/*
 * The ways an AMD entry can be wrong.  See <cpu/iommu_backend.h>.
 */
int iommu_amd_pt_ablate(unsigned kind, unsigned level, uint64_t *entry)
{
	switch (kind) {
	case IOMMU_ABLATE_ROAD_IS_DESTINATION:
		/*
		 * Next Level cleared: the directory becomes a translation, and
		 * the address it carries -- the page table's own -- becomes the
		 * page the device reaches.  This is the exact mistake a reader
		 * coming from Intel's format makes, because there is no field
		 * there to forget.
		 *
		 * ⚠️ Aligned down to this level's page size, deliberately, so
		 * that the result is a WELL-FORMED entry translating to the
		 * wrong place.  Left misaligned it would be refused as a
		 * reserved-field violation, and the check would then be proving
		 * that malformed entries are caught rather than that
		 * well-formed wrong ones are.
		 */
		*entry &= ~(7ULL << AMD_PT_NEXT_SHIFT);
		*entry &= ~(iommu_level_span(level) - 1ULL) | 0xFFFULL;
		return 1;

	case IOMMU_ABLATE_DENY_ON_THE_ROAD:
		*entry &= ~AMD_PT_IW;
		return 1;

	case IOMMU_ABLATE_SKIP_A_LEVEL:
		/*
		 * One less than it should be, so the walk arrives at the table
		 * below having never consumed the address bits that chose it.
		 * The specification allows the skip and requires the skipped
		 * bits to be zero; here they are not.
		 */
		if (((*entry >> AMD_PT_NEXT_SHIFT) & 7u) < 2u)
			return 0;
		*entry -= 1ULL << AMD_PT_NEXT_SHIFT;
		return 1;
	}

	return 0;
}

/*
 * The skip AMD's format is FOR: "This allows the IOMMU to skip page
 * translation steps in cases where the virtual address often contains long
 * strings of 0 bits, such as software architectures that allocate virtual
 * memory sparsely."  Legal, and the walk must follow it.
 */
int iommu_amd_pt_skip(uint64_t next_table_pa, unsigned next_level,
		      uint64_t *entry)
{
	*entry = iommu_amd_pde(next_table_pa, next_level);
	return 1;
}

/*
 * ── Stage 3d: moving one device into a domain, live ──────────────────
 *
 * 🔴 AMD DOES NOT INVALIDATE THROUGH A REGISTER.  Intel writes a command word
 * into CCMD and spins on a bit; this engine reads COMMANDS out of a ring in
 * memory and answers by writing a semaphore.  So the whole of the invalidation
 * here is a queue, a doorbell and a store to wait on -- three moving parts
 * where the other vendor has one -- and folding the two into a common shape
 * would have meant inventing a register for AMD or a queue for Intel.
 *
 * Rev 3.11 §2.4: COMPLETION_WAIT (01h), INVALIDATE_DEVTAB_ENTRY (02h) and
 * INVALIDATE_IOMMU_PAGES (03h), each a 128-bit entry whose opcode lives in
 * bits 31:28 of its second dword -- bits 63:60 of the low quadword here.
 */
#define	AMD_CMD_COMPLETION_WAIT		(1ULL << 60)
#define	AMD_CMD_INVALIDATE_DEVTAB	(2ULL << 60)
#define	AMD_CMD_INVALIDATE_PAGES	(3ULL << 60)
#define	AMD_CMD_INVALIDATE_INTR		(5ULL << 60)	/* §2.4.5, Figure 48 */
#define	AMD_CMD_INVALIDATE_ALL		(8ULL << 60)	/* Figure 51, IASup */

#define	AMD_CMD_WAIT_STORE		(1ULL << 0)	/* s: write the data */
#define	AMD_CMD_PAGES_S			(1ULL << 0)	/* size from address */
#define	AMD_CMD_PAGES_PDE		(1ULL << 1)	/* directories too   */

#define	AMD_COMMAND_BUFFER_BYTES	4096u

uint64_t iommu_amd_command_ring(uint64_t base, unsigned unit)
{
	return base + (uint64_t)unit * AMD_COMMAND_BUFFER_BYTES;
}

/*
 * #611: what slot `slot' of unit `unit''s ring holds, its first quadword --
 * the opcode in 63:60 -- or zero with no ring.  The boot reads the first, the
 * one the enable sent.
 */
uint64_t iommu_amd_ring_slot(unsigned unit, unsigned slot)
{
	const struct iommu_tables *t = iommu_tables();

	if (t == 0 || t->command == 0 || unit >= iommu_unit_count()
	    || slot >= AMD_COMMAND_BUFFER_BYTES / 16u)
		return 0;
	return ((volatile uint64_t *)(uintptr_t)
		phys_to_direct(iommu_amd_command_ring(t->command, unit)))
		[slot * 2u];
}

/*
 * Both rings' head and tail live in bits 18:4 of their registers -- §3.3.6 for
 * the command buffer and §3.3.8 for the event log.  🔑 One definition, because
 * they are one fact about this engine and not two that happen to agree.
 */
#define	AMD_RING_PTR_MASK		0x7FFF0ULL

/*
 * §2.4.3 Table 36: with S set, the size of the invalidation is decided by the
 * first ZERO bit above bit 12 -- so an address of all ones names the whole
 * space, and this is how a domain is emptied in one command.
 *
 * ⚠️ Bit 63 is left clear because the address the command carries is a system
 * physical address of at most 52 bits; setting every bit to the top would be
 * naming a width the field does not have.
 */
#define	AMD_CMD_PAGES_ALL		0x7FFFFFFFFFFFF000ULL

/*
 * The semaphore COMPLETION_WAIT stores into.
 *
 * One frame for the life of the machine, taken the first time anything is
 * invalidated.  🔑 It cannot be an ordinary kernel variable: the engine writes
 * it by DMA, so what is needed is a PHYSICAL address, and a static in .data
 * would mean asking the pmap to extract one on a path that runs with the
 * command ring half-armed.  A frame is one call and one number.
 */
static uint64_t amd_wait_pa;

static volatile uint64_t *amd_wait_cell(void)
{
	if (amd_wait_pa == 0) {
		amd_wait_pa = pmap_table_frame();
		if (amd_wait_pa == 0)
			return 0;
	}

	return (volatile uint64_t *)(uintptr_t)phys_to_direct(amd_wait_pa);
}

/*
 * Put one command in the ring and ring the doorbell.  Answers zero when the
 * ring is full, which this kernel's use cannot produce -- two commands at a
 * time into 256 slots -- and which is checked rather than assumed, because the
 * failure it prevents is overwriting a command the engine has not read.
 */
static int amd_command(unsigned unit, volatile uint8_t *regs,
		       const struct iommu_tables *t, uint64_t lo, uint64_t hi)
{
	volatile uint64_t *ring = (volatile uint64_t *)(uintptr_t)
		phys_to_direct(iommu_amd_command_ring(t->command, unit));
	uint64_t tail = *(volatile uint64_t *)(regs + AMD_REG_CMDBUF_TAIL)
			& AMD_RING_PTR_MASK;
	uint64_t head = *(volatile uint64_t *)(regs + AMD_REG_CMDBUF_HEAD)
			& AMD_RING_PTR_MASK;
	uint64_t next = (tail + 16u) % AMD_COMMAND_BUFFER_BYTES;

	if (next == head)
		return 0;

	ring[tail / 8u + 0] = lo;
	ring[tail / 8u + 1] = hi;

	*(volatile uint64_t *)(regs + AMD_REG_CMDBUF_TAIL) = next;
	return 1;
}

/*
 * ── #611: a ring the engine stopped fetching from ───────────────────
 *
 * ILLEGAL_COMMAND_ERROR and COMMAND_HARDWARE_ERROR "cause the IOMMU to halt
 * command processing" (Rev 3.11 §2.4), and nothing here read CmdBufRun: after
 * one, every later attach, flush, remapping and forget spun its whole wait
 * with interrupts masked, and failed.  §2.4's restart: "Wait until
 * CmdBufRun=0b ... Set CmdBufEn=0b ... change ... the Command Buffer Head
 * Pointer Register ... and the Command Buffer Tail Pointer Register ... Write
 * the IOMMU Control Register with CmdBufEn=1b".  What was queued is dropped:
 * the sequence that met the error has failed and is its caller's to answer
 * for, and the commands after it were never run.  QEMU's engine goes on after
 * a command error, so only a fabricated engine and silicon can stop.
 */
static uint8_t	amd_ring_restarted[IOMMU_MAX_UNITS];	/* to say, unlocked */
static uint8_t	amd_ring_said[IOMMU_MAX_UNITS];		/* said, once */

static void amd_cmdring_control(const struct iommu_amd_cmdring *v, uint64_t x)
{
	*v->control = x;
	if (v->control_log != 0 &&
	    *v->control_logged < IOMMU_AMD_CONTROL_LOG)
		v->control_log[(*v->control_logged)++] = x;
}

int iommu_amd_command_restart(const struct iommu_amd_cmdring *v)
{
	uint64_t control;

	if (*v->status & AMD_STATUS_CMDBUF_RUN)
		return 0;

	control = *v->control;
	amd_cmdring_control(v, control & ~AMD_CTL_CMDBUF_EN);
	*v->head = 0;
	*v->tail = 0;
	amd_cmdring_control(v, control | AMD_CTL_CMDBUF_EN);
	return 1;
}

static void amd_cmdring_live(volatile uint8_t *regs, struct iommu_amd_cmdring *v)
{
	v->head = (volatile uint64_t *)(regs + AMD_REG_CMDBUF_HEAD);
	v->tail = (volatile uint64_t *)(regs + AMD_REG_CMDBUF_TAIL);
	v->status = (volatile uint64_t *)(regs + AMD_REG_STATUS);
	v->control = (volatile uint64_t *)(regs + AMD_REG_CONTROL);
	v->control_log = 0;
	v->control_logged = 0;
}

/*
 * Wait for everything queued so far to have finished, by asking the engine to
 * store a value we can watch.
 *
 * ⚠️ The cell is set to something the engine will not write BEFORE the command
 * is queued.  A wait that armed the cell after the doorbell could see the
 * store, overwrite it, and then spin forever on a command that had already
 * completed -- and it would do so rarely, which is the frequency that gets a
 * bounded spin blamed for hardware being slow.
 */
static int amd_completion_wait(unsigned unit, volatile uint8_t *regs,
			       const struct iommu_tables *t)
{
	volatile uint64_t *cell = amd_wait_cell();
	static uint64_t token;

	if (cell == 0)
		return 0;

	token++;
	*cell = 0;

	if (!amd_command(unit,
			 regs,
			 t,
			 AMD_CMD_COMPLETION_WAIT | AMD_CMD_WAIT_STORE
			 | (amd_wait_pa & 0x00000000FFFFFFF8ULL)
			 | ((amd_wait_pa >> 32) & 0x000FFFFFULL) << 32,
			 token))
		return 0;

	for (unsigned spin = 0; spin < 10000000u; spin++)
		if (*cell == token)
			return 1;

	/*
	 * #611: the wait ran out, and the engine is asked why.  A ring it
	 * stopped fetching from is restarted, and amd_send() says so once
	 * the lock is let go; one still running was only slow, and is left.
	 */
	{
		struct iommu_amd_cmdring v;

		amd_cmdring_live(regs, &v);
		if (iommu_amd_command_restart(&v) && unit < IOMMU_MAX_UNITS)
			amd_ring_restarted[unit] = 1;
	}
	return 0;
}

/*
 * #598: the ring's own lock, and one call for a whole sequence.
 *
 * Every caller used to hold iommu_domain_lock, a mutex, and that was the
 * ring's only protection.  Interrupt remapping sends commands from paths that
 * hold no such lock and some that cannot sleep -- a pin routed as the HPET's
 * tick starts, a slot given out from an RPC -- and a ring they share must not
 * depend on a lock they do not take.  So the commands of one sequence and the
 * wait behind them go in under a lock that masks interrupts, as Intel's queue
 * does, and no other sequence lands between them.
 *
 * ⚠️ The semaphore's frame is found before the lock is taken: finding it the
 * first time allocates, and nothing that allocates runs with interrupts off.
 */
static hw_lock_data_t	amd_cmd_lock;

static int amd_send(unsigned unit, volatile uint8_t *regs,
		    const struct iommu_tables *t, const uint64_t (*cmds)[2],
		    unsigned n)
{
	int ok = 1;

	if (amd_wait_cell() == 0)
		return 0;

	hw_lock_lock(&amd_cmd_lock);
	for (unsigned i = 0; i < n && ok; i++)
		ok = amd_command(unit, regs, t, cmds[i][0], cmds[i][1]);
	if (ok)
		ok = amd_completion_wait(unit, regs, t);
	hw_lock_unlock(&amd_cmd_lock);

	/* #611: a ring that had stopped, said once and not under the lock. */
	if (unit < IOMMU_MAX_UNITS && amd_ring_restarted[unit]) {
		amd_ring_restarted[unit] = 0;
		if (!amd_ring_said[unit]) {
			amd_ring_said[unit] = 1;
			printf("iommu: engine %u had stopped fetching commands, "
			       "which a command error does (Rev 3.11 section "
			       "2.4), and was restarted, what it had queued "
			       "dropped (#611)\n", unit);
		}
	}

	return ok;
}

/* How many commands go to the 256-slot ring at a time, with their wait. */
#define	AMD_INVALIDATE_BATCH	64u

/* #1179: a device by every id it sends under, and a domain. */
struct amd_device {
	const uint16_t	*ids;
	unsigned	n;
	uint16_t	domain;
};

unsigned iommu_amd_forget_commands(const uint16_t *ids, unsigned n,
				   uint16_t domain, unsigned *at,
				   uint64_t (*out)[2], unsigned room)
{
	unsigned k = 0;

	for (; k < room && *at <= n; k++, (*at)++) {
		if (*at < n) {
			out[k][0] = AMD_CMD_INVALIDATE_DEVTAB | ids[*at];
			out[k][1] = 0;
		} else {
			out[k][0] = AMD_CMD_INVALIDATE_PAGES
				  | ((uint64_t)domain << 32);
			out[k][1] = AMD_CMD_PAGES_ALL | AMD_CMD_PAGES_S
				  | AMD_CMD_PAGES_PDE;
		}
	}
	return k;
}

/*
 * #610: an attach's ask of every engine: the device's entry, then the pages of
 * the domain it goes to -- an id handed out before may still have translations
 * cached under it, and the device reads through that id from now on.  Not the
 * old domain's (#681: this said it was): §2.4.2 asks for those when a device
 * leaves a domain, and the detach sends them (#611); an attach is reached only
 * for a device with no domain of its own.  On an attach's way back the same ask
 * drops what may have been cached under the new id in between.
 */
static int amd_forget_device(const void *arg)
{
	const struct amd_device *d = arg;
	const struct iommu_tables *t = iommu_tables();
	uint64_t cmds[AMD_INVALIDATE_BATCH][2];
	unsigned forgot = 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		unsigned at = 0, k;

		if (u == 0 || !u->answered || u->register_va == 0)
			return 0;
		while ((k = iommu_amd_forget_commands(d->ids, d->n, d->domain,
						      &at, cmds,
						      AMD_INVALIDATE_BATCH))
		       != 0)
			if (!amd_send(i, (volatile uint8_t *)(uintptr_t)
				      u->register_va, t,
				      (const uint64_t (*)[2])cmds, k))
				return 0;
		forgot++;
	}
	return forgot > 0;
}

/*
 * #610: write `want' over a device's DTE and have the engines forget it; when
 * the write or the forgetting fails, the DTE that was there goes back and is
 * forgotten in its turn (iommu_amd_attach()'s answers).
 *
 * 🔴 THE THREE HIGH WORDS BEFORE THE ONE THAT CARRIES V on the way in, for
 * the same reason Intel's Present goes last -- and §3.2.2.1 asks for exactly
 * this: change the entry, then set V, then invalidate.  An engine that read a
 * half-written entry would find it valid and pointing at a table with a mode
 * field from the previous entry.  And THAT WORD FIRST on the way back: the
 * entry an attach replaces translates nothing -- pass-through or blocked --
 * so with its word 0 back no engine reads the new table, whatever the words
 * after it still hold, the new domain id among them (word 1).
 *
 * #598: and the interrupt half, word 2, stays as it is.  The encoder writes
 * that word as zero -- IV clear, "passed through unmapped" -- and it is not the
 * encoder's to decide: once interrupts are remapped, an attach that wrote it
 * would quietly stop remapping this device's interrupts.
 *
 * #1179: and of every id that the device sends under.  They were all alike, but
 * for that half, or they are not one device's and none is written; and one that
 * fails takes all of them back.
 */
int iommu_amd_entries_install(volatile uint64_t *dt, const uint16_t *ids,
			      unsigned n, const uint64_t want[4],
			      int (*invalidate)(const void *arg),
			      const void *arg)
{
	volatile uint64_t *e;
	uint64_t was[AMD_DTE_WORDS];
	unsigned wrote;
	int ok = 1;

	if (n == 0)
		return IOMMU_ATTACH_UNDONE;
	e = &dt[(uint64_t)ids[0] * AMD_DTE_WORDS];
	for (unsigned k = 0; k < AMD_DTE_WORDS; k++)
		was[k] = e[k];
	for (unsigned i = 1; i < n; i++) {
		e = &dt[(uint64_t)ids[i] * AMD_DTE_WORDS];
		if (e[0] != was[0] || e[1] != was[1] || e[3] != was[3])
			return IOMMU_ATTACH_UNDONE;
	}

	for (wrote = 0; wrote < n && ok; wrote++) {
		e = &dt[(uint64_t)ids[wrote] * AMD_DTE_WORDS];
		e[1] = want[1];
		e[3] = want[3];
		e[0] = want[0];
		amd_devtab_written(dt, ids[wrote], 1);		/* C7 */
		ok = e[0] == want[0] && e[1] == want[1];
	}
	if (ok && invalidate(arg))
		return IOMMU_ATTACHED;

	for (unsigned i = 0; i < wrote; i++) {
		e = &dt[(uint64_t)ids[i] * AMD_DTE_WORDS];
		e[0] = was[0];
		e[1] = was[1];
		e[3] = was[3];
		amd_devtab_written(dt, ids[i], 1);
	}
	return invalidate(arg) ? IOMMU_ATTACH_UNDONE : IOMMU_ATTACH_STUCK;
}

/*
 * #611: every cache an engine may hold, invalidated and waited for.
 *
 * INVALIDATE_IOMMU_ALL where the engine has it, EFR IASup -- QEMU's engine and
 * pavillion's both do.  Where it has not, each cache by every id it is tagged
 * with: every device's entry and interrupt table, and every domain's pages,
 * three times 65536 commands in batches the 256-slot ring takes with its wait.
 * That is the price of an engine that offers no shorter way, paid once, at
 * enable; no machine here pays it.
 */
static int amd_invalidate_all(unsigned unit, volatile uint8_t *regs,
			      const struct iommu_tables *t)
{
	const struct iommu_unit *u = iommu_unit(unit);
	uint64_t cmds[AMD_INVALIDATE_BATCH][2];

	if (u == 0)
		return 0;

	if (AMD_EFR_IASUP(u->vendor_caps[0])) {
		cmds[0][0] = AMD_CMD_INVALIDATE_ALL;
		cmds[0][1] = 0;
		return amd_send(unit, regs, t, (const uint64_t (*)[2])cmds, 1);
	}

	for (unsigned kind = 0; kind < 3; kind++)
		for (uint32_t id = 0; id < 0x10000u;
		     id += AMD_INVALIDATE_BATCH) {
			for (unsigned k = 0; k < AMD_INVALIDATE_BATCH; k++) {
				uint64_t x = (uint64_t)(id + k);

				if (kind == 0) {
					cmds[k][0] = AMD_CMD_INVALIDATE_DEVTAB | x;
					cmds[k][1] = 0;
				} else if (kind == 1) {
					cmds[k][0] = AMD_CMD_INVALIDATE_INTR | x;
					cmds[k][1] = 0;
				} else {
					cmds[k][0] = AMD_CMD_INVALIDATE_PAGES
						   | (x << 32);
					cmds[k][1] = AMD_CMD_PAGES_ALL
						   | AMD_CMD_PAGES_S
						   | AMD_CMD_PAGES_PDE;
				}
			}
			if (!amd_send(unit, regs, t,
				      (const uint64_t (*)[2])cmds,
				      AMD_INVALIDATE_BATCH))
				return 0;
		}

	return 1;
}

/*
 * 🔴🔴 IT ONLY POLICES WHEN ASKED, AND THAT IS THE EMULATOR AND NOT THE
 * SPECIFICATION.  QEMU's `-device amd-iommu' takes `dma-remap', and it
 * defaults to OFF -- so with the plain device this engine accepts the device
 * table, the command buffer and the event log, reports IommuEn set, completes
 * a COMPLETION_WAIT we queue, and then lets every device reach all of memory.
 *
 * ⚠️ WHICH LOOKS EXACTLY LIKE A KERNEL THAT BUILT ITS TABLES AND POLICES
 * NOTHING, and was read that way here for three ablations: a DTE that blocks
 * everything, a domain that maps nothing, and a Mode field of 111b that Rev
 * 3.11 reserves.  None of them changed anything, and the third seemed to
 * settle it -- a malformed entry that produces no event is an entry nothing
 * read.  It was the switch.  `-device amd-iommu,dma-remap=on' refuses the
 * out-of-domain DMA on the first attempt.
 *
 * 🔑 So the isolation is DEMONSTRATED on both vendors, and the AMD half of it
 * cost one line of `-device amd-iommu,help'.
 *
 * ⚠️ WHAT THIS EMULATOR DOES NOT REPORT IS THE FAULTING ADDRESS.  Its
 * IO_PAGE_FAULT entries come out as lo=0x200a000000000020, hi=0 -- the
 * DeviceID right, the event code right, the address quadword ZERO, and bits
 * 51 and 49 set where Figure 56 puts I (interrupt request) and NX.  Two runs
 * that faulted at two DIFFERENT addresses produced BYTE-IDENTICAL words, which
 * is what says the address is absent rather than misplaced.  The decode below
 * follows Rev 3.11 and is therefore unconfirmed in those two fields until it
 * runs on the machine this file's feature register was read off.
 */
int iommu_amd_attach(const uint16_t *ids, unsigned n,
		     const struct iommu_domain *d)
{
	const struct iommu_tables *t = iommu_tables();
	uint64_t want[AMD_DTE_WORDS];
	struct amd_device ask = { ids, n, 0 };

	if (t->root == 0 || t->command == 0 || d == 0 || d->root == 0)
		return IOMMU_ATTACH_UNDONE;

	iommu_amd_dte_domain(d->id, d->levels, d->root, want);
	ask.domain = d->id;
	return iommu_amd_entries_install((volatile uint64_t *)(uintptr_t)
					 phys_to_direct(t->root), ids, n, want,
					 amd_forget_device, &ask);
}

/*
 * #610: the device table entry of every id with no bit in `ids', blocked and
 * read back; its interrupt half, which remapping may have written, stays.
 */
int iommu_amd_close_ids(const uint8_t *ids)
{
	volatile uint64_t *dt = (volatile uint64_t *)(uintptr_t)
				phys_to_direct(iommu_tables()->root);
	uint64_t none[AMD_DTE_WORDS];

	if (amd_empty_table == 0)
		return 0;
	iommu_amd_dte_blocked(amd_empty_table, none);
	for (unsigned id = 0; id < AMD_DEVICE_IDS; id++) {
		if ((ids[id >> 3] >> (id & 7)) & 1u)
			continue;
		dt[id * AMD_DTE_WORDS + 0] = none[0];
		dt[id * AMD_DTE_WORDS + 1] = none[1];
		if (dt[id * AMD_DTE_WORDS + 0] != none[0]
		    || dt[id * AMD_DTE_WORDS + 1] != none[1])
			return 0;
	}
	amd_devtab_written(dt, 0, AMD_DEVICE_IDS);	/* C7 */
	return 1;
}

/* #610: whether the engine refuses every read and write of this id. */
int iommu_amd_blocks(uint16_t bdf)
{
	const struct iommu_tables *t = iommu_tables();
	uint64_t entry;

	if (t->root == 0)
		return 0;
	entry = ((const volatile uint64_t *)(uintptr_t)phys_to_direct(t->root))
		[(unsigned)bdf * AMD_DTE_WORDS + 0];
	return (entry & (AMD_DTE_V | AMD_DTE_TV)) == (AMD_DTE_V | AMD_DTE_TV)
	       && (entry & (AMD_DTE_IR | AMD_DTE_IW)) == 0;
}

int iommu_amd_walks(uint16_t id, const struct iommu_domain *d)
{
	const struct iommu_tables *t = iommu_tables();
	const volatile uint64_t *e;

	if (t->root == 0)
		return 0;
	e = (const volatile uint64_t *)(uintptr_t)phys_to_direct(t->root)
	    + (unsigned)id * AMD_DTE_WORDS;
	return (e[0] & (AMD_DTE_V | AMD_DTE_TV)) == (AMD_DTE_V | AMD_DTE_TV)
	    && (e[0] & AMD_DTE_ROOT_MASK) == d->root
	    && (e[1] & 0xFFFFu) == d->id;
}

int iommu_amd_detach(const uint16_t *ids, unsigned n)
{
	const struct iommu_tables *t = iommu_tables();
	volatile uint64_t *dt;
	uint64_t want[AMD_DTE_WORDS];
	struct amd_device left = { ids, n, 0 };

	if (t->root == 0 || t->command == 0 || amd_empty_table == 0 || n == 0)
		return 0;

	dt = (volatile uint64_t *)(uintptr_t)phys_to_direct(t->root);

	/*
	 * ⚠️ The domain this device WAS in, under any of its ids, whose pages
	 * are invalidated below (#611).  The blocked entry has an id of its own
	 * (#610): it carried this one, with a mode and a root that are not that
	 * domain's.
	 */
	left.domain = (uint16_t)(dt[ids[0] * AMD_DTE_WORDS + 1] & 0xFFFF);
	iommu_amd_dte_blocked(amd_empty_table, want);

	/* Valid last on attach; valid FIRST to go here.  See the VT-d note.
	 * And the interrupt half stays (#598), as it does there. */
	for (unsigned i = 0; i < n; i++) {
		dt[ids[i] * AMD_DTE_WORDS + 0] = want[0];
		dt[ids[i] * AMD_DTE_WORDS + 1] = want[1];
		dt[ids[i] * AMD_DTE_WORDS + 3] = want[3];
		amd_devtab_written(dt, ids[i], 1);		/* C7 */
	}

	/*
	 * #611: the entry, then the pages of the domain the device left, before
	 * the wait -- Rev 3.11 §2.4.2: "When removing a device from a domain,
	 * software must issue INVALIDATE_IOMMU_PAGES for the associated
	 * DomainID."  This sent the first alone, so the domain's translations
	 * outlived the detach; and QEMU's engine looks its IOTLB up by device
	 * before it reads the device's entry (amdvi_do_translate(), in 11.1), so
	 * there a translation the device made before stays its to use until that
	 * domain's pages go.
	 */
	return amd_forget_device(&left);
}

/*
 * A mapping changed inside a domain that is already attached.
 *
 * Domain-selective, which this engine's command takes for free -- the DomainID
 * is a field of INVALIDATE_IOMMU_PAGES and there is no cheaper form to fall
 * back to.  ⚠️ Still the WHOLE domain and not the range that changed: sizing
 * the invalidation is Table 14's first-zero-bit encoding, which is worth
 * getting right the day grants are on a hot path and is a wrong answer that
 * looks right if it is got wrong today.
 */
int iommu_amd_flush(const struct iommu_domain *d)
{
	const struct iommu_tables *t = iommu_tables();
	unsigned flushed = 0;

	if (t == 0 || t->command == 0 || d == 0)
		return 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs;

		if (u == 0 || !u->answered || u->register_va == 0)
			return 0;

		regs = (volatile uint8_t *)(uintptr_t)u->register_va;

		const uint64_t cmds[1][2] = {
			{ AMD_CMD_INVALIDATE_PAGES | ((uint64_t)d->id << 32),
			  AMD_CMD_PAGES_ALL | AMD_CMD_PAGES_S | AMD_CMD_PAGES_PDE }
		};

		if (!amd_send(i, regs, t, cmds, 1))
			return 0;

		flushed++;
	}

	return flushed > 0;
}

/*
 * ── Stage 3d: the event log ──────────────────────────────────────────
 *
 * Rev 3.11 §2.5.  The engine reports by WRITING TO MEMORY, not by filling
 * registers, and that is the deep difference from Intel: there is a ring of
 * 128-bit entries between a head this kernel advances and a tail the engine
 * advances, and the entry's meaning depends on a four-bit code inside it.
 *
 * IO_PAGE_FAULT, Figure 56:
 *
 *	+00 15:0	DeviceID	the requester
 *	+00 19:16	PASID[19:16]
 *	+04 15:0	D/P		DomainID, when PASID is not in use
 *	+04 24		TR		this was a translation request
 *	+04 23		RZ		a reserved bit was not zero
 *	+04 22		PE		the permissions were not there
 *	+04 21		RW		1 write, 0 read
 *	+04 20		PR		the page was marked present
 *	+04 19		I		this was an interrupt request
 *	+04 31:28	EventCode	0010b for this event
 *	+08, +12	Address		what the device asked for
 *
 * 🔴 THE FLAGS ARE ONLY MEANINGFUL WHEN PR IS SET, and the specification says
 * so field by field: "RW is only meaningful when PR=1, TR=0, and I=0".  PR=0
 * is the ordinary blocked DMA -- the page simply is not there -- and reading
 * RW out of that entry gives a direction the engine never claimed.  So the
 * decode reports the direction only when the entry carries one, and a caller
 * that wants to know reads `kind' first.
 *
 * ⚠️ D/P IS THE DOMAIN ONLY WHEN GN IS CLEAR.  With guest translation in use
 * the same sixteen bits are a PASID, and this kernel uses no PASIDs -- but
 * "we do not use it" is a property of today, so GN is checked rather than
 * assumed, and an entry that carries a PASID reports no domain at all.
 */
#define	AMD_EVT_DEVICE(l)	((uint16_t)((l) & 0xFFFF))
#define	AMD_EVT_DOMAIN(l)	((uint16_t)(((l) >> 32) & 0xFFFF))
#define	AMD_EVT_CODE(l)		((unsigned)(((l) >> 60) & 0xF))

#define	AMD_EVT_GN		(1ULL << 48)	/* +04 bit 16 */
#define	AMD_EVT_I		(1ULL << 51)	/* +04 bit 19 */
#define	AMD_EVT_PR		(1ULL << 52)	/* +04 bit 20 */
#define	AMD_EVT_RW		(1ULL << 53)	/* +04 bit 21 */
#define	AMD_EVT_TR		(1ULL << 56)	/* +04 bit 24 */

/* Table 42, the event codes.  Only the ones a refusal arrives as. */
#define	AMD_EVT_ILLEGAL_DTE		0x1
#define	AMD_EVT_IO_PAGE_FAULT		0x2
#define	AMD_EVT_DEV_TAB_HW_ERROR	0x3
#define	AMD_EVT_PAGE_TAB_HW_ERROR	0x4
#define	AMD_EVT_ILLEGAL_COMMAND		0x5
#define	AMD_EVT_COMMAND_HW_ERROR	0x6
#define	AMD_EVT_INVALID_DEVICE_REQUEST	0x8

/*
 * 🔴 EACH CODE HAS ITS OWN FIGURE, and the fields above are IO_PAGE_FAULT's
 * (Figure 56) -- which this read for every code (#681).  The others put
 * other things in the same bits:
 *
 *	code			+04[15:0]	+04 bit 20	direction
 *	0001b ILLEGAL_DTE	PASID		reserved	RW if TR=0, I=0
 *	0010b IO_PAGE_FAULT	D/P		PR		RW if PR=1, TR=0, I=0
 *	0011b DEV_TAB_HW	reserved	S		RW if TR=0, I=0
 *	0100b PAGE_TAB_HW	D/P		reserved	RW if TR=0, I=0
 *	0101b ILLEGAL_COMMAND	reserved	reserved	none
 *	0110b COMMAND_HW	reserved	reserved	none
 *
 * (Figures 55 to 60, Tables 56 to 62.)  So a domain is read only where a D/P
 * field is, and only with GN clear; and the two command errors name no device
 * at all -- +00 is reserved in both, and their address is the command's, or
 * the command buffer's -- which this charged to 00:00.0.
 *
 * ⚠️ EVENT_COUNTER_ZERO (1010b, Figure 66) names no device either, and is
 * not read here: no code of this kernel arms a counter, so it cannot arrive.
 */

/*
 * Table 3: the HyperTransport window whose requests are "Interrupt/EOI",
 * controlled by IntCtl and the interrupt remapping tables -- the other place
 * besides IOMMU_INTERRUPT_RANGE_BASE an interrupt request can write.
 *
 * 🔴 And the same window as the engine writes it in 64 bits: Table 3 gives
 * it in HyperTransport's 40, and §2.2.5 builds a remapped interrupt's address
 * on the range base FFFF_FFFD_F800_0000h -- the 40-bit window sign-extended
 * from bit 39.  That is the form pavillion's engine logged the I/O APIC's
 * refused pin in (#598, 09/10/2026): "00:14.0 was REFUSED a transfer at
 * 0xfffffffdf8400000", a transfer because only the 40-bit form was asked.
 * QEMU could not show it: its IO_PAGE_FAULT carries no address at all.
 */
#define	AMD_HT_INTERRUPT_BASE		0xFDF8000000ULL
#define	AMD_HT_INTERRUPT_LIMIT		0xFDF8FFFFFFULL
#define	AMD_HT_INTERRUPT_BASE_64	0xFFFFFFFDF8000000ULL
#define	AMD_HT_INTERRUPT_LIMIT_64	0xFFFFFFFDF8FFFFFFULL

static int amd_interrupt_address(uint64_t a)
{
	return (a >= IOMMU_INTERRUPT_RANGE_BASE
		&& a <= IOMMU_INTERRUPT_RANGE_LIMIT)
	    || (a >= AMD_HT_INTERRUPT_BASE && a <= AMD_HT_INTERRUPT_LIMIT)
	    || (a >= AMD_HT_INTERRUPT_BASE_64
		&& a <= AMD_HT_INTERRUPT_LIMIT_64);
}

int iommu_amd_fault_decode(uint64_t lo, uint64_t hi, struct iommu_fault *out)
{
	unsigned code = AMD_EVT_CODE(lo);
	uint8_t kind;

	switch (code) {
	/*
	 * 🔑 One event code for two kinds of refusal (#598).  An interrupt
	 * blocked by its remapping entry arrives as an IO_PAGE_FAULT with I
	 * set -- "transaction was an interrupt request" -- and its Address is
	 * the one the device wrote, in the interrupt range.  Read as a page
	 * fault, it would be a DMA refused at 0xFEExxxxx, which is an address
	 * no domain can map and exactly the kind of answer that gets believed.
	 *
	 * 🔴 AND I ALONE IS NOT BELIEVED.  A request is an interrupt because
	 * of where it writes (Table 3), and Table 57's Address is "the DVA
	 * that the peripheral was attempting to access", so a refused
	 * interrupt carries an interrupt address.  QEMU's amd-iommu sets I on
	 * every IO_PAGE_FAULT it logs (hw/i386/amd_iommu.c line 355 in 11.1.1)
	 * and leaves the address zero: believing I alone printed AHCI's
	 * refused DMA as 48 refused interrupts a boot.
	 */
	case AMD_EVT_IO_PAGE_FAULT:
		kind = (lo & AMD_EVT_I) && amd_interrupt_address(hi)
			? IOMMU_FAULT_INTERRUPT : IOMMU_FAULT_PAGE;
		break;

	case AMD_EVT_INVALID_DEVICE_REQUEST:
		kind = IOMMU_FAULT_PAGE;
		break;

	case AMD_EVT_ILLEGAL_DTE:
		kind = IOMMU_FAULT_ENTRY;
		break;

	case AMD_EVT_DEV_TAB_HW_ERROR:
	case AMD_EVT_PAGE_TAB_HW_ERROR:
		kind = IOMMU_FAULT_HARDWARE;
		break;

	/*
	 * The engine stopped at a command of ours (§2.5.6, §2.5.7: "the IOMMU
	 * must stop fetching new commands"), and the record names no device.
	 */
	case AMD_EVT_ILLEGAL_COMMAND:
	case AMD_EVT_COMMAND_HW_ERROR:
		kind = IOMMU_FAULT_COMMAND;
		break;

	/*
	 * 🔴 0000b is RESERVED, which is what an unwritten ring slot reads as.
	 * The ring is memory this kernel allocated and never clears, so "the
	 * engine has not written here yet" and "the engine wrote a zero event"
	 * are the same bytes -- and only the head and tail pointers tell them
	 * apart.  Answering no here means a caller that lost track of the
	 * pointers reports nothing rather than a fault at address zero from
	 * device 0000, which is the shape of a wrong answer that gets believed.
	 */
	case 0:
		return 0;

	default:
		kind = IOMMU_FAULT_UNKNOWN;
		break;
	}

	out->address = hi;
	out->source = kind == IOMMU_FAULT_COMMAND ? 0 : AMD_EVT_DEVICE(lo);
	out->domain = IOMMU_FAULT_NO_DOMAIN;
	out->write = 0;
	out->reason = (uint8_t)code;
	out->kind = kind;
	out->vendor = IOMMU_AMD;

	/* Each code's own fields, as the table above the defines says. */
	switch (code) {
	case AMD_EVT_IO_PAGE_FAULT:
		if (!(lo & AMD_EVT_GN))
			out->domain = AMD_EVT_DOMAIN(lo);
		out->write = (lo & AMD_EVT_PR) && !(lo & AMD_EVT_TR)
			     && !(lo & AMD_EVT_I) && (lo & AMD_EVT_RW);
		break;

	case AMD_EVT_PAGE_TAB_HW_ERROR:
		if (!(lo & AMD_EVT_GN))
			out->domain = AMD_EVT_DOMAIN(lo);
		out->write = !(lo & AMD_EVT_TR) && !(lo & AMD_EVT_I)
			     && (lo & AMD_EVT_RW);
		break;

	case AMD_EVT_ILLEGAL_DTE:
	case AMD_EVT_DEV_TAB_HW_ERROR:
		out->write = !(lo & AMD_EVT_TR) && !(lo & AMD_EVT_I)
			     && (lo & AMD_EVT_RW);
		break;

	default:
		break;
	}

	/*
	 * Never an entry: the event names the device and the address it wrote,
	 * and the entry was chosen by the message's data, which the event does
	 * not carry (Rev 3.11 Table 57).
	 */
	out->index = IOMMU_FAULT_NO_INDEX;
	return 1;
}

/*
 * §2.5: head is where software reads next, tail is where the engine writes
 * next, equal means empty, and both are 128-bit-aligned offsets in bits 18:4
 * of their registers.
 */
#define	AMD_REG_EVTLOG_HEAD	0x2010
#define	AMD_REG_EVTLOG_TAIL	0x2018
/* AMD_REG_STATUS and its run bits are defined above the enable (#611). */

#define	AMD_STATUS_EVT_OVERFLOW	(1ULL << 0)	/* RW1C */
#define	AMD_STATUS_EVT_INT	(1ULL << 1)	/* RW1C */

/* #599: the live engine's view: its registers and its event log. */
int iommu_amd_evtlog_of(unsigned unit, struct iommu_amd_evtlog *v)
{
	const struct iommu_unit *u = iommu_unit(unit);
	const struct iommu_tables *t = iommu_tables();
	volatile uint8_t *regs;

	if (u == 0 || !u->answered || u->register_va == 0)
		return 0;
	if (t == 0 || t->event == 0)
		return 0;

	regs = (volatile uint8_t *)(uintptr_t)u->register_va;
	v->head = (volatile uint64_t *)(regs + AMD_REG_EVTLOG_HEAD);
	v->tail = (volatile uint64_t *)(regs + AMD_REG_EVTLOG_TAIL);
	v->status = (volatile uint64_t *)(regs + AMD_REG_STATUS);
	v->status_w1c = v->status;
	v->control = (volatile uint64_t *)(regs + AMD_REG_CONTROL);
	v->control_log = 0;
	v->control_logged = 0;
	v->log = (volatile uint8_t *)(uintptr_t)phys_to_direct(t->event +
			(uint64_t)unit * AMD_EVENT_LOG_BYTES);	/* its own */
	v->bytes = AMD_EVENT_LOG_BYTES;
	return 1;
}

unsigned iommu_amd_fault_drain(unsigned unit, struct iommu_fault_sink *s)
{
	struct iommu_amd_evtlog v;

	if (!iommu_amd_evtlog_of(unit, &v))
		return 0;
	return iommu_amd_evtlog_drain(&v, unit, s);
}

/*
 * #599: every entry between head and tail, and then what may have been lost
 * while the engine was not read.  Three ways, each counted as an episode
 * (a false one only ever produces "unknown", never a false "not refused"):
 *  - FULL: the ring was full when read, or filled while it was being read.
 *    QEMU's AMD-Vi discards events into a full ring and sets EventOverflow
 *    only when EventIntEn is set, which this kernel never sets -- counting
 *    losses by the flag alone counted none (ahci [iommu-burst]: 255 of 1032
 *    recorded, nothing said);
 *  - EMPTY: an entry the tail had passed that stayed zero.  Linux re-reads
 *    such an entry, for an erratum where the tail moves before the entry is
 *    written; it was consumed here in silence.  Re-read up to 1000 pauses,
 *    then counted;
 *  - OVERFLOW: the engine's own flag, read AFTER the drain, so a flag set
 *    while the ring was being emptied is not missed.
 */
/* #599: a CONTROL write, logged in order on a fabricated engine */
static void amd_evtlog_control(const struct iommu_amd_evtlog *v, uint64_t x)
{
	*v->control = x;
	if (v->control_log != 0 &&
	    *v->control_logged < IOMMU_AMD_CONTROL_LOG)
		v->control_log[(*v->control_logged)++] = x;
}

unsigned iommu_amd_evtlog_drain(const struct iommu_amd_evtlog *v,
				unsigned unit, struct iommu_fault_sink *s)
{
	uint64_t head, tail0, tail1, status;
	unsigned found = 0, why = 0, consumed, since, spin;

	head = *v->head & AMD_RING_PTR_MASK;
	tail0 = *v->tail & AMD_RING_PTR_MASK;
	consumed = (unsigned)((tail0 + v->bytes - head) % v->bytes / 16u);

	while (head != tail0) {
		volatile uint64_t *e = (volatile uint64_t *)(v->log + head);
		struct iommu_fault f;

		for (spin = 0; spin < 1000 && e[0] == 0 && e[1] == 0; spin++)
			cpu_pause();
		if (iommu_amd_fault_decode(e[0], e[1], &f)) {
			iommu_fault_sink_record(s, &f);
			found++;
		} else {
			why |= IOMMU_LOST_EMPTY;
		}

		/*
		 * ⚠️ The slot is zeroed as it is consumed, so that a later
		 * reader looking at raw memory cannot mistake a stale entry
		 * for a live one.  The ring is a kernel frame and nothing else
		 * writes it, so this costs two stores and removes a whole
		 * class of "where did that fault come from".
		 */
		e[0] = 0;
		e[1] = 0;

		head = (head + 16u) % v->bytes;
	}

	*v->head = head;

	tail1 = *v->tail & AMD_RING_PTR_MASK;
	since = (unsigned)((tail1 + v->bytes - tail0) % v->bytes / 16u);
	if (consumed + since >= v->bytes / 16u - 1u)
		why |= IOMMU_LOST_FULL;

	/*
	 * The overflow bit last, and only after the ring has been emptied:
	 * §2.5.1 has the engine discard every event while it is set, so
	 * clearing it before making room would restart logging into a full
	 * ring and set it again.
	 */
	status = *v->status;
	if (status & AMD_STATUS_EVT_OVERFLOW)
		why |= IOMMU_LOST_OVERFLOW;

	/*
	 * #599: a log that stopped is restarted.  48882 Rev 3.06 §2.5.1:
	 * "event logging is disabled ... when the event log overflows", and the
	 * restart is EventLogRun = 0, EventLogEn = 0, EventOverflow cleared
	 * (W1C), EventLogEn = 1 -- which clears EventOverflow and sets
	 * EventLogRun (MMIO 0018h bit 2).  Writing EventLogEn = 1 while it is
	 * already 1 "has no effect", hence the 0 first.  Only a stopped log is
	 * toggled, and Run is already 0 then: nothing is waited for under the
	 * lock.  With Run = 1 clearing EventOverflow is enough: "When
	 * EventOverflow = 1b, the IOMMU does not write new event log entries
	 * even when EventLogRun = 1b" (MMIO 2020h bit 3).  Nothing else writes
	 * CONTROL at run time; the command path never does.
	 */
	if (!(status & AMD_STATUS_EVT_RUN) &&
	    (*v->control & AMD_CTL_EVENTLOG_EN)) {
		uint64_t control = *v->control;

		why |= IOMMU_LOST_STOPPED;
		amd_evtlog_control(v, control & ~AMD_CTL_EVENTLOG_EN);
		if (status & AMD_STATUS_EVT_OVERFLOW)
			*v->status_w1c = AMD_STATUS_EVT_OVERFLOW;
		amd_evtlog_control(v, control | AMD_CTL_EVENTLOG_EN);
		iommu_fault_sink_stopped(s, unit, 1);
	} else {
		if (status & AMD_STATUS_EVT_OVERFLOW)
			*v->status_w1c = AMD_STATUS_EVT_OVERFLOW;
		iommu_fault_sink_stopped(s, unit, 0);
	}
	if (status & AMD_STATUS_EVT_INT)
		*v->status_w1c = AMD_STATUS_EVT_INT;

	if (why != 0)
		iommu_fault_sink_lost(s, unit, why);
	return found;
}

/*
 * A scope of the DeviceIDs `first' to `last'.  `setting' is the entry's DTE
 * setting byte (#684), zero where the entry has none, and `alias' the DeviceID
 * an alias entry says they send as (#610), or AMD_NO_ALIAS.  AMD's tables name
 * a device by the number it answers at, so there is no path to follow.
 */
#define	AMD_NO_ALIAS	(-1)

static void device_range(uint16_t segment, uint16_t first, uint16_t last,
			 uint8_t kind, uint8_t enumeration_id, uint8_t setting,
			 int alias, iommu_amd_scope_fn emit, void *arg)
{
	struct iommu_scope s;

	s.kind = kind;
	s.enumeration_id = enumeration_id;
	s.segment = segment;
	s.bus = (uint8_t)(first >> 8);
	s.dev = (uint8_t)((first >> 3) & 0x1F);
	s.func = (uint8_t)(first & 0x7);
	s.last_bus = (uint8_t)(last >> 8);
	s.last_dev = (uint8_t)((last >> 3) & 0x1F);
	s.last_func = (uint8_t)(last & 0x7);
	s.depth = 1;
	s.located = 1;
	s.below_first = 0;
	s.below_last = 0;
	s.aliased = alias != AMD_NO_ALIAS;
	s.alias = s.aliased ? (uint16_t)alias : 0;
	s.setting = setting;

	emit(&s, arg);
}

/* The ordinary case: a range that is a single device, sending as itself. */
static void one_device(uint16_t segment, uint16_t bdf, uint8_t kind,
		       uint8_t enumeration_id, uint8_t setting,
		       iommu_amd_scope_fn emit, void *arg)
{
	device_range(segment, bdf, bdf, kind, enumeration_id, setting,
		     AMD_NO_ALIAS, emit, arg);
}

/* Into the description: what the reading below hands its scopes to. */
static void record_scope(const struct iommu_scope *s, void *arg)
{
	(void)arg;
	iommu_record_scope(s);
}

/*
 * Whether this block's device entries say "everything".
 *
 * A pass of its own, before the block is recorded, because covers_rest is
 * settled when the unit is created and the entry that says so can be anywhere
 * among the entries.  ⚠️ Two passes over the same bytes with the same stepping
 * rule -- if they ever disagree about where an entry ends, the second pass's
 * cursor check is what notices.
 */
static int entries_say_all(const uint8_t *p, const uint8_t *end)
{
	while (p + 4 <= end) {
		unsigned len = ivhd_entry_length(p, end);

		if (len == 0 || p + len > end)
			return 0;
		if (p[0] == IVHD_DEV_ALL)
			return 1;
		p += len;
	}

	return 0;
}

int iommu_amd_walk_entries(const uint8_t *p, const uint8_t *end,
			   uint16_t segment, iommu_amd_scope_fn emit, void *arg)
{
	uint16_t range_first = 0;
	uint8_t range_setting = 0;	/* #684: the start's, Table 105 */
	int range_alias = AMD_NO_ALIAS;	/* #610: and its alias, Table 107 */
	int in_range = 0;

	while (p + 4 <= end) {
		uint8_t type = p[0];
		unsigned len = ivhd_entry_length(p, end);
		uint16_t bdf;

		if (len == 0 || p + len > end)
			return 0;

		bdf = (uint16_t)(p[1] | ((uint16_t)p[2] << 8));

		if (type == IVHD_DEV_SELECT
		    || type == IVHD_DEV_EXT_SELECT) {
			one_device(segment, bdf, IOMMU_SCOPE_ENDPOINT, 0, p[3],
				   emit, arg);
		} else if (type == IVHD_DEV_ALIAS_SELECT) {
			/*
			 * #610: "device uses DevIDb as source identification
			 * information" (Table 107), DevIDb at offset 5.  This
			 * was recorded as the plain select above, so nothing
			 * knew that the entry its requests use is another's.
			 */
			device_range(segment, bdf, bdf, IOMMU_SCOPE_ENDPOINT, 0,
				     p[3], p[5] | (p[6] << 8), emit, arg);
		} else if (type == IVHD_DEV_RANGE_START
			   || type == IVHD_DEV_ALIAS_RANGE
			   || type == IVHD_DEV_EXT_RANGE) {
			range_first = bdf;
			range_setting = p[3];
			range_alias = type == IVHD_DEV_ALIAS_RANGE
				    ? p[5] | (p[6] << 8) : AMD_NO_ALIAS;
			in_range = 1;
		} else if (type == IVHD_DEV_RANGE_END) {
			/*
			 * An end with no start names nothing.  Dropped rather
			 * than recorded from a zero, because a scope covering
			 * 00:00.0 through wherever is a claim about the host
			 * bridge that the table never made.
			 */
			if (in_range)
				device_range(segment, range_first, bdf,
					     IOMMU_SCOPE_ENDPOINT, 0,
					     range_setting, range_alias, emit,
					     arg);
			in_range = 0;
		} else if (type == IVHD_DEV_SPECIAL) {
			/*
			 * The I/O APIC or the HPET.  Its own bdf is in the
			 * entry's first field and is zero; the device it
			 * SOURCES interrupts as is at offset 5, and that is
			 * the one an engine has to know about.
			 *
			 * ⚠️ Table 109: variety 01h is an I/O APIC and 02h an
			 * HPET, and 00h and 03h-FFh are reserved.  This filed
			 * every variety but the HPET's as an I/O APIC (#681),
			 * which would have handed the interrupt remapping a
			 * source for an I/O APIC id no I/O APIC has.  A
			 * reserved variety names a peripheral nobody can say
			 * what it is, and is stepped over unrecorded.
			 */
			uint16_t source = (uint16_t)(p[5] | ((uint16_t)p[6] << 8));

			if (p[7] == IVHD_SPECIAL_IOAPIC)
				one_device(segment, source, IOMMU_SCOPE_IOAPIC,
					   p[4], p[3], emit, arg);
			else if (p[7] == IVHD_SPECIAL_HPET)
				one_device(segment, source, IOMMU_SCOPE_HPET,
					   p[4], p[3], emit, arg);
		} else if (type == IVHD_DEV_ACPI_HID) {
			/*
			 * A device named in ACPI by its HID and UID, which
			 * sends with the DeviceID at offset 1 (Table 110):
			 * pavillion's four UARTs send as 00:14.5.  Recorded as
			 * named in AML, as VT-d's namespace devices are, and by
			 * that DeviceID -- the engine sees nothing else of it.
			 * This never recorded it at all before #681.
			 */
			one_device(segment, bdf, IOMMU_SCOPE_NAMESPACE, 0, p[3],
				   emit, arg);
		} else if (type == IVHD_DEV_ALL && p[3] != 0) {
			/*
			 * #684: "All. DTE setting applies to all DeviceIDs
			 * controlled by the IOMMU" (Table 105).  That the unit
			 * covers everything was settled by entries_say_all();
			 * what is recorded here is the setting, as a range of
			 * every DeviceID, and only where there is one to carry.
			 */
			device_range(segment, 0x0000, 0xFFFF,
				     IOMMU_SCOPE_ENDPOINT, 0, p[3],
				     AMD_NO_ALIAS, emit, arg);
		}

		/*
		 * Everything else -- padding, "all devices" of setting zero,
		 * the reserved types of a fixed length -- is stepped over by
		 * its length.  "All" was settled by entries_say_all() before
		 * the unit existed.
		 */

		p += len;
	}

	return p == end;
}

/*
 * Record what one block's device entries name.  Answers whether the entries
 * ended exactly on the block's end.
 */
static int read_entries(const uint8_t *p, const uint8_t *end, uint16_t segment)
{
	return iommu_amd_walk_entries(p, end, segment, record_scope, 0);
}

/*
 * Ask the engine's own PCI capability where it thinks it is, and believe the
 * table only if the two agree.
 */
static void confirm_engine(unsigned index, const struct ivhd_header *h)
{
	uint8_t		bus = (uint8_t)(h->device_id >> 8);
	uint8_t		dev = (uint8_t)((h->device_id >> 3) & 0x1F);
	uint8_t		func = (uint8_t)(h->device_id & 0x7);
	uint32_t	low, high;
	uint64_t	from_silicon;
	uint8_t		cap_id;
	volatile uint8_t *regs;
	uint64_t	control, features;
	int		hat_disabled;	/* #684 */
	unsigned	bits = 0;
	uint32_t	levels = 0;
	int		ir = 0, coherent = 0;
	struct iommu_interrupt_caps interrupt;

	if (h->cap_offset < 0x40)
		return;

	cap_id = pci_cfg_read8(h->segment, bus, dev, func, h->cap_offset);
	if (cap_id != PCI_CAP_ID_AMD_IOMMU)
		return;

	low = pci_cfg_read(h->segment, bus, dev, func,
			   (uint16_t)(h->cap_offset + AMD_CAP_BASE_LOW));
	high = pci_cfg_read(h->segment, bus, dev, func,
			    (uint16_t)(h->cap_offset + AMD_CAP_BASE_HIGH));

	from_silicon = ((uint64_t)high << 32) | (low & 0xFFFFC000u);
	if (from_silicon != h->base)
		return;

	/*
	 * Only now are the registers worth mapping: the address has been
	 * stated twice, by two things that did not consult each other.
	 *
	 * 🔴 512 KBYTES, NOT ONE PAGE.  This mapped 0x1000 and stage 2b then
	 * faulted on the command buffer head at offset 0x2000 -- the first
	 * write past the page, in a boot that had reported everything about
	 * this engine correctly.  An IVHD gives a base and no extent, and the
	 * extent is not in the table at all: the specification puts it at
	 * 16 Kbytes, or 512 Kbytes when the engine reports performance
	 * counters, which is a bit of the feature register that cannot be read
	 * until the registers are mapped.
	 *
	 * ⚠️ So the architectural maximum is mapped rather than the conditional
	 * size.  It costs 128 pages of kernel address space per engine and
	 * removes a bootstrap problem entirely -- and reading device space the
	 * engine does not decode returns all-ones, which is what is asked
	 * below, of the two registers it reads first (#681).
	 */
	regs = (volatile uint8_t *)(uintptr_t)pmap_map_device(h->base, 0x80000);
	if (regs == 0)
		return;

	control = *(volatile uint64_t *)(regs + AMD_REG_CONTROL);
	features = *(volatile uint64_t *)(regs + AMD_REG_EXT_FEATURE);

	/*
	 * #681: and only registers that answered.  The capability's Enable bit,
	 * bit 0 of its base, says whether the engine decodes them at all ("1 =
	 * IOMMU accepts memory accesses to the address specified in the Base
	 * Address Register", Rev 3.11 Capability Offset 04h), and the
	 * comparison above masked it off: an engine whose firmware left it
	 * clear was recorded as answering, every read-back after enable seeing
	 * its bits set in registers that read all ones.  What this asks is the
	 * registers' own answer -- all ones is what space nobody decodes reads
	 * -- and not the bit, because QEMU's engine leaves it clear and decodes
	 * them anyway (its capability is "all r/o", hw/i386/amd_iommu.c): asked
	 * of the bit, every QEMU boot would have no engine.  The bit is kept,
	 * and the boot says it beside the engine.
	 */
	if (!iommu_amd_registers_answer(control, features))
		return;
	if (index < IOMMU_MAX_UNITS)
		amd_cap_enabled[index] = (low & AMD_CAP_ENABLE) != 0;

	/*
	 * #684: HATDis, bit 0 of the attributes of an IVHD of type 11h or 40h
	 * (Rev 3.11 Table 98); a 10h's word at the same place is its feature
	 * reporting, whose bit 0 is something else.
	 */
	hat_disabled = h->block.type != 0x10 && (h->attributes & 0x1u) != 0;
	if (index < IOMMU_MAX_UNITS)
		amd_hat_disabled[index] = (uint8_t)hat_disabled;

	iommu_amd_decode(features, control, hat_disabled, &bits, &levels, &ir,
			 &coherent);
	iommu_amd_interrupt_decode(features, &interrupt);

	/*
	 * ⚠️ Version zero, because there is no version register to read.  The
	 * engine's identity was established by the capability comparison
	 * above, which is a stronger statement than a version number would
	 * have been -- and putting a made-up number here so the field looks
	 * filled is exactly what that comparison exists instead of.
	 */
	iommu_record_hardware(index, 0, bits, levels, ir, coherent,
			      features, control);
	if (index < IOMMU_MAX_UNITS) {	/* C7 */
		amd_devtab_snooped[index] =
			(h->block.flags & IVHD_FLAG_COHERENT) != 0;
		amd_ivhd_flags[index] = h->block.flags;		/* #611 */
	}
	iommu_record_interrupt(index, &interrupt);
	iommu_record_registers(index, (uint64_t)(uintptr_t)regs);
}

int iommu_amd_read(void)
{
	const struct ivrs_table *ivrs;
	const uint8_t *p, *end, *first_block;
	unsigned first_unit;
	int exact;

	ivrs = (const struct ivrs_table *)acpi_find_table("IVRS");
	if (ivrs == 0)
		return 0;

	if (ivrs->header.length < sizeof(*ivrs))
		return 0;

	/*
	 * ⚠️ -1 for the interrupt-remapping claim, meaning THE TABLE DOES NOT
	 * SAY, and no x2apic objection because the IVRS makes none.  AMD's
	 * table states which wide-id modes are SUPPORTED rather than asking
	 * that they be avoided, so answering "no" to either would be this
	 * reader asserting something no firmware wrote -- and the first version
	 * did exactly that, which made the cross-check against the engines
	 * report a disagreement on every AMD boot.
	 */
	iommu_record_platform(IVINFO_PA_SIZE(ivrs->iv_info), -1, 0);

	first_unit = iommu_unit_count();
	exact = 1;

	first_block = (const uint8_t *)ivrs + sizeof(*ivrs);
	p = first_block;
	end = (const uint8_t *)ivrs + ivrs->header.length;

	while (p + sizeof(struct ivrs_block) <= end) {
		const struct ivrs_block *b = (const struct ivrs_block *)p;

		if (b->length < sizeof(*b) || p + b->length > end) {
			exact = 0;
			break;
		}

		if (is_ivhd(b->type)
		    && b->length >= sizeof(struct ivhd_header)) {
			const struct ivhd_header *h = (const void *)p;
			unsigned at = b->type == IVRS_IVHD_10
				    ? IVHD_ENTRIES_10 : IVHD_ENTRIES_11;
			int index;

			if (b->length < at) {
				exact = 0;
			} else if (b->type != highest_type_for(first_block, end,
							       h->base)) {
				/*
				 * The same engine again, for an older reader.
				 * Stepped over, not recorded -- and it is
				 * still walked past by its own length, so the
				 * cursor check keeps meaning what it means.
				 */
			/*
			 * ⚠️ Window size zero, meaning THE TABLE DID NOT SAY.
			 * An IVHD gives a base and no extent, where a DRHD
			 * gives both -- so writing 4096 here would be putting
			 * this reader's guess in a field whose other filler
			 * puts the firmware's statement, and nothing
			 * downstream could tell the two apart.
			 */
			} else if ((index = iommu_record_unit(h->segment,
						h->base, 0,
						entries_say_all(p + at,
								p + b->length)))
				   >= 0) {
				if (!read_entries(p + at, p + b->length,
						  h->segment))
					exact = 0;

				/*
				 * Confirmed here rather than in a second walk
				 * over the same blocks.  The index is in hand;
				 * a separate pass would have to rediscover it
				 * by repeating this filter, which is a second
				 * copy of a rule that has already been wrong
				 * once.
				 */
				confirm_engine((unsigned)index, h);
			}
		} else if (b->type == IVRS_IVMD_ALL || b->type == IVRS_IVMD_ONE
			   || b->type == IVRS_IVMD_RANGE) {
			struct iommu_ivmd m;

			/*
			 * #610: with its segment, what its flags let a device
			 * do there, and whether it is for every device -- all
			 * three were dropped.  One shorter than its thirty-two
			 * bytes is a structure this walk could not read, and
			 * makes it inexact, as a short RMRR does (#683).
			 */
			if (!iommu_amd_ivmd(p, p + b->length, &m))
				exact = 0;
			else if (iommu_record_reserved(m.segment, m.base,
						       m.limit, m.access,
						       m.every) >= 0
				 && !m.every)
				device_range(m.segment, m.first, m.last,
					     IOMMU_SCOPE_ENDPOINT, 0, 0,
					     AMD_NO_ALIAS, record_scope, 0);
		}

		p += b->length;
	}

	if (p != end)
		exact = 0;

	if (iommu_unit_count() == first_unit) {
		iommu_record_reset();
		return 0;
	}

	iommu_record_walk(exact);

	return 1;
}

/*
 * ── #598: the interrupt remapping table entry ────────────────────────
 *
 * Rev 3.11 §2.2.5.1, Figure 15 and Table 20, the basic format:
 *
 *	0	RemapEn		1 remapped, 0 target aborted
 *	1	SupIOPF		suppress the IO_PAGE_FAULT event
 *	4:2	IntType		000b fixed, 001b arbitrated
 *	5	RqEoi		an EOI cycle is required
 *	6	DM		1 logical, 0 physical
 *	7	GuestMode	0 for this format (Figure 18 is the other)
 *	15:8	Destination	an APIC id, eight bits
 *	23:16	Vector
 *	31:24	Reserved
 *
 * ⚠️ Eight bits of destination and nothing more.  An x2APIC id needs the
 * 128-bit format below and XTEn in the control register -- so a wider id is
 * refused by this encoder, not truncated into somebody else's; and so is FFH,
 * which in physical mode is every processor (LAPIC_XAPIC_ID_MAX, #659).
 */
#define	AMD_IRTE_REMAP_EN	(1u << 0)
#define	AMD_IRTE_SUP_IOPF	(1u << 1)
#define	AMD_IRTE_INT_TYPE_MASK	(7u << 2)
#define	AMD_IRTE_RQ_EOI		(1u << 5)
#define	AMD_IRTE_DM		(1u << 6)
#define	AMD_IRTE_GUEST_MODE	(1u << 7)
#define	AMD_IRTE_RSVD		(0xFFu << 24)

int iommu_amd_irte(const struct iommu_irte *e, uint32_t *out)
{
	if (e == 0 || out == 0 || e->destination > LAPIC_XAPIC_ID_MAX)
		return 0;

	*out = AMD_IRTE_REMAP_EN
	     | ((uint32_t)e->destination << 8)
	     | ((uint32_t)e->vector << 16);
	return 1;
}

int iommu_amd_irte_decode(uint32_t in, struct iommu_irte *out)
{
	if (!(in & AMD_IRTE_REMAP_EN))
		return 0;

	if (in & (AMD_IRTE_RSVD | AMD_IRTE_GUEST_MODE | AMD_IRTE_INT_TYPE_MASK
		  | AMD_IRTE_RQ_EOI | AMD_IRTE_DM | AMD_IRTE_SUP_IOPF))
		return -1;

	out->vector = (uint8_t)((in >> 16) & 0xFF);
	out->destination = (in >> 8) & 0xFF;
	out->level = 0;
	out->source = 0;
	out->buses = 0;
	return 1;
}

/*
 * ── #659: the 128-bit entry, GuestMode clear ─────────────────────────
 *
 * Rev 3.11 §2.2.5.3, Figure 19: the format every entry has once GAEn is set,
 * which x2APIC mode requires ("Even if Guest Virtual APIC will not be used,
 * software must set MMIO 0x18[GAEn]=1 ... with IRTE[GuestMode]=0").  The low
 * word keeps the basic entry's bits 7:0 and widens the destination:
 *
 *	low	0	RemapEn		as in the basic format
 *		1	SupIOPF
 *		4:2	IntType		000b fixed
 *		5	RqEoi
 *		6	DM		0 physical
 *		7	GuestMode	0: this figure, not Figure 20
 *		31:8	Destination[23:0]
 *		63:32	Reserved
 *	high	7:0	Vector		(bits 71:64)
 *		55:8	Reserved	(bits 119:72)
 *		63:56	Destination[31:24] (bits 127:120)
 *
 * "Destination[31:8] are reserved and MSZ when MMIO 0x30[XTSup]=0 or MMIO
 * 0x18[XTEn]=0", so `x2apic' -- XTEn -- decides how wide the destination may
 * be, and with it clear an id above LAPIC_XAPIC_ID_MAX is refused here as it
 * is by the basic encoder.
 */
#define	AMD_IRTE_GA_LO_RSVD	0xFFFFFFFF00000000ULL
#define	AMD_IRTE_GA_LO_DEST_HI	0x00000000FFFF0000ULL	/* Destination[23:8] */
#define	AMD_IRTE_GA_HI_RSVD	0x00FFFFFFFFFFFF00ULL
#define	AMD_IRTE_GA_HI_DEST	0xFF00000000000000ULL	/* Destination[31:24] */

int iommu_amd_irte_ga(const struct iommu_irte *e, int x2apic, uint64_t out[2])
{
	if (e == 0 || out == 0
	    || (!x2apic && e->destination > LAPIC_XAPIC_ID_MAX))
		return 0;

	out[0] = AMD_IRTE_REMAP_EN
	       | ((uint64_t)(e->destination & 0xFFFFFFu) << 8);
	out[1] = (uint64_t)e->vector
	       | ((uint64_t)(e->destination >> 24) << 56);
	return 1;
}

int iommu_amd_irte_ga_decode(const uint64_t in[2], int x2apic,
			     struct iommu_irte *out)
{
	if (!(in[0] & AMD_IRTE_REMAP_EN))
		return 0;

	if ((in[0] & (AMD_IRTE_GA_LO_RSVD | AMD_IRTE_GUEST_MODE
		      | AMD_IRTE_INT_TYPE_MASK | AMD_IRTE_RQ_EOI
		      | AMD_IRTE_DM | AMD_IRTE_SUP_IOPF))
	    || (in[1] & AMD_IRTE_GA_HI_RSVD)
	    || (!x2apic && ((in[0] & AMD_IRTE_GA_LO_DEST_HI)
			    || (in[1] & AMD_IRTE_GA_HI_DEST))))
		return -1;

	out->vector = (uint8_t)(in[1] & 0xFF);
	out->destination = (uint32_t)((in[0] >> 8) & 0xFFFFFFu)
			 | (uint32_t)((in[1] >> 56) << 24);
	out->level = 0;
	out->source = 0;
	out->buses = 0;
	return 1;
}

/*
 * ── #598: the device table entry's interrupt half ────────────────────
 *
 * Rev 3.11 Table 7, the third word of the entry (bits 191:128):
 *
 *	0	IV		interrupt map valid
 *	4:1	IntTabLen	2^n entries; 11xxb reserved
 *	5	IG		do not log unmapped interrupts
 *	51:6	root		the table, aligned to 128 bytes
 *	56	InitPass, 57 EIntPass, 58 NMIPass
 *	61:60	IntCtl		00b abort, 01b forward unmapped, 10b remap
 *	62	Lint0Pass, 63 Lint1Pass
 *
 * ⚠️ ablations/598-intctl-forward.patch writes IntCtl 01b, which forwards
 * every fixed interrupt unmapped with IV set and a valid table in place: a
 * table written, read back correctly and never consulted -- the shape of
 * QEMU's dma-remap default.  The interrupt check must catch the word.
 */

#define	AMD_DTE_INT_IV		(1ULL << 0)
#define	AMD_DTE_INT_LEN_SHIFT	1
#define	AMD_DTE_INT_LEN_MASK	(0xFULL << 1)
#define	AMD_DTE_INT_IG		(1ULL << 5)
#define	AMD_DTE_INT_ROOT_MASK	0x000FFFFFFFFFFFC0ULL	/* bits 51:6 */
#define	AMD_DTE_INT_PASS_MASK	((7ULL << 56) | (3ULL << 62))
#define	AMD_DTE_INT_CTL_SHIFT	60
#define	AMD_DTE_INT_CTL_MASK	(3ULL << 60)
#define	AMD_DTE_INT_CTL_FORWARD	1ULL
#define	AMD_DTE_INT_CTL_REMAP	2ULL

/*
 * #684: the pass bits of a device's interrupt word, from its DTE setting byte
 * (Rev 3.11 Table 106, whose fields "are defined in Table 7"): INITPass,
 * EIntPass and NMIPass, bits 0-2 of the byte, are bits 56-58 of the word, and
 * Lint0Pass and Lint1Pass, bits 6 and 7, are 62 and 63.  SysMgt (5:4) belongs
 * to the entry's translation half, and ATCPermit (3) is a word to software,
 * no field of the entry.
 */
uint64_t iommu_amd_dte_pass(uint8_t setting)
{
	return ((uint64_t)(setting & 0x7u) << 56)
	     | ((uint64_t)((setting >> 6) & 0x3u) << 62);
}

int iommu_amd_dte_interrupts(uint64_t table_pa, unsigned log2_entries,
			     uint64_t dte[4])
{
	/*
	 * ⚠️ The field holds bits 51:6 and the table must be aligned to 128
	 * bytes, so the field can say an address the table may not start at.
	 * The check against the field alone accepted 0x...40, and the
	 * interrupt check refused it on the first boot.
	 */
	if (dte == 0 || log2_entries > 11 || (table_pa & 0x7FULL) != 0
	    || (table_pa & ~AMD_DTE_INT_ROOT_MASK) != 0)
		return 0;

	dte[2] = AMD_DTE_INT_IV
	       | ((uint64_t)log2_entries << AMD_DTE_INT_LEN_SHIFT)
	       | table_pa
	       | (AMD_DTE_INT_CTL_REMAP << AMD_DTE_INT_CTL_SHIFT);
	return 1;
}

int iommu_amd_dte_interrupts_decode(const uint64_t dte[4], uint64_t *table_pa,
				    unsigned *log2_entries)
{
	uint64_t w = dte[2];
	uint64_t ctl = (w & AMD_DTE_INT_CTL_MASK) >> AMD_DTE_INT_CTL_SHIFT;
	unsigned len = (unsigned)((w & AMD_DTE_INT_LEN_MASK)
				  >> AMD_DTE_INT_LEN_SHIFT);

	/* Table 10: with IV clear, every interrupt passes unmapped. */
	if (!(w & AMD_DTE_INT_IV))
		return 0;

	/* "IntCtl=11b is reported as an event when IV=1", and 11xxb too. */
	if (ctl == 3 || len > 11)
		return -1;
	/*
	 * #684: the pass bits are the IVRS's, carried into each device's word
	 * by the prepare, and say nothing of the table; IG this kernel never
	 * sets.
	 */
	if (w & AMD_DTE_INT_IG)
		return -1;

	/* A root the field can hold and the table may not start at. */
	if (w & (1ULL << 6))
		return -1;

	if (ctl == AMD_DTE_INT_CTL_FORWARD)
		return 0;
	if (ctl != AMD_DTE_INT_CTL_REMAP)
		return -1;	/* 00b, every fixed interrupt aborted */

	*table_pa = w & AMD_DTE_INT_ROOT_MASK;
	*log2_entries = len;
	return 1;
}

/*
 * ── #598: the interrupt tables, built and read back ──────────────────
 *
 * Rev 3.11 §2.2.5: the table belongs to the DEVICE -- its root is in the
 * device's entry (Table 7) -- and the index is the message's data, bits 10:0.
 * This kernel's data is the vector, so every table has 256 entries and entry
 * N will deliver vector N (<cpu/iommu_backend.h>).  An index past the end is
 * refused like an empty entry (Table 44), and that is where an arbitrated
 * message's 256-511 lands.
 *
 * Built now: a table for each source the IVRS names in a special entry -- the
 * I/O APIC, the HPET -- and ONE CLOSED TABLE for every other device to point
 * at.  🔑 That one answers "and a device nobody gave an interrupt?": with IV
 * set and an empty table its every message is refused AND logged, an
 * IO_PAGE_FAULT with I set, where IV clear passes it unmapped -- today's hole.
 * Every PCI function present gets a table of its own when remapping is asked
 * for (iommu_amd_ir_prepare(), below).
 *
 * Four tables to a frame: a table is a kilobyte, and starting on a kilobyte
 * gives the 128-byte alignment for nothing.  #659: or one, when the tables are
 * built for x2APIC ids -- amd_x2apic -- whose entries are the 128-bit ones
 * (Figure 19), sixteen bytes each; the same 256 entries, indexed the same way.
 *
 * 🔴 Nothing points at them until remapping is prepared: only then is a device
 * table entry's interrupt half written, and an INVALIDATE_INTERRUPT_TABLE ever
 * sent.
 */
#define	AMD_IRT_ENTRIES		256u
#define	AMD_IRT_TABLES		256u
/* AMD_CMD_INVALIDATE_INTR is with the other commands (#611). */

static int	amd_x2apic;		/* #659: 128-bit entries, XTEn */

/* Bytes in an entry, four or sixteen, and so in a table. */
static unsigned amd_irte_bytes(void)
{
	return amd_x2apic ? 16u : 4u;
}

static struct {
	uint16_t	device;		/* the DeviceID its messages carry, or
					   its group's name (#1179) */
	uint8_t		kinds;		/* 1 << IOMMU_SCOPE_*, for each kind
					   of source sending them */
	uint64_t	table;
} amd_irt[AMD_IRT_TABLES];

static unsigned	amd_irt_count;
static uint64_t	amd_irt_closed;
static uint64_t	amd_irt_frame;		/* the frame tables are cut from */
static unsigned	amd_irt_in_frame;	/* ... and how many it holds     */

/*
 * A table written refusing and read back as written, counted into `t'.
 * Zero when there is no frame.
 */
static uint64_t amd_irt_table(struct iommu_interrupt_tables *t)
{
	unsigned words = amd_irte_bytes() / 4u;	/* in an entry */
	unsigned bytes = AMD_IRT_ENTRIES * amd_irte_bytes();
	volatile uint32_t *e;
	uint64_t pa;

	if (amd_irt_frame == 0 || amd_irt_in_frame == 4096u / bytes) {
		amd_irt_frame = boot_frame_alloc();
		amd_irt_in_frame = 0;
		if (amd_irt_frame == 0)
			return 0;
		t->frames++;
	}
	pa = amd_irt_frame + (uint64_t)amd_irt_in_frame++ * bytes;

	e = (volatile uint32_t *)(uintptr_t)phys_to_direct(pa);
	for (unsigned i = 0; i < AMD_IRT_ENTRIES * words; i++)
		e[i] = 0;

	for (unsigned i = 0; i < AMD_IRT_ENTRIES; i++) {
		uint32_t any = 0;

		for (unsigned w = 0; w < words; w++)
			any |= e[i * words + w];
		if (any == 0)
			t->entries++;
		else
			t->wrong++;
	}

	t->tables++;
	return pa;
}

/* Which table belongs to `device', which is its group's, or -1. */
static int amd_irt_find(uint16_t device)
{
	uint16_t name = iommu_group_of(device);

	for (unsigned k = 0; k < amd_irt_count; k++)
		if (amd_irt[k].device == name)
			return (int)k;
	return -1;
}

/*
 * A table for `device' unless one has its DeviceID already, and `kind' --
 * an IOMMU_SCOPE_* -- among the sources it serves.  Zero when there is no
 * room or no frame.
 */
static int amd_irt_add(uint16_t device, uint8_t kind,
		       struct iommu_interrupt_tables *t)
{
	int k = amd_irt_find(device);
	uint64_t pa;

	if (k >= 0) {
		amd_irt[k].kinds |= (uint8_t)(1u << kind);
		return 1;
	}
	if (amd_irt_count == AMD_IRT_TABLES)
		return 0;

	pa = amd_irt_table(t);
	if (pa == 0)
		return 0;

	amd_irt[amd_irt_count].device = iommu_group_of(device);
	amd_irt[amd_irt_count].kinds = (uint8_t)(1u << kind);
	amd_irt[amd_irt_count].table = pa;
	amd_irt_count++;
	return 1;
}

/*
 * A source the IVRS names, counted by kind once for its DeviceID -- the one
 * thing the engine tells messages apart by, and so the one a table belongs
 * to.  Two kinds can share one: pavillion's IVRS names its HPET and its
 * first I/O APIC both 00:14.0, and counting tables called that 1 I/O APIC of
 * the 2 it names.  The same source named twice, by an engine in two IVHD
 * blocks, counts once.
 */
static int amd_irt_source(const struct iommu_scope *s,
			  struct iommu_interrupt_tables *t)
{
	uint16_t device = (uint16_t)((s->bus << 8) | (s->dev << 3) | s->func);
	unsigned before = amd_irt_count;
	int k = amd_irt_find(device);

	if (k >= 0 && (amd_irt[k].kinds & (1u << s->kind)))
		return 1;
	if (!amd_irt_add(device, s->kind, t))
		return 0;

	if (amd_irt_count > before)
		t->named++;
	if (s->kind == IOMMU_SCOPE_IOAPIC)
		t->ioapics++;
	else
		t->hpets++;
	return 1;
}

int iommu_amd_irt_build(int x2apic)
{
	struct iommu_interrupt_tables t = { 0 };
	int ok = 1;

	/* #659: every table in one format, decided before the first. */
	amd_x2apic = t.x2apic = x2apic != 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++)
		if (iommu_unit(i)->answered
		    && iommu_unit(i)->interrupt_remapping)
			t.engines++;

	for (unsigned i = 0; i < iommu_unit_count() && t.engines && ok; i++) {
		const struct iommu_unit *u = iommu_unit(i);

		for (unsigned s = 0; s < u->scope_count && ok; s++) {
			const struct iommu_scope *sc =
				iommu_scope(u->scope_first + s);

			if (sc->kind == IOMMU_SCOPE_IOAPIC
			    || sc->kind == IOMMU_SCOPE_HPET)
				ok = amd_irt_source(sc, &t);
		}
	}

	if (t.engines && ok) {
		amd_irt_closed = amd_irt_table(&t);
		ok = amd_irt_closed != 0;
	}

	iommu_record_interrupt_tables(&t);
	return t.engines && ok && t.wrong == 0;
}

/*
 * ── #598 phases 4 and 5: remapping on AMD ────────────────────────────
 *
 * No switch.  Rev 3.11 has no global enable for remapping, only each device's
 * entry -- IV, IntTabLen, the table's root, IntCtl -- and an engine that is
 * on to read them.  So remapping is the interrupt half of all 65536 entries,
 * written while the engine is OFF and read back:
 *
 *  - every PCI function present gets a table of its own, empty, so that a
 *    slot given to it later is one entry written -- nothing allocated, no
 *    device table entry rewritten, on a path that may be an RPC holding a
 *    lock;
 *  - each source the IVRS names keeps the table phase 3 built for it;
 *  - every other DeviceID points at the closed table.
 *
 * IV set and IntCtl 10b everywhere, so a message from any device is remapped
 * or refused and never passed unmapped.  The words a source writes do not
 * change: its data is the vector, and the vector is the index
 * (<cpu/iommu_backend.h>).
 *
 * ⚠️ An engine already on may have cached entries, which would need
 * forgetting one DeviceID at a time; the boot never needs that, because it
 * prepares before translation turns the engine on, and a call that finds it on
 * refuses.
 *
 * #1179: and one table for all the functions of a group, which each id of it
 * points at.  A message is looked up in the table of the id it carries, that of
 * a bridge or of no function at all where an alias entry of the IVRS or a
 * bridge says so; and no two slots have one vector, so none is another's there.
 */
static int	amd_prepared;
static int	amd_remapping;
static int	amd_prepare_wrote;	/* #677: entries written, maybe failed */

/*
 * #659: whether the engine is to read the 128-bit entries with 32-bit ids:
 * the tables were built so, and prepared -- an engine translation turns on
 * with nothing prepared remaps nothing, and keeps the reset format.
 */
static int amd_ir_x2apic(void)
{
	return amd_x2apic && amd_prepared;
}

static int amd_prepare_fail(const struct iommu_interrupt_tables *t)
{
	iommu_record_interrupt_tables(t);
	return 0;
}

/*
 * #684: the scopes whose DTE setting passes something, gathered once per
 * prepare, and the pass bits they give a DeviceID, ORed: a DeviceID can be
 * named twice -- pavillion's 00:14.0 by its HPET's entry, setting 0, and its
 * I/O APIC's, D7h -- and an entry does not take away what another gives.
 * Every bit was written clear before, the I/O APIC's NMI, INIT, ExtInt and
 * LINT among them, so with interrupts remapped an NMI from the FCH was
 * target-aborted. Segment 0 alone: that is the one device table there is.
 */
uint64_t iommu_amd_pass_for(const struct iommu_scope *s, unsigned n,
			    uint16_t id)
{
	uint64_t pass = 0;

	for (unsigned i = 0; i < n; i++) {
		uint16_t first = (uint16_t)((s[i].bus << 8) | (s[i].dev << 3)
					    | s[i].func);
		uint16_t last = (uint16_t)((s[i].last_bus << 8)
					   | (s[i].last_dev << 3)
					   | s[i].last_func);

		if (s[i].segment == 0 && id >= first && id <= last)
			pass |= iommu_amd_dte_pass(s[i].setting);
	}
	return pass;
}

static struct iommu_scope	amd_pass_scope[IOMMU_MAX_SCOPES];
static unsigned			amd_pass_scopes;

static void amd_pass_gather(void)
{
	const struct iommu_scope *s;

	amd_pass_scopes = 0;
	for (unsigned k = 0; (s = iommu_scope(k)) != 0
			     && amd_pass_scopes < IOMMU_MAX_SCOPES; k++)
		if (s->segment == 0 && iommu_amd_dte_pass(s->setting) != 0)
			amd_pass_scope[amd_pass_scopes++] = *s;
}

static uint64_t amd_pass_of(uint16_t id)
{
	return iommu_amd_pass_for(amd_pass_scope, amd_pass_scopes, id);
}

int iommu_amd_ir_prepare(void)
{
	const struct iommu_tables *dtab = iommu_tables();
	struct iommu_interrupt_tables t = *iommu_interrupt_tables();
	volatile uint64_t *dt;
	uint64_t dte[AMD_DTE_WORDS], closed;

	if (amd_prepared)
		return 1;
	if (dtab->root == 0 || amd_irt_closed == 0 || iommu_translating())
		return 0;

	for (unsigned bus = 0; bus < 256u; bus++)
		for (unsigned d = 0; d < 32u; d++)
			for (unsigned f = 0; f < 8u; f++)
				if (pci_cfg_read(0, (uint8_t)bus, (uint8_t)d,
						 (uint8_t)f, PCI_VENDOR_ID)
				    != 0xFFFFFFFFu
				    && !amd_irt_add((uint16_t)((bus << 8)
							       | (d << 3) | f),
						    IOMMU_SCOPE_ENDPOINT, &t))
					return amd_prepare_fail(&t);

	if (!iommu_amd_dte_interrupts(amd_irt_closed, 8, dte))
		return amd_prepare_fail(&t);
	closed = dte[2];

	amd_pass_gather();		/* #684 */
	dt = (volatile uint64_t *)(uintptr_t)phys_to_direct(dtab->root);
	amd_prepare_wrote = 1;		/* #677: undone if anything refuses */
	for (unsigned id = 0; id < AMD_DEVICE_IDS; id++)
		dt[id * AMD_DTE_WORDS + 2] = closed | amd_pass_of((uint16_t)id);

	for (unsigned k = 0; k < amd_irt_count; k++) {
		if (!iommu_amd_dte_interrupts(amd_irt[k].table, 8, dte))
			return amd_prepare_fail(&t);
		dt[amd_irt[k].device * AMD_DTE_WORDS + 2] = dte[2]
			| amd_pass_of(amd_irt[k].device);
	}
	for (unsigned i = 0; i < iommu_groups()->n; i++) {	/* #1179 */
		uint16_t id = iommu_groups()->id[i];
		int k = amd_irt_find(id);

		if (k >= 0 && iommu_amd_dte_interrupts(amd_irt[k].table, 8, dte))
			dt[id * AMD_DTE_WORDS + 2] = dte[2] | amd_pass_of(id);
	}
	amd_devtab_written(dt, 0, AMD_DEVICE_IDS);	/* C7 */

	for (unsigned id = 0; id < AMD_DEVICE_IDS; id++) {
		int k = amd_irt_find((uint16_t)id);
		uint64_t want = closed;

		if (k >= 0 && iommu_amd_dte_interrupts(amd_irt[k].table, 8,
							dte))
			want = dte[2];
		want |= amd_pass_of((uint16_t)id);	/* #684 */
		if (dt[id * AMD_DTE_WORDS + 2] != want)
			t.wrong++;
	}

	iommu_record_interrupt_tables(&t);
	if (t.wrong != 0)
		return 0;

	amd_prepared = 1;
	return 1;
}

/*
 * #677: the prepare undone, where remapping was refused after it.  Every
 * entry's interrupt half goes back to what the build wrote, the passthrough's,
 * IV clear: an entry left saying "remap through this table", pointing at a
 * table with no entry for anything, refuses every interrupt of its device once
 * the engine is on -- and under QEMU at once, whose amdvi_int_remap_msi() asks
 * the entry's IV and not IommuEn.  Rev 3.11 §2.2.2.2 asks for
 * INVALIDATE_DEVTAB_ ENTRY after such a change where IV was 1: an engine on is
 * told to forget everything; one off reads nothing, and the next enable
 * invalidates every cache (#611).  Answers whether the undoing held.
 */
int iommu_amd_ir_unprepare(void)
{
	const struct iommu_tables *dtab = iommu_tables();
	volatile uint64_t *dt;
	uint64_t pass[AMD_DTE_WORDS];

	if (!amd_prepared && !amd_prepare_wrote)
		return 1;
	if (dtab->root == 0)
		return 0;

	dt = (volatile uint64_t *)(uintptr_t)phys_to_direct(dtab->root);
	iommu_amd_dte_passthrough(IOMMU_DOMAIN_PASSTHROUGH, pass);
	for (unsigned id = 0; id < AMD_DEVICE_IDS; id++)
		dt[id * AMD_DTE_WORDS + 2] = pass[2];
	amd_devtab_written(dt, 0, AMD_DEVICE_IDS);	/* C7 */
	amd_prepared = 0;
	amd_prepare_wrote = 0;
	amd_remapping = 0;

	if (!iommu_translating())
		return 1;
	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);

		if (!u->answered || u->register_va == 0
		    || !amd_invalidate_all(i, (volatile uint8_t *)(uintptr_t)
					   u->register_va, dtab))
			return 0;
	}
	return 1;
}

/*
 * #677: a boot that turns no engine on, whose every pin and slot is sent in
 * the old format: an engine a predecessor left on -- IommuEn set, its device
 * table whatever that predecessor wrote -- would go on remapping them through
 * tables nobody here knows, so it is turned off, IommuEn, CmdBufEn and
 * EventLogEn together, and counted.  What #659 does for Intel.  With
 * translation on the engine is this kernel's, its entries' interrupt halves
 * passing through, and nothing is looked at.
 */
static unsigned	amd_ir_found_on;

unsigned iommu_amd_ir_found_on(void)
{
	return amd_ir_found_on;
}

void iommu_amd_ir_off_inherited(void)
{
	if (iommu_translating())
		return;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs =
			(volatile uint8_t *)(uintptr_t)u->register_va;
		uint64_t control;

		if (!u->answered || regs == 0)
			continue;
		control = *(volatile uint64_t *)(regs + AMD_REG_CONTROL);
		if (!(control & AMD_CTL_IOMMU_EN))
			continue;
		amd_ir_found_on++;
		*(volatile uint64_t *)(regs + AMD_REG_CONTROL) = control
			& ~(AMD_CTL_IOMMU_EN | AMD_CTL_CMDBUF_EN
			    | AMD_CTL_EVENTLOG_EN);
		(void) amd_engine_stopped(regs);
	}
}

/* Engines on that this kernel did not turn on, by their own Control word. */
unsigned iommu_amd_ir_running(void)
{
	unsigned on = 0;

	if (iommu_translating())
		return 0;
	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs =
			(volatile uint8_t *)(uintptr_t)u->register_va;

		if (u->answered && regs != 0
		    && (*(volatile uint64_t *)(regs + AMD_REG_CONTROL)
			& AMD_CTL_IOMMU_EN))
			on++;
	}
	return on;
}

/*
 * Remapping is on once the engine is: the entries say so already.  Answers
 * how many engines remap.
 */
unsigned iommu_amd_ir_enable(void)
{
	if (!amd_prepared || !iommu_translating())
		return 0;

	amd_remapping = 1;
	return iommu_unit_count();
}

int iommu_amd_remapping(void)
{
	return amd_remapping;
}

/*
 * One entry of `device''s table, then every engine told to forget the
 * interrupts of every id that sends through it.  One 32-bit store is the whole
 * basic entry -- `e[0]''s low half -- and one 16-byte store the whole 128-bit
 * one (#659, iommu_store_entry16()); the engine's interrupt table walks are
 * always coherent (§2.2.5), so nothing is flushed.
 */
static int amd_irt_write(uint16_t device, uint8_t vector, const uint64_t e[2])
{
	const struct iommu_tables *t = iommu_tables();
	const uint16_t *ids;
	unsigned n = iommu_groups_ids(iommu_groups(), &device, &ids);
	uint64_t base;
	int k = amd_irt_find(device);

	if (k < 0 || n == 0)
		return 0;

	base = phys_to_direct(amd_irt[k].table);
	if (!amd_x2apic)
		((volatile uint32_t *)(uintptr_t)base)[vector] = (uint32_t)e[0];
	else if (!iommu_store_entry16((volatile uint64_t *)(uintptr_t)
				      (base + (uint64_t)vector * 16u), e))
		return 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		uint64_t cmds[AMD_INVALIDATE_BATCH][2];

		if (u->register_va == 0)
			return 0;
		for (unsigned at = 0; at < n; ) {
			unsigned c;

			for (c = 0; c < AMD_INVALIDATE_BATCH && at < n; c++, at++) {
				cmds[c][0] = AMD_CMD_INVALIDATE_INTR | ids[at];
				cmds[c][1] = 0;
			}
			if (!amd_send(i, (volatile uint8_t *)(uintptr_t)
				      u->register_va, t,
				      (const uint64_t (*)[2])cmds, c))
				return 0;
		}
	}
	return 1;
}

/*
 * #684: whether the entry for `vector' in `device''s table is live, read from
 * the table -- RemapEn, bit 0 in both formats (Rev 3.11 Tables 20, 22) -- and
 * not from what a write answered.
 */
int iommu_amd_entry_live(uint16_t device, uint8_t vector)
{
	uint64_t base;
	int k = amd_irt_find(device);

	if (k < 0)
		return 0;
	base = phys_to_direct(amd_irt[k].table);
	if (!amd_x2apic)
		return (((volatile uint32_t *)(uintptr_t)base)[vector] & 1u) != 0;
	return (((volatile uint64_t *)(uintptr_t)
		 (base + (uint64_t)vector * 16u))[0] & 1u) != 0;
}

int iommu_amd_remap_entry(uint16_t device, uint8_t vector, uint32_t apic_id)
{
	struct iommu_irte e = { vector, apic_id, 0, 0, 0 };
	uint64_t w[2] = { 0, 0 };
	uint32_t basic;

	if (amd_x2apic) {
		if (!iommu_amd_irte_ga(&e, 1, w))
			return 0;
	} else {
		if (!iommu_amd_irte(&e, &basic))
			return 0;
		w[0] = basic;
	}
	return amd_irt_write(device, vector, w);
}

/*
 * #684: answers whether the entry is gone -- written empty and out of the
 * engine's cache.  It dropped its own failure, and a slot whose entry was
 * still live went back to be handed out.
 */
int iommu_amd_forget_entry(uint16_t device, uint8_t vector)
{
	const uint64_t none[2] = { 0, 0 };

	return amd_irt_write(device, vector, none);
}
