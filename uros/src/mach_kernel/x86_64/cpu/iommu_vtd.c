/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Intel VT-d, read out of the DMAR (#432, stage 1).
 *
 * Finds the remapping engines this machine has, what they cover, and what the
 * firmware says must keep working across the handover -- and then asks each
 * engine's own registers whether the table was telling the truth.
 *
 * 🔑 That last step is what makes this more than a table dump.  A misparsed
 * table produces plausible numbers by construction: they are real bytes from a
 * real table, read one field over.  A base address read one field over names
 * nothing, and nothing reads back as all-ones -- so the version register
 * either says 1.0 or the walk was wrong, and there is no third answer.
 */

#include <stdint.h>

#include <cpu/acpi.h>
#include <cpu/iommu_backend.h>
#include <cpu/lapic.h>		/* LAPIC_XAPIC_ID_MAX, #659 */
#include <cpu/pci_cfg.h>
#include <cpu/pci_tree.h>	/* a scope's path, #610 */
#include <pmap/bootmem.h>
#include <pmap/layout.h>
#include <pmap/pmap.h>
#include <sync/lock.h>		/* hw_lock: each queue's own, #598 */

#include <device/pci.h>		/* PCI_VENDOR_ID */

/* ------------------------------------------------------------------ */
/*  The table                                                           */
/* ------------------------------------------------------------------ */

/*
 * The DMAR's own header.
 *
 * `host_address_width' is one less than the number of address bits the
 * PLATFORM can DMA to, which is a different number from the one any individual
 * engine can translate -- the engines answer that themselves, below.
 */
struct dmar_table {
	struct acpi_header	header;
	uint8_t			host_address_width;
	uint8_t			flags;
	uint8_t			reserved[10];
} __attribute__((packed));

/*
 * bit 0 says the platform can remap interrupts.  ⚠️ Not that any engine will:
 * the engine's own ECAP has to agree, and #457's MSI-X table is only policed
 * when both do.
 *
 * bit 1 is the firmware asking us NOT to use x2APIC mode.  Recorded because
 * ignoring it on a machine whose interrupt remapping cannot express wide APIC
 * ids means interrupts that are accepted and delivered nowhere.
 */
#define	DMAR_FLAG_INTR_REMAP	0x1
#define	DMAR_FLAG_X2APIC_OPT_OUT 0x2
#define	DMAR_FLAG_DMA_CTRL_OPT_IN 0x4
#define	DMAR_FLAG_DMA_REMAP_OPT_OUT 0x8	/* #683, new in Rev 5.20 */

_Static_assert(sizeof(struct dmar_table) == 48,
	       "the DMAR header is forty-eight bytes before its structures");

/*
 * #659: bit 1 counts only beside bit 0 -- X2APIC_OPT_OUT "is valid only when
 * the INTR_REMAP field (bit 0) is Set" (Rev 5.20 §8.1).  Read alone, a DMAR
 * with no remapping and the bit set refused -2 under a hypervisor, where
 * x2APIC mode needs no remapping at all.
 */
int iommu_vtd_dmar_opts_out(uint8_t flags)
{
	return (flags & (DMAR_FLAG_INTR_REMAP | DMAR_FLAG_X2APIC_OPT_OUT))
	       == (DMAR_FLAG_INTR_REMAP | DMAR_FLAG_X2APIC_OPT_OUT);
}

/*
 * #683: bit 3, DMA_REMAP_OPT_OUT -- "Platform firmware may Set this field to
 * request system software to opt out of enabling DMA remapping (TE)" (Rev
 * 5.20 §8.1, the revision that adds it).  Read, said, and honoured: translation
 * is then left off, as #659 honours the x2APIC opt-out.
 */
int iommu_vtd_dmar_remap_opt_out(uint8_t flags)
{
	return (flags & DMAR_FLAG_DMA_REMAP_OPT_OUT) != 0;
}

struct dmar_entry {
	uint16_t	type;
	uint16_t	length;
} __attribute__((packed));

#define	DMAR_DRHD	0	/* an engine                                */
#define	DMAR_RMRR	1	/* memory a device must go on reaching      */
#define	DMAR_ATSR	2	/* root ports that support device-side TLBs */
#define	DMAR_RHSA	3	/* which NUMA node an engine is near        */
#define	DMAR_ANDD	4	/* a device named in AML rather than by BDF */

struct dmar_drhd {
	struct dmar_entry	entry;
	uint8_t			flags;
	uint8_t			size;
	uint16_t		segment;
	uint64_t		register_base;
	/* device scopes follow */
} __attribute__((packed));

#define	DRHD_INCLUDE_PCI_ALL	0x1

_Static_assert(sizeof(struct dmar_drhd) == 16, "a DRHD is sixteen bytes");

struct dmar_rmrr {
	struct dmar_entry	entry;
	uint16_t		reserved;
	uint16_t		segment;
	uint64_t		base;
	uint64_t		limit;		/* inclusive */
	/* device scopes follow */
} __attribute__((packed));

_Static_assert(sizeof(struct dmar_rmrr) == 24, "an RMRR is twenty-four bytes");

/*
 * A device scope, and then a path of (device, function) pairs.
 *
 * The path is why a scope is not simply a BDF.  A device behind bridges is
 * named by the bus the FIRST bridge is on and then one pair per hop, so
 * turning it into the address the device answers at means knowing each
 * bridge's secondary bus number: §8.3.1's pseudocode, which read_scopes()
 * follows through the PCI tree (#610).  See iommu_scope.located.
 */
struct dmar_scope {
	uint8_t		type;
	uint8_t		length;
	uint16_t	reserved;
	uint8_t		enumeration_id;
	uint8_t		start_bus;
	/* path: two bytes per hop */
} __attribute__((packed));

_Static_assert(sizeof(struct dmar_scope) == 6, "a device scope header is six bytes");

#define	DMAR_SCOPE_ENDPOINT	1
#define	DMAR_SCOPE_BRIDGE	2
#define	DMAR_SCOPE_IOAPIC	3
#define	DMAR_SCOPE_HPET		4
#define	DMAR_SCOPE_NAMESPACE	5

/* ------------------------------------------------------------------ */
/*  The registers                                                       */
/* ------------------------------------------------------------------ */

#define	VTD_VER		0x000		/* 32 bits */
#define	VTD_CAP		0x008		/* 64 bits */
#define	VTD_ECAP	0x010		/* 64 bits */

/*
 * CAP, as far as stage 1 needs it.
 *
 * MGAW is one less than the widest address the engine will translate.  SAGAW
 * is a bitmask of the page-table depths it will walk, and it is the field that
 * decides what stage 3 has to build -- an engine offered a depth it does not
 * support does not translate wrongly, it refuses the root pointer, and there
 * is nothing to read afterwards.
 */
#define	VTD_CAP_SAGAW(c)	(((c) >> 8) & 0x1F)
#define	VTD_CAP_MGAW(c)		((unsigned)(((c) >> 16) & 0x3F))

/*
 * ⚠️ CAP also says where the fault-recording registers are and how many there
 * are, and stage 3 needs both -- "a blocked DMA must produce a diagnosable
 * event" starts at that offset.  They are NOT decoded here.  The whole
 * register is kept raw in the unit's vendor_caps, so nothing is lost, and a
 * field decoded three stages before anything reads it is a number that agrees
 * with itself and with nothing else.
 */

/*
 * ECAP bit 0 is page-walk coherency: whether the engine's own reads of the
 * page tables snoop the processor caches.  When it is clear, every table this
 * kernel writes has to be flushed to memory before the engine is told about
 * it, which is a cost and an ordering rule rather than an optional
 * optimisation -- so it is worth knowing three stages early.
 */
#define	VTD_ECAP_COHERENT(e)	(((e) & 0x1) != 0)
#define	VTD_ECAP_IR(e)		((((e) >> 3) & 0x1) != 0)

/*
 * The rest of what ECAP says about remapping interrupts (#598), Rev 5.20
 * §11.4.3.  The last two are recent: an engine that blocks every message
 * while remapping is off, and one that remaps only in x2APIC mode.
 *
 * ⚠️ ablations/598-irreq-bit.patch reads IRREQ from EIMER's bit, and the
 * decode check must report the cases that tell the two apart as wrong.
 */
#define	VTD_ECAP_QI(e)		((((e) >> 1) & 0x1) != 0)
#define	VTD_ECAP_EIM(e)		((((e) >> 4) & 0x1) != 0)
#define	VTD_ECAP_EIMER(e)	((((e) >> 61) & 0x1) != 0)
#define	VTD_ECAP_IRREQ(e)	((((e) >> 62) & 0x1) != 0)

/*
 * The engine's version, split as the specification does.  A major version of
 * zero is not a version: it is what a read of nothing looks like once the
 * all-ones case has been taken out, and both are how a wrong base address
 * announces itself.
 */
#define	VTD_VER_MAJOR(v)	(((v) >> 4) & 0xF)

/*
 * Walk one structure's device scopes and hand each to the walk's scope callback
 * (#683: iommu_vtd_read()'s records it).
 *
 * `from' is the first byte after the structure's own fixed part and `end' the
 * byte after the structure.  A scope whose length does not advance the cursor
 * stops the walk rather than spinning on it -- the same rule read_madt() uses,
 * and for the same reason.
 */
static int read_scopes(const uint8_t *from, const uint8_t *end,
		       uint16_t segment, const struct iommu_vtd_dmar_walk *w)
{
	while (from + sizeof(struct dmar_scope) <= end) {
		const struct dmar_scope *s = (const struct dmar_scope *)from;
		const uint8_t *path = from + sizeof(*s);
		struct iommu_scope out;
		unsigned hops, hop;
		uint8_t bus = s->start_bus, last;

		if (s->length < sizeof(*s) || from + s->length > end)
			return 0;

		hops = (s->length - sizeof(*s)) / 2;

		out.kind = IOMMU_SCOPE_NAMESPACE;
		if (s->type == DMAR_SCOPE_ENDPOINT)
			out.kind = IOMMU_SCOPE_ENDPOINT;
		else if (s->type == DMAR_SCOPE_BRIDGE)
			out.kind = IOMMU_SCOPE_BRIDGE;
		else if (s->type == DMAR_SCOPE_IOAPIC)
			out.kind = IOMMU_SCOPE_IOAPIC;
		else if (s->type == DMAR_SCOPE_HPET)
			out.kind = IOMMU_SCOPE_HPET;

		out.enumeration_id = s->enumeration_id;
		out.segment = segment;
		out.depth = (uint8_t)hops;
		out.setting = 0;	/* #684: AMD's alone */
		out.aliased = 0;	/* #610: likewise */
		out.alias = 0;
		out.below_first = 0;
		out.below_last = 0;

		/*
		 * #610: down the path, each bridge's secondary bus being the
		 * bus of the pair after it, to the device itself.  Where one
		 * is not there the first pair is what is recorded, and
		 * `located' is clear: it was, whatever the depth, so a device
		 * behind bridges was neither covered nor given its reserved
		 * region.  A scope with no pairs at all names nothing, and is
		 * recorded as device zero function zero rather than being
		 * dropped, because dropping it would make the scope count
		 * disagree with the table.
		 */
		out.located = hops != 0;
		for (hop = 0; out.located && hop + 1u < hops; hop++)
			if (!w->behind(segment,
				       (uint16_t)((bus << 8)
						  | ((path[2 * hop] & 0x1F) << 3)
						  | (path[2 * hop + 1] & 0x7)),
				       &bus, &last, w->arg))
				out.located = 0;
		if (!out.located) {
			bus = s->start_bus;
			hop = 0;
		}
		out.bus = bus;
		out.dev = hops ? path[2 * hop] : 0;
		out.func = hops ? path[2 * hop + 1] : 0;

		if (out.kind == IOMMU_SCOPE_BRIDGE && out.located)
			(void) w->behind(segment,
					 (uint16_t)((bus << 8)
						    | ((out.dev & 0x1F) << 3)
						    | (out.func & 0x7)),
					 &out.below_first, &out.below_last,
					 w->arg);

		/* Intel names one device at a time; the range is a point. */
		out.last_bus = out.bus;
		out.last_dev = out.dev;
		out.last_func = out.func;

		w->scope(&out, w->arg);

		from += s->length;
	}

	return from == end;
}

/*
 * The two capability words, turned into the four things the description holds.
 *
 * Pure, and separate from the reading, so that iommu_decode_check() can run it
 * against a captured value whose right answer is known -- see the note in
 * <cpu/iommu_backend.h>.
 */
void iommu_vtd_decode(uint64_t cap, uint64_t ecap,
		      unsigned *address_bits, uint32_t *page_levels,
		      int *interrupt_remapping, int *coherent)
{
	unsigned sagaw = VTD_CAP_SAGAW(cap);
	uint32_t levels = 0;

	/*
	 * SAGAW is a SET of supported widths, one bit each, and only three of
	 * its five bits mean anything (Rev 5.20, CAP_REG bits 12:8):
	 *
	 *	bit 0  Reserved
	 *	bit 1  39-bit AGAW, 3-level page table
	 *	bit 2  48-bit AGAW, 4-level page table
	 *	bit 3  57-bit AGAW, 5-level page table
	 *	bit 4  Reserved
	 *
	 * 🔴 THIS LOOP RAN OVER ALL FIVE, mapping bit i to 2 + i levels, which
	 * is right for the three that exist and invents a two-level table for
	 * bit 0 and a six-level one for bit 4.  It was written from memory and
	 * checked against the only value we can produce -- QEMU's 0x06, which
	 * has both reserved bits CLEAR -- so the wrong half was never once
	 * exercised.  A decode verified only where it happens to be right.
	 *
	 * ⚠️ The reserved bits are ignored rather than refused, and that is a
	 * different judgement from AMD's HATS.  HATS is one encoded value, so
	 * a reserved encoding makes the whole field unreadable; SAGAW is a set,
	 * and a bit we do not understand does not spoil the ones we do.  What
	 * it does mean is that this kernel cannot build the depth that bit is
	 * claiming, which is exactly what leaving it out of the mask says.
	 */
	for (unsigned i = 1; i <= 3; i++)
		if (sagaw & (1u << i))
			levels |= 1u << (2 + i);

	*address_bits = VTD_CAP_MGAW(cap) + 1u;
	*page_levels = levels;
	*interrupt_remapping = VTD_ECAP_IR(ecap);
	*coherent = VTD_ECAP_COHERENT(ecap);
}

/*
 * What remapping interrupts would need from this engine (#598).
 *
 * ⚠️ Reported as read, not corrected.  §11.4.3 makes each of these imply the
 * one before it -- no IR without QI, no EIM without IR, no EIMER without EIM
 * -- so an engine reporting IR and no QI contradicts the document.  That is a
 * finding about the engine, and it becomes a refusal where remapping is turned
 * on, not a quiet repair here.
 */
void iommu_vtd_interrupt_decode(uint64_t ecap,
				struct iommu_interrupt_caps *out)
{
	out->can_forget = VTD_ECAP_QI(ecap);
	out->x2apic = VTD_ECAP_EIM(ecap);
	out->required = VTD_ECAP_IRREQ(ecap);
	out->x2apic_required = VTD_ECAP_EIMER(ecap);
}

/*
 * ── The root and context entries, which are stage 2's first structures ─
 *
 * Rev 5.20, Figures 9-1 and 9-3.  A root entry per bus points at a 4KB context
 * table; a context entry per device/function says how that device's requests
 * are translated.  Both are 128 bits, low word first.
 *
 * 🔴 AND THE ZERO ENTRY MEANS THE OPPOSITE OF AMD'S.  Here P=0 is NOT PRESENT
 * and every request through it is blocked and faulted; there V=0 is "forwarded
 * without translation".  An empty table is a closed door on this vendor and an
 * open one on the other.  Two structures that look alike, initialised the same
 * way, with opposite consequences -- and the dangerous direction is the one
 * that looks configured and enforces nothing.
 */
#define	VTD_ROOT_PRESENT	(1ULL << 0)
#define	VTD_CTX_PRESENT		(1ULL << 0)
#define	VTD_CTX_TT_SHIFT	2		/* 10b = pass-through */
#define	VTD_CTX_TT_PASSTHROUGH	2ULL
#define	VTD_CTX_TT_SECOND_STAGE	0ULL		/* 00b = walk SSPTPTR  */
#define	VTD_CTX_SSPTPTR_MASK	0xFFFFFFFFFFFFF000ULL
/* AW is bits 66:64 and DID bits 87:72: the low word of the second half. */
#define	VTD_CTX_AW_SHIFT	0
#define	VTD_CTX_DID_SHIFT	8

void iommu_vtd_root_entry(uint64_t context_table_pa, uint64_t out[2])
{
	out[0] = (context_table_pa & ~0xFFFULL) | VTD_ROOT_PRESENT;
	out[1] = 0;
}

/*
 * Pass-through for one device.
 *
 * ⚠️ `levels' is the DEEPEST the engine supports, not a choice.  The
 * specification requires AW to name the largest AGAW the hardware reports when
 * the type is pass-through, and the encoding is AGAW value = levels - 2, which
 * happens to be the bit position that width occupies in SAGAW.
 *
 * 🔴 The caller must have checked ECAP[PT] first: pass-through is RESERVED on
 * hardware that does not report it, which means an engine without it will fault
 * on an entry that looks perfectly formed.  AMD has no such condition -- its
 * translation-disabled mode is always available -- so this is one more place
 * the two vendors do not mirror each other.
 */
void iommu_vtd_context_passthrough(uint16_t domain, unsigned levels,
				   uint64_t out[2])
{
	out[0] = VTD_CTX_PRESENT
	       | (VTD_CTX_TT_PASSTHROUGH << VTD_CTX_TT_SHIFT);
	out[1] = ((uint64_t)(levels - 2) & 7ULL) << VTD_CTX_AW_SHIFT
	       | ((uint64_t)domain << VTD_CTX_DID_SHIFT);
}

/*
 * ── Stage 3c: one device, translating through a table of its own ─────
 *
 * Translation type 00b, which Rev 5.20 Table 21 defines as: "Untranslated
 * requests are translated using second-stage paging structures referenced
 * through the SSPTPTR field.  Translated requests and Translation Requests are
 * blocked."
 *
 * 🔑 THE SECOND SENTENCE IS HALF THE POINT.  A device with its own Device-TLB
 * can present an address it says is already translated, and under 01b the
 * engine would take its word for it -- so a driver that can talk to such a
 * device could hand the hardware a physical address again and this whole issue
 * would be back where it started.  00b refuses those, and it is chosen for
 * that and not merely because 01b needs Device-TLB support.
 *
 * ⚠️ `levels' is this domain's depth and not the engine's deepest.  Under
 * pass-through AW must name the largest the hardware reports; here it must name
 * the table actually being pointed at, and an address above what it covers is
 * blocked as a translation fault.  Same field, two different rules, and the
 * pass-through encoder above is not a template for this one.
 */
void iommu_vtd_context_domain(uint16_t domain, unsigned levels,
			      uint64_t root_pa, uint64_t out[2])
{
	out[0] = VTD_CTX_PRESENT
	       | (VTD_CTX_TT_SECOND_STAGE << VTD_CTX_TT_SHIFT)
	       | (root_pa & VTD_CTX_SSPTPTR_MASK);
	out[1] = ((uint64_t)(levels - 2) & 7ULL) << VTD_CTX_AW_SHIFT
	       | ((uint64_t)domain << VTD_CTX_DID_SHIFT);
}

/*
 * Blocked: not present, which on this vendor is all it takes.
 *
 * ⚠️ NOT "present with an empty page table".  A second-stage pointer of zero
 * is a pointer to physical page zero, and the engine would walk it as a page
 * table -- reading whatever is there as translations.  Blocking by leaving a
 * pointer null is how a table that blocks nothing gets written.
 */
void iommu_vtd_context_blocked(uint64_t out[2])
{
	out[0] = 0;
	out[1] = 0;
}

/*
 * ── Stage 2a: the root and context tables, built and read back ───────
 *
 * A root table of 256 entries, one per bus, each pointing at a context table
 * of 256 entries, one per device/function.  Both are 4KB and both are indexed
 * by a byte, so neither needs a size field.
 *
 * ⚠️ A context table is allocated only for a bus that has a device on it.  The
 * alternative is 256 of them, a megabyte, nearly all describing buses that do
 * not exist -- and an absent bus needs no table because its root entry stays
 * NOT PRESENT, which on this vendor already means blocked.  🔑 That is the
 * asymmetry paying off in the direction that costs memory rather than safety:
 * the same shortcut on AMD would leave devices forwarding untranslated.
 */
#define	VTD_BUSES		256u
#define	VTD_DEVFNS		256u
#define	VTD_ENTRY_WORDS		2u		/* 128 bits */
#define	VTD_ECAP_PT(e)		((((e) >> 6) & 0x1) != 0)

/* The deepest page table the engines all support, as a level count. */
static unsigned deepest_level(void)
{
	uint32_t common = 0xFFFFFFFFu;
	unsigned deepest = 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++)
		common &= iommu_unit(i)->page_levels;

	for (unsigned l = 0; l < 32; l++)
		if (common & (1u << l))
			deepest = l;

	return deepest;
}

/*
 * #683: whether the engines' largest address widths differ -- the widest page
 * table each supports, its SAGAW's highest bit.  A pass-through entry's AW
 * "must be programmed to indicate the largest AGAW value supported by
 * hardware" (Rev 5.20 §9.3), each engine's own, and iommu_vtd_build() writes
 * one root table that every engine is given, at the deepest level they all
 * share: where two engines' largest differ, one of them is given a width that
 * is not its largest, and its untranslated requests above it "are blocked and
 * treated as translation faults".  Translation is declined there
 * (iommu_translation_declined()).  Where they agree, the deepest shared level
 * is each one's largest.  An engine with no width is not compared: it cannot
 * translate at all, which iommu_vtd_build() refuses on its own.  Pure, over
 * any widths, so that iommu_vtd_widths_check() asks it of literal engines --
 * every machine booted so far has had one width.
 */
int iommu_vtd_widths_differ(const uint32_t *page_levels, unsigned n)
{
	unsigned first = 0;

	for (unsigned i = 0; i < n; i++) {
		unsigned top = 0;

		if (page_levels[i] == 0)
			continue;
		for (unsigned l = 0; l < 32; l++)
			if (page_levels[i] & (1u << l))
				top = l;
		if (first == 0)
			first = top;
		else if (top != first)
			return 1;
	}

	return 0;
}

int iommu_vtd_build(void)
{
	uint64_t root_pa;
	volatile uint64_t *root;
	unsigned levels = deepest_level();
	unsigned contexts = 0, devices = 0, frames = 1;

	if (levels == 0)
		return 0;

	/*
	 * 🔴 Pass-through is RESERVED on hardware that does not report it, and
	 * an entry using it there faults on everything while looking perfectly
	 * formed.  Asked of every engine, not the first: a machine whose
	 * engines disagree has no single answer, and building for the ones
	 * that can would leave the others faulting.
	 */
	for (unsigned i = 0; i < iommu_unit_count(); i++)
		if (!iommu_unit(i)->answered
		    || !VTD_ECAP_PT(iommu_unit(i)->vendor_caps[1]))
			return 0;

	root_pa = boot_frame_alloc();
	if (root_pa == 0)
		return 0;

	root = (volatile uint64_t *)(uintptr_t)phys_to_direct(root_pa);

	for (unsigned bus = 0; bus < VTD_BUSES; bus++) {
		uint64_t ctx_pa;
		volatile uint64_t *ctx;
		uint64_t entry[VTD_ENTRY_WORDS];
		int present = 0;

		for (unsigned d = 0; d < 32 && !present; d++)
			for (unsigned f = 0; f < 8; f++)
				if (pci_cfg_read(0, (uint8_t)bus, (uint8_t)d,
						 (uint8_t)f, PCI_VENDOR_ID)
				    != 0xFFFFFFFFu) {
					present = 1;
					break;
				}

		if (!present) {
			/*
			 * Left not present, which blocks.  Written rather than
			 * assumed: see the note above about zeroed frames.
			 */
			root[bus * VTD_ENTRY_WORDS + 0] = 0;
			root[bus * VTD_ENTRY_WORDS + 1] = 0;
			continue;
		}

		ctx_pa = boot_frame_alloc();
		if (ctx_pa == 0)
			return 0;
		frames++;

		ctx = (volatile uint64_t *)(uintptr_t)phys_to_direct(ctx_pa);
		iommu_vtd_context_passthrough(IOMMU_DOMAIN_PASSTHROUGH, levels,
					      entry);

		for (unsigned i = 0; i < VTD_DEVFNS; i++) {
			ctx[i * VTD_ENTRY_WORDS + 0] = entry[0];
			ctx[i * VTD_ENTRY_WORDS + 1] = entry[1];
			devices++;
		}

		for (unsigned i = 0; i < VTD_DEVFNS; i++)
			if (ctx[i * VTD_ENTRY_WORDS + 0] != entry[0]
			    || ctx[i * VTD_ENTRY_WORDS + 1] != entry[1])
				return 0;

		iommu_table_frame_written(ctx_pa);	/* C7 */

		iommu_vtd_root_entry(ctx_pa, entry);
		root[bus * VTD_ENTRY_WORDS + 0] = entry[0];
		root[bus * VTD_ENTRY_WORDS + 1] = entry[1];
		contexts++;
	}
	iommu_table_frame_written(root_pa);

	iommu_record_tables(root_pa, 4096, 0, 0, devices, contexts, frames);
	return 1;
}

/*
 * ── Stage 2b: set the root pointer, invalidate, enable ───────────────
 *
 * Rev 5.20.  GCMD's bits are WRITE-ONLY and the register takes one command at
 * a time, so each write must carry the state of everything already on --
 * which is read out of GSTS, whose bits sit at the same positions.  🔑 A
 * read-modify-write of GCMD itself would read zeros and turn off whatever was
 * running.
 */
#define	VTD_GCMD	0x18
#define	VTD_GSTS	0x1C
#define	VTD_RTADDR	0x20
#define	VTD_CCMD	0x28

#define	VTD_GCMD_TE	(1ULL << 31)	/* translation enable            */
#define	VTD_GCMD_SRTP	(1ULL << 30)	/* set root table pointer        */
#define	VTD_GSTS_TES	(1ULL << 31)
#define	VTD_GSTS_RTPS	(1ULL << 30)
#define	VTD_GCMD_QIE	(1ULL << 26)	/* queued invalidation enable    */
#define	VTD_GSTS_QIES	(1ULL << 26)

/* The bits of GSTS that describe state worth carrying into the next GCMD. */
#define	VTD_GSTS_KEEP	0x96FFFFFFu

#define	VTD_CCMD_ICC	(1ULL << 63)	/* invalidate context cache      */
#define	VTD_CCMD_GLOBAL	(1ULL << 61)	/* ... globally                  */
#define	VTD_IOTLB_IVT	(1ULL << 63)
#define	VTD_IOTLB_GLOBAL (1ULL << 60)
#define	VTD_IOTLB_DR	(1ULL << 49)	/* #682: drain reads, IOTLB_REG  */
#define	VTD_IOTLB_DW	(1ULL << 48)	/* ... and writes                */
#define	VTD_CAP_DRD(c)	((((c) >> 55) & 0x1) != 0)	/* can drain reads  */
#define	VTD_CAP_DWD(c)	((((c) >> 54) & 0x1) != 0)	/* ... and writes   */
#define	VTD_ECAP_IRO(e)	((unsigned)((((e) >> 8) & 0x3FF) * 16))

/*
 * Spin until a bit settles, bounded.
 *
 * ⚠️ Bounded because this runs before any timer and an engine that never
 * answers would hang the boot with nothing on the screen -- which is the one
 * outcome worse than a failure, since it cannot be reported.
 */
static int wait_bit(volatile uint8_t *regs, unsigned off, uint64_t bit,
		    int want, int wide)
{
	for (unsigned spin = 0; spin < 1000000u; spin++) {
		uint64_t v = wide ? *(volatile uint64_t *)(regs + off)
				  : *(volatile uint32_t *)(regs + off);

		if (((v & bit) != 0) == (want != 0))
			return 1;
	}

	return 0;
}

/*
 * #683: translation off in one engine -- TE cleared with the rest of GCMD kept,
 * and TES waited for: "0: Disable DMA remapping", its status reported "through
 * the TES field in the Global Status register" (Rev 5.20, GCMD_REG bit 31).
 */
static int vtd_te_off(volatile uint8_t *regs)
{
	uint32_t keep = *(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_KEEP;

	*(volatile uint32_t *)(regs + VTD_GCMD) = keep & ~(uint32_t)VTD_GCMD_TE;
	return wait_bit(regs, VTD_GSTS, VTD_GSTS_TES, 0, 0);
}

static unsigned vtd_te_found_on;	/* #683: engines a predecessor left on */

/*
 * #683: a refused enable turns off every engine it turned on.  It returned
 * at the first engine that failed a step with the engines before it
 * translating, while iommu.c's `translating' stayed 0: their refusals were
 * never drained, and the boot said "COULD NOT BE ENABLED" of engines that were
 * on.  AMD's enable turns every engine before the refusing one off again
 * (amd_engines_off()); so does this, the refusing engine with them, whatever
 * step it reached.  Answers 0, the enable's refusal.
 */
static int vtd_refuse(unsigned last)
{
	for (unsigned i = 0; i <= last && i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);

		if (u->answered && u->register_va != 0)
			(void) vtd_te_off((volatile uint8_t *)(uintptr_t)
					  u->register_va);
	}
	return 0;
}

/* #598: an engine's queue, and forgetting through it -- at the end of this file. */
static int vtd_queue_start(unsigned unit, volatile uint8_t *regs, unsigned iro);
static int vtd_queue_running(unsigned unit);
static int vtd_forget(unsigned unit, volatile uint8_t *regs, unsigned iro,
		      int contexts);
static int vtd_forget_every(const void *arg);	/* #610 */
static volatile uint64_t *vtd_context_of(uint16_t id);

int iommu_vtd_enable(void)
{
	const struct iommu_tables *t = iommu_tables();
	unsigned enabled = 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs;
		uint32_t keep;
		unsigned iro;

		if (!u->answered || u->register_va == 0)
			return vtd_refuse(i);

		regs = (volatile uint8_t *)(uintptr_t)u->register_va;

		/*
		 * #683: translation a predecessor left on, off before the root
		 * table is set.  With TES set, a new root-table pointer must
		 * "provide identical remapping results as the structures
		 * referenced by the previous root-table pointer", and with
		 * ESRTPS clear the TTM field may not change (Rev 5.20 §6.6):
		 * a firmware's tables are neither, and omen's engines report
		 * ESRTPS clear.  "The 'Set Root Table Pointer' operation must
		 * be performed before enabling or re-enabling (after
		 * disabling) DMA remapping" -- off, then the root, then on.
		 * Counted, for the boot to say; read again, as vtd_ir_on()
		 * reads IRES, and refused if it is still on.
		 */
		if (*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_TES) {
			vtd_te_found_on++;
			(void) vtd_te_off(regs);
		}
		if (*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_TES)
			return vtd_refuse(i);

		/*
		 * The root table, in legacy mode: TTM is bits 11:10 and zero
		 * is what says so.  Written before SRTP, which is what makes
		 * the engine read it.
		 */
		*(volatile uint64_t *)(regs + VTD_RTADDR) = t->root;

		keep = *(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_KEEP;
		*(volatile uint32_t *)(regs + VTD_GCMD) =
			keep | (uint32_t)VTD_GCMD_SRTP;
		if (!wait_bit(regs, VTD_GSTS, VTD_GSTS_RTPS, 1, 0))
			return vtd_refuse(i);

		iro = VTD_ECAP_IRO(u->vendor_caps[1]);

		/*
		 * #598: the queue before the first invalidation, on an engine
		 * that has one, so that the first is already a descriptor.
		 * Started or not at all: an engine whose queue did not come
		 * up is not one this kernel can tell to forget.
		 */
		if (VTD_ECAP_QI(u->vendor_caps[1]) && !vtd_queue_running(i)
		    && !vtd_queue_start(i, regs, iro))
			return vtd_refuse(i);

		/*
		 * 🔴 INVALIDATE BEFORE ENABLING, both caches, globally.  The
		 * engine may hold entries from whoever ran it before us --
		 * firmware, or a previous boot that left it on -- and a
		 * translation cached against a table we have replaced is a
		 * device reaching memory by an old description.  Once.
		 */
		if (!vtd_forget(i, regs, iro, 1))
			return vtd_refuse(i);

		keep = *(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_KEEP;
		*(volatile uint32_t *)(regs + VTD_GCMD) =
			keep | (uint32_t)VTD_GCMD_TE;
		if (!wait_bit(regs, VTD_GSTS, VTD_GSTS_TES, 1, 0))
			return vtd_refuse(i);

		enabled++;
	}

	return enabled > 0;
}

/* #683: how many engines were found translating, left on by whoever ran before. */
unsigned iommu_vtd_te_found_on(void)
{
	return vtd_te_found_on;
}

/*
 * #683: a boot that translates nothing, and programs no engine -- every engine
 * a predecessor left translating turned off, as #659 turns off a remapping, and
 * counted with the enable's finds.  A translation a firmware left on, as
 * pre-boot DMA protection does, keeps every device translating for the whole
 * boot through tables this kernel never read.
 */
void iommu_vtd_te_off_inherited(void)
{
	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs =
			(volatile uint8_t *)(uintptr_t)u->register_va;

		if (!u->answered || regs == 0
		    || !(*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_TES))
			continue;
		vtd_te_found_on++;
		(void) vtd_te_off(regs);
	}
}

/* #683: how many engines translate now, by their own status. */
unsigned iommu_vtd_te_running(void)
{
	unsigned on = 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs =
			(volatile uint8_t *)(uintptr_t)u->register_va;

		if (u->answered && regs != 0
		    && (*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_TES))
			on++;
	}
	return on;
}

/*
 * ── Stage 3: the second-stage paging entries ─────────────────────────
 *
 * Rev 5.20, section 9.8.  Read in bit 0, write in bit 1, the address in
 * 51:12, and nothing that says which level this is -- here the level is the
 * depth the walker reached the entry at, which is the ordinary arrangement and
 * the opposite of AMD's.
 *
 * 🔑 The two formats agree on almost every position and disagree about what a
 * table IS, which is the shape of difference that gets flattened by whoever
 * writes the second one from the first.  <cpu/iommu_backend.h> keeps them as
 * two encoders for that reason and not for symmetry.
 *
 * ⚠️ Permission is ANDed down the walk here too, so a directory needs read and
 * write set for anything below it to be reachable.
 */
#define	VTD_SS_R		(1ULL << 0)
#define	VTD_SS_W		(1ULL << 1)
#define	VTD_SS_ADDR_MASK	0x000FFFFFFFFFF000ULL

uint64_t iommu_vtd_ss_pte(uint64_t pa, int read, int write)
{
	return (pa & VTD_SS_ADDR_MASK)
	     | (read ? VTD_SS_R : 0)
	     | (write ? VTD_SS_W : 0);
}

/*
 * A directory entry.  ⚠️ Bit 7 (page size) stays CLEAR: set, it would make
 * this a large-page translation and the address a page frame rather than a
 * table -- the same bits meaning something else entirely, with no complaint
 * from anything until a device read the wrong memory.
 */
uint64_t iommu_vtd_ss_pde(uint64_t next_table_pa)
{
	return (next_table_pa & VTD_SS_ADDR_MASK) | VTD_SS_R | VTD_SS_W;
}

/*
 * ── Stage 3b: the same entry, read the way the engine reads it ───────
 *
 * 🔴 THERE IS NO PRESENT BIT.  Rev 5.20 §3.7: "If a second-stage
 * paging-structure entry's read and write permissions are both 0 or if the
 * entry sets any reserved field, the entry is used neither to reference another
 * paging-structure entry nor to map a page."
 *
 * So permission and presence are ONE question here and two on AMD, and the
 * state "mapped, and every access refused" -- which an AMD entry says with PR=1
 * and no IR or IW -- cannot be written down in this format at all.  A decoder
 * carried across from the other vendor would read such an entry as a mapping
 * with no permissions and hand back a physical address for an input the
 * hardware faults on.
 */
#define	VTD_SS_PS		(1ULL << 7)

int iommu_vtd_pt_decode(uint64_t entry, unsigned level,
			struct iommu_pt_step *step)
{
	int read = (entry & VTD_SS_R) != 0;
	int write = (entry & VTD_SS_W) != 0;

	if (!read && !write)
		return 0;

	step->next = entry & VTD_SS_ADDR_MASK;
	step->read = read;
	step->write = write;

	/*
	 * At the bottom there is nowhere further to go, and Table 47 makes bit
	 * 7 Ignored there -- so it is not consulted rather than required clear.
	 */
	if (level == 1) {
		step->level = 0;
		return 1;
	}

	if ((entry & VTD_SS_PS) != 0) {
		/*
		 * ⚠️ A large page, but only where one can exist.  §3.7 reserves
		 * the page-size field in an SS-PML4E and an SS-PML5E, and a
		 * reserved bit set makes the entry unusable rather than
		 * generous -- so above level 3 this is a refusal and not a
		 * 512-Gbyte page.
		 */
		if (level > 3)
			return 0;

		/*
		 * ⚠️ And §3.7 reserves the address bits below the page it
		 * claims to be -- "if the R or W fields of an SS-PDE is 1, and
		 * the PS field in that SS-PDE is 1, bits 20:12 are reserved".
		 * So a large page at an address that is not that size aligned
		 * is refused, not rounded down.
		 */
		if ((step->next & (iommu_level_span(level) - 1ULL)) != 0)
			return 0;

		step->level = 0;
		return 1;
	}

	/* No field says where to go next: the level is the depth. */
	step->level = level - 1;
	return 1;
}

/*
 * The ways an Intel entry can be wrong.  See <cpu/iommu_backend.h>.
 */
int iommu_vtd_pt_ablate(unsigned kind, unsigned level, uint64_t *entry)
{
	switch (kind) {
	case IOMMU_ABLATE_ROAD_IS_DESTINATION:
		/*
		 * The page-size bit set on a directory: the table it points at
		 * becomes the page the device reaches.  Same outcome as AMD's
		 * cleared Next Level, arrived at from the opposite direction --
		 * there a field is forgotten, here one is added.
		 *
		 * ⚠️ Aligned down for the same reason as AMD's: a misaligned
		 * large page is refused as a reserved-field violation, and the
		 * mistake worth catching is the one that stays well-formed.
		 */
		*entry |= VTD_SS_PS;
		*entry &= ~(iommu_level_span(level) - 1ULL) | 0xFFFULL;
		return 1;

	case IOMMU_ABLATE_DENY_ON_THE_ROAD:
		*entry &= ~VTD_SS_W;
		return 1;
	}

	/*
	 * 🔑 IOMMU_ABLATE_SKIP_A_LEVEL lands here, and answering no is the
	 * point: this format has no field with which to skip a level, so it has
	 * no way to skip one wrongly.  Said here, where the format is, rather
	 * than by the check leaving one case out silently.
	 */
	return 0;
}

/*
 * 🔑 And no legal skip either, for the same reason: a second-stage entry
 * carries no field naming the level below it, so every walk here descends
 * exactly one level per step.  What AMD spends three bits on, this format gets
 * from the depth -- and what it gets for free it also cannot vary.
 */
int iommu_vtd_pt_skip(uint64_t next_table_pa, unsigned next_level,
		      uint64_t *entry)
{
	(void)next_table_pa;
	(void)next_level;
	(void)entry;
	return 0;
}

/*
 * ── Stage 3d: moving one device into a domain, live ──────────────────
 *
 * The root table stays where stage 2 put it and so do the context tables; what
 * changes is ONE context entry, from the blocked pair its claim left (#610), or
 * the pass-through one, to the pair that names a second-stage root.  Then the
 * engine is told to forget the device.
 *
 * 🔴 CONTEXT CACHE FIRST, IOTLB SECOND, AND NOT THE OTHER WAY.  The context
 * entry is what says which page table to walk; the IOTLB holds translations
 * produced by walking the OLD one.  Invalidating the IOTLB first leaves a
 * window in which the engine can re-walk through the stale context entry and
 * repopulate it -- small, real, and impossible to see afterwards, because what
 * it produces is a device that still reaches its old memory and a set of
 * tables that say it should not.
 *
 * ⚠️ Global, and not device-selective, which this engine also offers.  An
 * attach happens once per device, at its first grant, and a global
 * invalidation costs two commands and a bounded wait -- against a
 * device-selective one whose SID and DID fields are two more chances to be
 * wrong in a way that produces a correct-looking machine.  The moment attach
 * is on a path that runs often, this is the thing to sharpen.
 */
int iommu_vtd_attach(const uint16_t *ids, unsigned n,
		     const struct iommu_domain *d)
{
	uint64_t entry[VTD_ENTRY_WORDS];

	if (iommu_tables()->root == 0 || d == 0 || d->root == 0)
		return IOMMU_ATTACH_UNDONE;

	iommu_vtd_context_domain(d->id, d->levels, d->root, entry);
	return iommu_vtd_entries_install(vtd_context_of, ids, n, entry,
					 vtd_forget_every, 0);
}

/*
 * The context entry an engine reads for an id, or zero.
 *
 * ⚠️ A bus stage 2 found nothing on has no context table, and a device that
 * turned up afterwards cannot be attached rather than being attached into a
 * table that is not there.  Reported by answering no: the caller is granting
 * memory, and a grant that silently did not take effect is the failure this
 * whole issue exists to remove.
 */
static volatile uint64_t *vtd_context_of(uint16_t id)
{
	const struct iommu_tables *t = iommu_tables();
	uint64_t at;

	if (t->root == 0)
		return 0;
	at = ((volatile uint64_t *)(uintptr_t)phys_to_direct(t->root))
		[(unsigned)(id >> 8) * VTD_ENTRY_WORDS + 0];
	if ((at & VTD_ROOT_PRESENT) == 0)
		return 0;
	return (volatile uint64_t *)(uintptr_t)
	       phys_to_direct(at & VTD_CTX_SSPTPTR_MASK)
	       + (unsigned)(id & 0xFF) * VTD_ENTRY_WORDS;
}

/* #610: every engine forgets every device's context and translations. */
static int vtd_forget_every(const void *arg)
{
	unsigned forgot = 0;

	(void)arg;
	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);

		if (u == 0 || !u->answered || u->register_va == 0
		    || !vtd_forget(i, (volatile uint8_t *)(uintptr_t)u->register_va,
				   VTD_ECAP_IRO(u->vendor_caps[1]), 1))
			return 0;
		forgot++;
	}
	return forgot > 0;
}

/*
 * #610: write `want' over a device's context entry and have the engines
 * forget it; when the write or the forgetting fails, the entry that was there
 * goes back and is forgotten in its turn (iommu_vtd_attach()'s answers).
 *
 * A pass-through entry an attach replaces is present, so it changes in one
 * store.  It used to be two, high word first: between them an engine read a
 * present pass-through entry carrying this domain's id and address width --
 * the entry nobody wrote, which the order was meant to avoid and only moved
 * (C20).  The way back is one store too, for the same reason.
 *
 * #1179: and of every id that the device sends under, which `at' finds the
 * entry of.  They were all alike, or they are not one device's and none is
 * written; and one that fails takes all of them back.
 */
int iommu_vtd_entries_install(iommu_vtd_entry_fn at, const uint16_t *ids,
			      unsigned n, const uint64_t want[2],
			      int (*forget)(const void *arg), const void *arg)
{
	volatile uint64_t *slot = n != 0 ? at(ids[0]) : 0;
	uint64_t was[2];
	unsigned wrote;
	int ok = 1;

	if (slot == 0)
		return IOMMU_ATTACH_UNDONE;
	was[0] = slot[0];
	was[1] = slot[1];
	for (unsigned k = 1; k < n; k++) {
		slot = at(ids[k]);
		if (slot == 0 || slot[0] != was[0] || slot[1] != was[1])
			return IOMMU_ATTACH_UNDONE;
	}

	for (wrote = 0; wrote < n && ok; wrote++) {
		slot = at(ids[wrote]);
		if (!iommu_store_entry16(slot, want)) {
			ok = 0;
			break;
		}
		iommu_table_written(slot);		/* C7 */
		ok = slot[0] == want[0] && slot[1] == want[1];
	}
	if (wrote == 0)
		return IOMMU_ATTACH_UNDONE;		/* nothing was written */
	if (ok && forget(arg))
		return IOMMU_ATTACHED;

	for (unsigned k = 0; k < wrote; k++) {
		slot = at(ids[k]);
		if (!iommu_store_entry16(slot, was))
			return IOMMU_ATTACH_STUCK;
		iommu_table_written(slot);
	}
	return forget(arg) ? IOMMU_ATTACH_UNDONE : IOMMU_ATTACH_STUCK;
}

/*
 * #610: the context entry of every id with no bit in `ids', blocked and read
 * back.  A bus with no table is blocked whole already.
 */
int iommu_vtd_close_ids(const uint8_t *ids)
{
	volatile uint64_t *root = (volatile uint64_t *)(uintptr_t)
				  phys_to_direct(iommu_tables()->root);
	uint64_t none[VTD_ENTRY_WORDS];

	iommu_vtd_context_blocked(none);
	for (unsigned bus = 0; bus < VTD_BUSES; bus++) {
		uint64_t ctx_pa = root[bus * VTD_ENTRY_WORDS + 0];
		volatile uint64_t *ctx;

		if ((ctx_pa & VTD_ROOT_PRESENT) == 0)
			continue;
		ctx_pa &= VTD_CTX_SSPTPTR_MASK;
		ctx = (volatile uint64_t *)(uintptr_t)phys_to_direct(ctx_pa);
		for (unsigned fn = 0; fn < VTD_DEVFNS; fn++) {
			unsigned id = (bus << 8) | fn;

			if ((ids[id >> 3] >> (id & 7)) & 1u)
				continue;
			ctx[fn * VTD_ENTRY_WORDS + 0] = none[0];
			ctx[fn * VTD_ENTRY_WORDS + 1] = none[1];
			if (ctx[fn * VTD_ENTRY_WORDS + 0] != none[0]
			    || ctx[fn * VTD_ENTRY_WORDS + 1] != none[1])
				return 0;
		}
		iommu_table_frame_written(ctx_pa);	/* C7 */
	}
	return 1;
}

/*
 * #610: whether the engine reads this id's requests as nobody's.  A bus with no
 * table is blocked whole, and was from the start.
 */
int iommu_vtd_blocks(uint16_t bdf)
{
	const volatile uint64_t *slot = vtd_context_of(bdf);

	return iommu_tables()->root != 0
	    && (slot == 0 || (slot[0] & VTD_CTX_PRESENT) == 0);
}

int iommu_vtd_walks(uint16_t id, const struct iommu_domain *d)
{
	const volatile uint64_t *slot = vtd_context_of(id);

	return slot != 0 && (slot[0] & VTD_CTX_PRESENT) != 0
	    && ((slot[0] >> VTD_CTX_TT_SHIFT) & 3u) == VTD_CTX_TT_SECOND_STAGE
	    && (slot[0] & VTD_CTX_SSPTPTR_MASK) == d->root
	    && ((slot[1] >> VTD_CTX_DID_SHIFT) & 0xFFFFu) == d->id;
}

int iommu_vtd_detach(const uint16_t *ids, unsigned n)
{
	uint64_t entry[VTD_ENTRY_WORDS];

	if (iommu_tables()->root == 0)
		return 0;

	iommu_vtd_context_blocked(entry);
	for (unsigned k = 0; k < n; k++) {
		volatile uint64_t *slot = vtd_context_of(ids[k]);

		if (slot == 0)
			continue;		/* blocked with its bus */
		/* One store, as in attach (C20), and out of the caches (C7). */
		if (!iommu_store_entry16(slot, entry))
			return 0;
		iommu_table_written(slot);
	}
	return vtd_forget_every(0);
}

/*
 * A mapping changed inside a domain that is already attached.
 *
 * 🔴 AND IT IS NEEDED EVEN WHEN THE CHANGE IS NOT-PRESENT TO PRESENT.  Rev
 * 5.20 §6.1: when CAP.CM is Set, hardware caches non-present entries too, and
 * software must invalidate after making one present.  QEMU's engine can report
 * CM either way and a physical one usually reports it clear -- so a kernel
 * that skipped this would work on the machine it was written on and fail on
 * the machine it was tested on, or the other way round.  One invalidation per
 * grant, on a path that runs once per buffer.
 *
 * ⚠️ Global, though the domain is named and this engine offers a
 * domain-selective form -- IOTLB_REG's IIRG field with the DID beside it.  The
 * argument is the one on attach above: a field that is not written cannot be
 * written wrongly, and until grants are frequent the difference is one wait.
 */
int iommu_vtd_flush(const struct iommu_domain *d)
{
	unsigned flushed = 0;

	if (d == 0)
		return 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs;
		unsigned iro;

		if (u == 0 || !u->answered || u->register_va == 0)
			return 0;

		regs = (volatile uint8_t *)(uintptr_t)u->register_va;
		iro = VTD_ECAP_IRO(u->vendor_caps[1]);

		if (!vtd_forget(i, regs, iro, 0))
			return 0;

		flushed++;
	}

	return flushed > 0;
}

/*
 * ── Stage 3d: the fault recording registers ──────────────────────────
 *
 * Rev 5.20 §11.4.7.6, Figure 11-15.  A fault record is 128 bits, and there are
 * CAP.NFR+1 of them starting at CAP.FRO -- which is an offset in SIXTEEN-BYTE
 * units and not in bytes, the same shape as ECAP.IRO above and the same trap.
 *
 *	127	F	this record holds a fault
 *	126	T1	type, high bit
 *	103:96	FR	fault reason
 *	92	T2	type, low bit
 *	79:64	SID	the requester: bus:dev.func
 *	63:12	FI	the address that was refused, page aligned
 *
 * 🔴 THE HIGH HALF IS READ FIRST, AND THE SPECIFICATION SAYS SO.  §11.4.7.6
 * note 1: "Hardware updates to this register may be disassembled as multiple
 * doubleword writes", and software must see F set before believing the rest.
 * A reader that took the low half first can read an address the engine has not
 * finished writing -- and it would be right almost every time, which is the
 * worst frequency for a defect to have.
 *
 * ⚠️ {T1,T2} is TWO bits in this revision and was one in earlier ones: 00b
 * write, 01b page request, 10b read, 11b atomic.  A reader that kept the old
 * single-bit T would call every AtomicOp a read -- a wrong answer that looks
 * entirely reasonable in a log.
 */
#define	VTD_FSTS		0x34
#define	VTD_FSTS_PFO		(1u << 0)	/* records were dropped   */
#define	VTD_FSTS_PPF		(1u << 1)	/* at least one is set    */

#define	VTD_CAP_NFR(c)		((unsigned)((((c) >> 40) & 0xFF) + 1u))
#define	VTD_CAP_FRO(c)		((unsigned)((((c) >> 24) & 0x3FF) * 16u))

#define	VTD_FR_F		(1ULL << 63)
#define	VTD_FR_T1		(1ULL << 62)
#define	VTD_FR_T2		(1ULL << 28)
#define	VTD_FR_REASON(h)	((uint8_t)(((h) >> 32) & 0xFF))
#define	VTD_FR_SID(h)		((uint16_t)((h) & 0xFFFF))
#define	VTD_FR_ADDRESS(l)	((l) & ~0xFFFULL)

/*
 * Rev 5.20 Table 30, the conditions and the codes they are reported with.
 *
 * ⚠️ Only the ones this kernel can cause are read into a kind; everything else
 * stays IOMMU_FAULT_UNKNOWN with its raw code intact.  A table that mapped
 * every code to something would be inventing a reading for codes that arrive
 * from features we do not use, and the raw number is the thing a specification
 * can be looked up against.
 *
 * 🔴 Ah AND Ch ARE NOT THE SAME MISTAKE, and this file said they were until
 * the table was read: a non-zero reserved field in a ROOT entry is Ah (LRT.3)
 * and one in a second-stage PAGING entry is Ch (LSS.2).  Two different halves
 * of the machine got wrong, reported one bit apart.
 */
#define	VTD_FR_ROOT_NOT_PRESENT		0x01	/* LRT.2                    */
#define	VTD_FR_CONTEXT_NOT_PRESENT	0x02	/* LCT.2                    */
#define	VTD_FR_CONTEXT_INVALID		0x03	/* LCT.4: AW, TT, SSPTPTR   */
#define	VTD_FR_ADDRESS_TOO_WIDE		0x04	/* LGN.1                    */
#define	VTD_FR_WRITE_DENIED		0x05	/* LGN.2: walked, said no   */
#define	VTD_FR_READ_DENIED		0x06	/* LGN.3                    */
#define	VTD_FR_PAGE_TABLE_UNREADABLE	0x07	/* LSS.1: engine's own read */
#define	VTD_FR_ROOT_UNREADABLE		0x08	/* LRT.1                    */
#define	VTD_FR_CONTEXT_UNREADABLE	0x09	/* LCT.1                    */
#define	VTD_FR_ROOT_RESERVED		0x0A	/* LRT.3                    */
#define	VTD_FR_CONTEXT_RESERVED		0x0B	/* LCT.3                    */
#define	VTD_FR_PAGE_ENTRY_RESERVED	0x0C	/* LSS.2                    */
#define	VTD_FR_TRANSLATION_BLOCKED	0x0D	/* LCT.5                    */

/*
 * And Table 15, §5.1.4.1: the twelve ways an INTERRUPT is refused (#598).
 *
 * 🔑 All twelve read as one kind, because the question a caller branches on is
 * whether an interrupt or a transfer was refused; which of the twelve is the
 * raw code's job.  The one this issue sets out to provoke is 25h, a message in
 * compatibility format arriving while those are blocked.
 *
 * ⚠️ The record names the entry for seven of them and not for the other five.
 * §11.4.7.6 FI: for 20h, 25h, 29h, 2Ah and 2Bh "contents of this field is
 * undefined", and for the rest bits 63:48 hold the interrupt_index.  The five
 * are the ones refused BEFORE an entry was looked up -- a malformed request, a
 * compatibility-format one, remapping not on -- so there is no entry to name,
 * and reading one would be reading whatever the hardware left there.
 *
 * ablations/598-index-always.patch reads an index for every reason, which the
 * decode check must catch on the cases that carry something in FI where the
 * field is undefined.
 */

#define	VTD_FR_IR_FIRST			0x20
#define	VTD_FR_IR_RESERVED		0x20	/* request's reserved field */
#define	VTD_FR_IR_COMPATIBILITY		0x25	/* compatibility, blocked   */
#define	VTD_FR_IR_INVALID_REQUEST	0x29	/* not a valid interrupt    */
#define	VTD_FR_IR_EIME_REQUIRED		0x2A	/* EIMER and EIME clear     */
#define	VTD_FR_IR_REQUIRED		0x2B	/* IRREQ and remapping off  */
#define	VTD_FR_IR_LAST			0x2B

#define	VTD_FR_IR_INDEX(l)		((uint32_t)((l) >> 48))

static int vtd_fault_names_entry(uint8_t reason)
{
	switch (reason) {
	case VTD_FR_IR_RESERVED:
	case VTD_FR_IR_COMPATIBILITY:
	case VTD_FR_IR_INVALID_REQUEST:
	case VTD_FR_IR_EIME_REQUIRED:
	case VTD_FR_IR_REQUIRED:
		return 0;
	default:
		return 1;
	}
}

static uint8_t vtd_fault_kind(uint8_t reason)
{
	if (reason >= VTD_FR_IR_FIRST && reason <= VTD_FR_IR_LAST)
		return IOMMU_FAULT_INTERRUPT;

	switch (reason) {
	case VTD_FR_WRITE_DENIED:
	case VTD_FR_READ_DENIED:
	case VTD_FR_PAGE_ENTRY_RESERVED:
	case VTD_FR_ADDRESS_TOO_WIDE:
		return IOMMU_FAULT_PAGE;

	case VTD_FR_ROOT_NOT_PRESENT:
	case VTD_FR_CONTEXT_NOT_PRESENT:
	case VTD_FR_CONTEXT_INVALID:
	case VTD_FR_ROOT_RESERVED:
	case VTD_FR_CONTEXT_RESERVED:
	case VTD_FR_TRANSLATION_BLOCKED:
		return IOMMU_FAULT_ENTRY;

	case VTD_FR_PAGE_TABLE_UNREADABLE:
	case VTD_FR_ROOT_UNREADABLE:
	case VTD_FR_CONTEXT_UNREADABLE:
		return IOMMU_FAULT_HARDWARE;

	default:
		return IOMMU_FAULT_UNKNOWN;
	}
}

int iommu_vtd_fault_decode(uint64_t lo, uint64_t hi, struct iommu_fault *out)
{
	unsigned type;

	if (!(hi & VTD_FR_F))
		return 0;

	type = (unsigned)(((hi & VTD_FR_T1) ? 2u : 0u)
			  | ((hi & VTD_FR_T2) ? 1u : 0u));

	out->address = VTD_FR_ADDRESS(lo);
	out->source = VTD_FR_SID(hi);
	out->domain = IOMMU_FAULT_NO_DOMAIN;
	out->reason = VTD_FR_REASON(hi);
	out->kind = vtd_fault_kind(out->reason);
	out->write = type == 0;
	out->vendor = IOMMU_INTEL;
	out->index = IOMMU_FAULT_NO_INDEX;

	/*
	 * 🔴 AN INTERRUPT'S RECORD HAS NO ADDRESS AND NO DIRECTION (#598).
	 * FI holds the entry's index, or nothing, and T1/T2 are "relevant only
	 * when the fault reason indicates one of the address translation fault
	 * conditions" -- so the type bits that make every other record a read
	 * or a write say nothing here, and reading them would report a write
	 * that the record never claimed.
	 */
	if (out->kind == IOMMU_FAULT_INTERRUPT) {
		out->address = 0;
		out->write = 0;
		if (vtd_fault_names_entry(out->reason))
			out->index = VTD_FR_IR_INDEX(lo);
	}
	return 1;
}

/* #599: the live engine's view: FSTS and its fault-recording registers. */
int iommu_vtd_records_of(unsigned unit, struct iommu_vtd_records *v)
{
	const struct iommu_unit *u = iommu_unit(unit);
	volatile uint8_t *regs;

	if (u == 0 || !u->answered || u->register_va == 0)
		return 0;

	regs = (volatile uint8_t *)(uintptr_t)u->register_va;
	v->fsts = (volatile uint32_t *)(regs + VTD_FSTS);
	v->fsts_w1c = v->fsts;
	v->records = regs + VTD_CAP_FRO(u->vendor_caps[0]);
	v->count = VTD_CAP_NFR(u->vendor_caps[0]);
	return 1;
}

unsigned iommu_vtd_fault_drain(unsigned unit, struct iommu_fault_sink *s)
{
	struct iommu_vtd_records v;

	if (!iommu_vtd_records_of(unit, &v))
		return 0;
	return iommu_vtd_records_drain(&v, unit, s);
}

/*
 * Every record whose F is set, decoded, handed on and freed -- or, with no sink
 * (#683, the takeover), freed unread: a predecessor's, which no poll is to
 * report as this kernel's.
 */
static unsigned vtd_walk_records(const struct iommu_vtd_records *v,
				 struct iommu_fault_sink *s)
{
	unsigned found = 0;

	/*
	 * ⚠️ Every record, and not only the one FSTS.FRI names.  That field
	 * says where the FIRST pending fault was recorded, which is where to
	 * start if one wants them in order -- it is not a count, and a reader
	 * that treated it as one would drain a single record per poll and
	 * leave the rest to overflow.
	 */
	for (unsigned i = 0; i < v->count; i++) {
		volatile uint64_t *rec =
			(volatile uint64_t *)(v->records + i * 16u);
		uint64_t hi = rec[1];
		struct iommu_fault f;

		if (!(hi & VTD_FR_F))
			continue;

		if (s != 0) {
			if (!iommu_vtd_fault_decode(rec[0], hi, &f))
				continue;
			iommu_fault_sink_record(s, &f);
		}
		found++;

		/*
		 * F is RW1CS, and this is the only write.  ⚠️ PPF is NOT
		 * written: §11.4.7.1 makes it read-only and computes it as the
		 * OR of the F fields, so it goes away when these do -- writing
		 * a one into a read-only bit is a store that reads as tidy and
		 * means nothing.
		 */
		rec[1] = VTD_FR_F;
	}

	return found;
}

unsigned iommu_vtd_records_drain(const struct iommu_vtd_records *v,
				 unsigned unit, struct iommu_fault_sink *s)
{
	unsigned found = 0;
	uint32_t status;

	/*
	 * PPF is the OR of every record's F, so a clear one means there is
	 * nothing to walk -- one uncached read instead of NFR+1 of them, on
	 * the path that runs on every poll and finds nothing almost always.
	 */
	status = *v->fsts;
	if (status & VTD_FSTS_PPF)
		found = vtd_walk_records(v, s);

	/*
	 * #599: PFO read AFTER the records are free, and cleared after that.
	 * It was cleared first: with every record still full the engine could
	 * drop another fault between the two, and the next drain would not
	 * know.  Freeing the records first keeps the window in which it cannot
	 * record as short as it can be.
	 *
	 * 🔴 CLEARED, or the engine records nothing further.  §11.4.7.1 PFO:
	 * "When this field is Set, hardware does not record any new faults
	 * until software clears this field" -- so a reader that only reported
	 * the overflow would turn one lost fault into every subsequent one.
	 */
	status = *v->fsts;
	if (status & VTD_FSTS_PFO) {
		iommu_fault_sink_lost(s, unit, IOMMU_LOST_OVERFLOW);
		*v->fsts_w1c = VTD_FSTS_PFO;
	}
	return found;
}

/*
 * #683: a predecessor's fault records, every one whose F is set freed unread --
 * none is this kernel's to report -- and PFO cleared after them, as the drain
 * clears it; over any view of an engine's records, so that a fabricated one
 * asks it (iommu_fault_takeover_check()).  Every record is walked, PPF not
 * consulted: it is the OR of the F fields, and the takeover runs once.
 * Answers how many it freed; *overflow says whether PFO was set.
 */
unsigned iommu_vtd_records_forget(const struct iommu_vtd_records *v,
				  int *overflow)
{
	unsigned freed = vtd_walk_records(v, 0);

	*overflow = (*v->fsts & VTD_FSTS_PFO) != 0;
	if (*overflow)
		*v->fsts_w1c = VTD_FSTS_PFO;
	return freed;
}

/*
 * #683: an engine's register window.  The IOTLB registers and the fault
 * records are where the engine places them: ECAP.IRO and CAP.FRO are offsets
 * "relative to the register base address of this remapping hardware unit", at
 * 16 times their value, the IOTLB registers two of eight bytes and the records
 * CAP.NFR+1 of sixteen (Rev 5.20, ECAP_REG and CAP_REG), and nothing holds
 * them inside the DRHD's Size.  Read through a mapping of Size alone, a record
 * past it would be read through no mapping at all.  Size is never cut: the
 * window is the larger of it and the end of each, to the next 4 KiB.
 */
uint64_t iommu_vtd_register_window(uint64_t size, uint64_t cap, uint64_t ecap)
{
	uint64_t need = size;
	uint64_t iotlb = (uint64_t)VTD_ECAP_IRO(ecap) + 16u;
	uint64_t records = (uint64_t)VTD_CAP_FRO(cap)
			   + (uint64_t)VTD_CAP_NFR(cap) * 16u;

	if (iotlb > need)
		need = iotlb;
	if (records > need)
		need = records;
	return (need + 0xFFFu) & ~0xFFFULL;
}

/*
 * Ask one engine what it can do.
 *
 * ⚠️ The registers are mapped uncached and never unmapped.  A handful of pages
 * for the life of the machine, against a mapping that would have to be rebuilt
 * every time anything wanted to look at a fault -- and stage 3 wants exactly
 * that, continuously.
 */
static void read_hardware(unsigned index, uint64_t base, uint64_t size)
{
	volatile uint8_t *regs;
	uint32_t version;
	uint64_t cap, ecap;
	uint32_t levels = 0;
	unsigned bits = 0;
	int ir = 0, coherent = 0;
	struct iommu_interrupt_caps interrupt;

	regs = (volatile uint8_t *)(uintptr_t)pmap_map_device(base, size);
	if (regs == 0)
		return;

	version = *(volatile uint32_t *)(regs + VTD_VER);

	/*
	 * All-ones is a read of nothing at all, and a major version of zero is
	 * a read of something that is not this.  Either way the base address
	 * did not come from a correctly parsed table, and recording what the
	 * following registers say would be recording noise with a structure.
	 */
	if (version == 0xFFFFFFFFu || VTD_VER_MAJOR(version) == 0)
		return;

	cap = *(volatile uint64_t *)(regs + VTD_CAP);
	ecap = *(volatile uint64_t *)(regs + VTD_ECAP);

	/*
	 * #683: the mapping grown to the IOTLB registers and the fault records,
	 * where they lie past the DRHD's Size (iommu_vtd_register_window()).
	 * Mapped again at the size they need; the first mapping stays, as
	 * every register mapping here does.
	 */
	{
		uint64_t need = iommu_vtd_register_window(size, cap, ecap);

		if (need > size) {
			regs = (volatile uint8_t *)(uintptr_t)
				pmap_map_device(base, need);
			if (regs == 0)
				return;
		}
	}

	iommu_vtd_decode(cap, ecap, &bits, &levels, &ir, &coherent);
	iommu_vtd_interrupt_decode(ecap, &interrupt);

	iommu_record_hardware(index, version, bits, levels, ir, coherent,
			      cap, ecap);
	iommu_record_interrupt(index, &interrupt);
	iommu_record_registers(index, (uint64_t)(uintptr_t)regs);
}

/* #683: iommu_vtd_read()'s callbacks -- the walk, recorded. */
static int record_unit(uint16_t segment, uint64_t base, uint64_t size,
		       int covers_rest, void *arg)
{
	(void) arg;
	return iommu_record_unit(segment, base, size, covers_rest);
}

static int record_reserved(uint16_t segment, uint64_t base, uint64_t limit,
			   void *arg)
{
	(void) arg;
	/*
	 * #610: always read and written, "identity mapping ... with read and
	 * write permissions" (§3.16), and always for the devices it names.
	 */
	return iommu_record_reserved(segment, base, limit,
				     IOMMU_RESERVED_READ | IOMMU_RESERVED_WRITE,
				     0);
}

static void record_scope(const struct iommu_scope *s, void *arg)
{
	(void) arg;
	iommu_record_scope(s);
}

/* #610: of segment 0, the one whose configuration space this kernel reads. */
static int machine_behind(uint16_t segment, uint16_t bdf, uint8_t *first,
			  uint8_t *last, void *arg)
{
	(void) arg;
	return segment == 0 && pci_tree_behind(pci_tree(), bdf, first, last);
}

/*
 * #683: the DMAR's remapping structures walked over any bytes -- each engine
 * and each reserved region handed to its callback, and their device scopes to
 * the scope callback after it, where the callback answers 0 or more -- and
 * whether the walk came out on the end exactly.  iommu_vtd_read() records
 * through it; iommu_dmar_check() walks literal blocks with it, into lists of
 * its own.  Pure as iommu_amd_walk_entries() is: the bytes are read and
 * nothing else.
 */
int iommu_vtd_walk_dmar(const uint8_t *p, const uint8_t *end,
			const struct iommu_vtd_dmar_walk *w)
{
	int exact = 1;

	while (p + sizeof(struct dmar_entry) <= end) {
		const struct dmar_entry *e = (const struct dmar_entry *)p;

		/*
		 * A structure shorter than its own header would not advance
		 * the cursor.  Stop, and say the walk did not add up -- which
		 * is the difference between "this table has a kind of
		 * structure I do not know" and "this table is not one".
		 */
		if (e->length < sizeof(*e) || p + e->length > end) {
			exact = 0;
			break;
		}

		/*
		 * #683: a DRHD shorter than its sixteen fixed bytes, or an RMRR
		 * shorter than its twenty-four, is a structure this walk could
		 * not read: inexact, where it was stepped over as if it had
		 * read it.
		 */
		if ((e->type == DMAR_DRHD && e->length < sizeof(struct dmar_drhd))
		    || (e->type == DMAR_RMRR
			&& e->length < sizeof(struct dmar_rmrr)))
			exact = 0;

		if (e->type == DMAR_DRHD
		    && e->length >= sizeof(struct dmar_drhd)) {
			const struct dmar_drhd *d = (const void *)p;
			/*
			 * #683: Size is bits 3:0, "If the value in this field
			 * is N, the size of the register set is 2^N 4 KB
			 * pages", and bits 7:4 are reserved (Rev 5.20 §8.3):
			 * read through 0x1F, a reserved bit 4 multiplied it
			 * by 65536.
			 */
			uint64_t size = 4096ULL << (d->size & 0xF);

			if (w->unit(d->segment, d->register_base, size,
				    (d->flags & DRHD_INCLUDE_PCI_ALL) != 0,
				    w->arg) >= 0) {
				if (!read_scopes(p + sizeof(*d), p + e->length,
						 d->segment, w))
					exact = 0;
			}
		} else if (e->type == DMAR_RMRR
			   && e->length >= sizeof(struct dmar_rmrr)) {
			const struct dmar_rmrr *r = (const void *)p;

			if (w->reserved(r->segment, r->base, r->limit,
					w->arg) >= 0) {
				if (!read_scopes(p + sizeof(*r), p + e->length,
						 r->segment, w))
					exact = 0;
			}
		}

		/*
		 * ATSR, RHSA and ANDD are stepped over rather than read.  Each
		 * matters to a later stage -- device-side TLBs to
		 * invalidation, affinity to where an engine's tables should be
		 * allocated, AML names to devices with no BDF -- and none of
		 * them changes what stage 1 can say about whether this machine
		 * could enforce isolation.  ⚠️ Stepping over them is only
		 * correct because the cursor check below notices if their
		 * lengths do not add up.
		 */

		p += e->length;
	}

	if (p != end)
		exact = 0;

	return exact;
}

int iommu_vtd_read(void)
{
	const struct dmar_table *dmar;
	const struct iommu_vtd_dmar_walk record = {
		record_unit, record_reserved, record_scope, machine_behind, 0
	};
	unsigned first_unit;
	int exact;

	dmar = (const struct dmar_table *)acpi_find_table("DMAR");
	if (dmar == 0)
		return 0;

	if (dmar->header.length < sizeof(*dmar))
		return 0;

	/*
	 * The width field is one less than the number of bits, and a zero in
	 * it would therefore mean a one-bit machine.  Read as "the table did
	 * not say" instead, which is what it means -- and reported as zero
	 * rather than as one, so that nothing downstream does arithmetic on a
	 * number nobody wrote.
	 */
	iommu_record_platform(dmar->host_address_width
			      ? dmar->host_address_width + 1u : 0u,
			      (dmar->flags & DMAR_FLAG_INTR_REMAP) != 0,
			      iommu_vtd_dmar_opts_out(dmar->flags));
	iommu_record_remapping_opt_out(iommu_vtd_dmar_remap_opt_out(dmar->flags));

	first_unit = iommu_unit_count();
	exact = iommu_vtd_walk_dmar((const uint8_t *)dmar + sizeof(*dmar),
				    (const uint8_t *)dmar + dmar->header.length,
				    &record);

	/*
	 * A DMAR with no engines in it is not a machine with an IOMMU.  Left
	 * as IOMMU_NONE rather than as a vendor with an empty list, because
	 * the two mean the same thing to everything downstream and one of them
	 * looks like a bug in this file.
	 */
	if (iommu_unit_count() == first_unit) {
		iommu_record_reset();
		return 0;
	}

	iommu_record_walk(exact);

	for (unsigned i = first_unit; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);

		read_hardware(i, u->register_base, u->register_size);
	}

	return 1;
}

/*
 * ── #598: the interrupt remapping table entry ────────────────────────
 *
 * Rev 5.20 §9.9, Figure 9-9.  128 bits, low word first:
 *
 *	0	P	present
 *	1	FPD	fault processing disable
 *	2	DM	destination mode, 0 physical
 *	3	RH	redirection hint
 *	4	TM	trigger mode, 1 level
 *	7:5	DLM	delivery mode, 000b fixed
 *	15	IM	0 remapped, 1 posted (§9.10)
 *	23:16	V	vector
 *	63:32	DST	xAPIC: the id in 47:40, 63:48 and 39:32 reserved;
 *			x2APIC: all 32 bits
 *	79:64	SID	the source accepted
 *	81:80	SQ	which bits of SID count
 *	83:82	SVT	01b: verify the requester against SID and SQ
 *			10b: its bus, from SID's high byte to its low one
 *
 * Bits 14:12, 31:24 and 127:84 are reserved, and an entry with any of them set
 * is refused with fault 24h when it is used.
 *
 * ⚠️ ablations/598-irte-dst.patch puts an xAPIC id at 39:32, where it is
 * reserved -- DST[7:0] instead of DST[15:8], the slip a reader of "Destination
 * ID" makes -- and the interrupt check must catch it on the cases that encode
 * one.
 */

#define	VTD_IRTE_P		(1ULL << 0)
#define	VTD_IRTE_FPD		(1ULL << 1)
#define	VTD_IRTE_DM		(1ULL << 2)
#define	VTD_IRTE_RH		(1ULL << 3)
#define	VTD_IRTE_TM		(1ULL << 4)
#define	VTD_IRTE_DLM_MASK	(7ULL << 5)
#define	VTD_IRTE_IM		(1ULL << 15)
#define	VTD_IRTE_VECTOR(v)	((uint64_t)(v) << 16)
#define	VTD_IRTE_XAPIC_SHIFT	40
#define	VTD_IRTE_RSVD_LO	((7ULL << 12) | (0xFFULL << 24))
#define	VTD_IRTE_XAPIC_RSVD	((0xFFFFULL << 48) | (0xFFULL << 32))

#define	VTD_IRTE_SVT_REQUESTER	(1ULL << 18)	/* bits 83:82 = 01b */
#define	VTD_IRTE_SVT_BUSES	(2ULL << 18)	/* 10b, #1179 */
#define	VTD_IRTE_SVT_MASK	(3ULL << 18)
#define	VTD_IRTE_SQ_MASK	(3ULL << 16)	/* 00b: all 16 bits    */
#define	VTD_IRTE_RSVD_HI	(~0ULL << 20)	/* bits 127:84         */

int iommu_vtd_irte(const struct iommu_irte *e, int x2apic, uint64_t out[2])
{
	uint64_t lo;

	if (e == 0 || out == 0)
		return 0;

	/*
	 * In xAPIC mode eight bits, and FFH among them is every processor
	 * (LAPIC_XAPIC_ID_MAX, #659): an entry the kernel writes names one.
	 */
	if (!x2apic && e->destination > LAPIC_XAPIC_ID_MAX)
		return 0;
	if (e->buses && (e->source >> 8) > (e->source & 0xFF))
		return 0;

	lo = VTD_IRTE_P | VTD_IRTE_VECTOR(e->vector);
	if (e->level)
		lo |= VTD_IRTE_TM;
	lo |= x2apic ? (uint64_t)e->destination << 32
		     : (uint64_t)e->destination << VTD_IRTE_XAPIC_SHIFT;

	out[0] = lo;
	out[1] = (e->buses ? VTD_IRTE_SVT_BUSES : VTD_IRTE_SVT_REQUESTER)
		 | e->source;
	return 1;
}

int iommu_vtd_irte_decode(const uint64_t in[2], int x2apic,
			  struct iommu_irte *out)
{
	uint64_t lo = in[0], hi = in[1];

	/*
	 * P clear refuses, whatever the rest says: every other field is
	 * "evaluated by hardware only when the Present (P) field is Set".
	 */
	if (!(lo & VTD_IRTE_P))
		return 0;

	if ((lo & VTD_IRTE_RSVD_LO) || (hi & VTD_IRTE_RSVD_HI))
		return -1;
	if (!x2apic && (lo & VTD_IRTE_XAPIC_RSVD))
		return -1;

	/*
	 * Everything below is legal and is not what this kernel writes, so a
	 * table holding it was written by somebody else.  The last one is the
	 * one that matters: an entry with SVT 00b accepts any requester.
	 */
	if (lo & (VTD_IRTE_IM | VTD_IRTE_FPD | VTD_IRTE_DM | VTD_IRTE_RH
		  | VTD_IRTE_DLM_MASK))
		return -1;
	if (((hi & VTD_IRTE_SVT_MASK) != VTD_IRTE_SVT_REQUESTER
	     && (hi & VTD_IRTE_SVT_MASK) != VTD_IRTE_SVT_BUSES)
	    || (hi & VTD_IRTE_SQ_MASK) != 0)
		return -1;

	out->vector = (uint8_t)((lo >> 16) & 0xFF);
	out->destination = x2apic ? (uint32_t)(lo >> 32)
				  : (uint32_t)((lo >> 40) & 0xFF);
	out->level = (lo & VTD_IRTE_TM) != 0;
	out->source = (uint16_t)(hi & 0xFFFF);
	out->buses = (hi & VTD_IRTE_SVT_MASK) == VTD_IRTE_SVT_BUSES;
	return !out->buses || (out->source >> 8) <= (out->source & 0xFF) ? 1 : -1;
}

/*
 * ── #598: the message a source writes, in remappable format ──────────
 *
 * Rev 5.20 §5.1.2.2 (Figure 5-2, Tables 13 and 14), §5.1.3 for how the engine
 * turns it into an index, §5.1.5.1 and §5.1.5.2 for what software programs.
 *
 * ⚠️ The handle is SIXTEEN bits split fifteen and one: 14:0 in address bits
 * 19:5 and bit 15 apart, in address bit 2 -- and in bit 11 of a redirection
 * entry.  ablations/598-index15.patch drops the sixteenth, the slip that a
 * field called "Handle[14:0]" invites, and the check must catch it on the two
 * cases whose index needs it.
 */

#define	VTD_MSI_BASE		0xFEE00000u
#define	VTD_MSI_ID_MASK		0xFFF00000u	/* 31:20, FEEh            */
#define	VTD_MSI_FORMAT		(1u << 4)	/* 1: remappable          */
#define	VTD_MSI_SHV		(1u << 3)
#define	VTD_MSI_HANDLE15	(1u << 2)
#define	VTD_MSI_HANDLE(a)	(((a) >> 5) & 0x7FFFu)

#define	VTD_RTE_FORMAT		(1u << 16)	/* bit 48, in the high half */
#define	VTD_RTE_INDEX15		(1u << 11)
#define	VTD_RTE_DELIVERY_MASK	(7u << 8)
#define	VTD_RTE_POLARITY_LOW	(1u << 13)
#define	VTD_RTE_LEVEL		(1u << 15)
#define	VTD_RTE_MASKED		(1u << 16)

int iommu_vtd_msi(uint32_t index, uint32_t *address, uint32_t *data)
{
	if (index > 0xFFFFu || address == 0 || data == 0)
		return 0;

	*address = VTD_MSI_BASE | ((index & 0x7FFFu) << 5) | VTD_MSI_FORMAT
		 | VTD_MSI_SHV;
	if (index & 0x8000u)
		*address |= VTD_MSI_HANDLE15;

	/*
	 * Zero, with SHV set: the subhandle is zero and the handle is the
	 * whole index, the first of the four encodings §5.1.5 lists for SHV=1.
	 * A device with multiple-message MSI ORs its vector number into these
	 * low bits, which is why SHV is set at all.
	 */
	*data = 0;
	return 1;
}

int iommu_vtd_msi_decode(uint32_t address, uint32_t data, uint32_t *index)
{
	uint32_t handle;

	if ((address & VTD_MSI_ID_MASK) != VTD_MSI_BASE)
		return -1;
	if (!(address & VTD_MSI_FORMAT))
		return 0;

	handle = VTD_MSI_HANDLE(address)
	       | ((address & VTD_MSI_HANDLE15) ? 0x8000u : 0);

	if (address & VTD_MSI_SHV) {
		/* Table 14: with SHV set, data bits 31:16 are reserved. */
		if (data & 0xFFFF0000u)
			return -1;
		*index = handle + (data & 0xFFFFu);
	} else {
		*index = handle;
	}
	return 1;
}

int iommu_vtd_ioapic_rte(uint32_t index, uint8_t vector, int level,
			 int active_low, int masked, uint32_t *lo, uint32_t *hi)
{
	if (index > 0xFFFFu || lo == 0 || hi == 0)
		return 0;

	*lo = vector;
	if (index & 0x8000u)
		*lo |= VTD_RTE_INDEX15;
	if (active_low)
		*lo |= VTD_RTE_POLARITY_LOW;
	if (level)
		*lo |= VTD_RTE_LEVEL;
	if (masked)
		*lo |= VTD_RTE_MASKED;

	*hi = ((index & 0x7FFFu) << 17) | VTD_RTE_FORMAT;
	return 1;
}

int iommu_vtd_ioapic_rte_decode(uint32_t lo, uint32_t hi, uint32_t *index)
{
	if (!(hi & VTD_RTE_FORMAT))
		return 0;

	/*
	 * A delivery mode other than fixed would set SHV in the message the
	 * I/O APIC builds, and the index would then be shifted by a subhandle
	 * nobody chose (§5.1.5.1).
	 */
	if (lo & VTD_RTE_DELIVERY_MASK)
		return -1;

	*index = (hi >> 17) | ((lo & VTD_RTE_INDEX15) ? 0x8000u : 0);
	return 1;
}

/*
 * ── #598: which entry is whose ───────────────────────────────────────
 */
#define	VTD_IRT_PINS		128u
#define	VTD_IRT_MSI_FIRST	128u
#define	VTD_IRT_MSI_SLOTS	112u	/* DEVICE_MD_MSI_MAX is 16 */
#define	VTD_IRT_HPET_FIRST	240u
#define	VTD_IRT_HPET_SLOTS	16u	/* comparators 0 to 15 */

int iommu_vtd_irt_index(enum iommu_vtd_irt_source kind, unsigned n,
			uint32_t *index)
{
	if (index == 0)
		return 0;

	if (kind == IOMMU_VTD_IRT_PIN && n < VTD_IRT_PINS) {
		*index = n;
		return 1;
	}
	if (kind == IOMMU_VTD_IRT_MSI && n < VTD_IRT_MSI_SLOTS) {
		*index = VTD_IRT_MSI_FIRST + n;
		return 1;
	}
	if (kind == IOMMU_VTD_IRT_HPET && n < VTD_IRT_HPET_SLOTS) {
		*index = VTD_IRT_HPET_FIRST + n;
		return 1;
	}
	return 0;
}

/*
 * ── #598: the interrupt table's address register ─────────────────────
 *
 * Rev 5.20 §11.4.10, Figure 11-30: IRTA 63:12, EIME 11, reserved 10:4, S 3:0
 * with 2^(S+1) entries.
 */
#define	VTD_IRTA_EIME		(1ULL << 11)

int iommu_vtd_irta(uint64_t table_pa, unsigned entries, int x2apic,
		   uint64_t *out)
{
	unsigned s = 0;

	if (out == 0 || (table_pa & 0xFFFULL) != 0 || entries < 2
	    || entries > 65536u || (entries & (entries - 1u)) != 0)
		return 0;

	while ((2u << s) < entries)
		s++;

	*out = table_pa | (x2apic ? VTD_IRTA_EIME : 0) | s;
	return 1;
}

/*
 * ── #598: the one interrupt table, built and read back ───────────────
 *
 * 256 entries of sixteen bytes: one frame, and IRTA's S is 7.  Room for what
 * this kernel programs -- one I/O APIC's pins, DEVICE_MD_MSI_MAX MSI slots,
 * the HPET's comparators -- divided by iommu_vtd_irt_index() above.
 *
 * 🔴 EVERY ENTRY WRITTEN, and read back as the two words written.  Not
 * present refuses whatever else an entry holds, so asking the decoder what
 * the entries mean would accept garbage beside a clear P -- garbage that
 * becomes an interrupt the day something sets that P.
 *
 * EIME as the front end decided (#659): set when the local APIC is planned for
 * x2APIC mode and every engine has EIM, and then every entry's destination is
 * all of 63:32 (Rev 5.20 §9.9); clear otherwise, and then only 47:40 is read.
 * The word IRTA_REG will be given is composed here, so that the encoder meets
 * a real address before an engine does; nothing is written to it yet.  🔑 The
 * entries' format is read off that word, not off the decision: what the
 * engines are told and how every entry is encoded are one bit, EIME, and
 * vtd_x2apic keeps it for the entries written later, since EIME "must not"
 * change while remapping is on (§11.4.10).  vtd_ir_on() reads the word back
 * from every engine before the table is used.
 */
#define	VTD_IRT_ENTRIES		256u

_Static_assert(VTD_IRT_PINS <= VTD_IRT_MSI_FIRST
	       && VTD_IRT_MSI_FIRST + VTD_IRT_MSI_SLOTS <= VTD_IRT_HPET_FIRST
	       && VTD_IRT_HPET_FIRST + VTD_IRT_HPET_SLOTS <= VTD_IRT_ENTRIES,
	       "the index map's three ranges overlap, or run past the table");

static int vtd_x2apic;			/* #659: the entries carry 32 bits */

int iommu_vtd_irt_build(int x2apic)
{
	struct iommu_interrupt_tables t = { 0 };
	volatile uint64_t *irt;
	uint64_t pa;

	for (unsigned i = 0; i < iommu_unit_count(); i++)
		if (iommu_unit(i)->answered
		    && iommu_unit(i)->interrupt_remapping)
			t.engines++;

	pa = t.engines ? boot_frame_alloc() : 0;
	if (pa == 0
	    || !iommu_vtd_irta(pa, VTD_IRT_ENTRIES, x2apic, &t.intel_irta)) {
		iommu_record_interrupt_tables(&t);
		return 0;
	}

	vtd_x2apic = t.x2apic = (t.intel_irta & VTD_IRTA_EIME) != 0;
	t.intel_table = pa;
	t.tables = 1;
	t.frames = 1;

	irt = (volatile uint64_t *)(uintptr_t)phys_to_direct(pa);
	for (unsigned i = 0; i < VTD_IRT_ENTRIES; i++) {
		irt[i * VTD_ENTRY_WORDS + 0] = 0;
		irt[i * VTD_ENTRY_WORDS + 1] = 0;
	}

	for (unsigned i = 0; i < VTD_IRT_ENTRIES; i++)
		if (irt[i * VTD_ENTRY_WORDS + 0] == 0
		    && irt[i * VTD_ENTRY_WORDS + 1] == 0)
			t.entries++;
		else
			t.wrong++;

	iommu_record_interrupt_tables(&t);
	return t.wrong == 0;
}

/*
 * ── #598: the invalidation queue's descriptors ───────────────────────
 *
 * Rev 5.20 §6.5.2.1, 6.5.2.3, 6.5.2.8, 6.5.2.9 (Figures 6-1, 6-3, 6-8, 6-9).
 * The type is seven bits split as 11:9 and 3:0; every type here fits the low
 * four, so 11:9 stay zero.
 *
 *	context cache	type 1, G in 5:4
 *	IOTLB		type 2, G in 5:4, DW 6, DR 7, DID 31:16
 *	interrupt cache	type 4, G in bit 4 (1 = by index), IM 31:27, IIDX 47:32
 *	wait		type 5, IF 4, SW 5, FN 6, data 63:32, address in the
 *			high word
 *
 * ⚠️ ablations/598-iidx-high.patch puts IIDX at 63:48, where a fault record
 * keeps its interrupt index (§11.4.7.6) -- the same number, sixteen bits
 * higher.  The interrupt check must catch it on the two index-selective cases.
 */

#define	VTD_QI_TYPE_CONTEXT	0x1ULL
#define	VTD_QI_TYPE_IOTLB	0x2ULL
#define	VTD_QI_TYPE_IEC		0x4ULL
#define	VTD_QI_TYPE_WAIT	0x5ULL
#define	VTD_QI_G_GLOBAL		(1ULL << 4)	/* context and IOTLB: 01b */
#define	VTD_QI_IEC_BY_INDEX	(1ULL << 4)
#define	VTD_QI_IEC_IM(m)	((uint64_t)(m) << 27)
#define	VTD_QI_IEC_IIDX(i)	((uint64_t)(i) << 32)
#define	VTD_QI_WAIT_SW		(1ULL << 5)
#define	VTD_QI_WAIT_DATA(d)	((uint64_t)(d) << 32)
#define	VTD_QI_IOTLB_DW		(1ULL << 6)	/* #682: drain writes */
#define	VTD_QI_IOTLB_DR		(1ULL << 7)	/* ... and reads      */

void iommu_vtd_qi_context_global(uint64_t out[2])
{
	out[0] = VTD_QI_TYPE_CONTEXT | VTD_QI_G_GLOBAL;
	out[1] = 0;
}

/*
 * #610: how many domain ids an engine holds, from CAP.ND (bits 2:0, Rev 5.20
 * §11.4.2): 000b is 4-bit ids, 16 domains, and each step four times as many,
 * to 110b, 16-bit ids and 64K.  111b is reserved, and is read as the fewest:
 * an id the engine cannot hold has its high bits "treated as reserved by
 * hardware" (§9.3, DID), so two domains could carry one id in its tags.
 * omen's engines say 010b, 256; QEMU's 110b.
 */
#define	VTD_CAP_ND(c)		((unsigned)((c) & 0x7))

unsigned iommu_vtd_domain_ids(uint64_t cap)
{
	unsigned nd = VTD_CAP_ND(cap);

	return nd > 6 ? 16u : 1u << (4u + 2u * nd);
}

/*
 * #682: the drains an IOTLB invalidation asks of an engine.  A read or a write
 * the engine has already translated can still be queued in the root complex
 * when the invalidation completes, and a revoke returns on that completion:
 * the page goes back to the pool, and the write lands in it after someone
 * else was given it.  Drain Reads and Drain Writes ask the engine to complete
 * what it queued "before the next Invalidation Wait Descriptor ... is
 * completed", and through IOTLB_REG before it clears IVT (Rev 5.20 §6.5.2.3,
 * §6.5.4).  So:
 *  - an engine of major version 2 or later "will ignore this flag and always
 *    drain", and reports CAP.DRD and CAP.DWD as 1 for older software alone:
 *    nothing is asked of it;
 *  - one of version 1 drains only when asked, and only what CAP.DRD (bit 55)
 *    and CAP.DWD (bit 54) say it can: each is asked for where it is set --
 *    IOTLB_REG ignores DR where CAP.DRD is clear, and DW where CAP.DWD is.
 * omen's two engines are version 1.0 with both set, and so is QEMU's, which
 * queues nothing and takes the two bits as it takes the rest of a descriptor.
 */
unsigned iommu_vtd_drains(uint32_t version, uint64_t cap)
{
	unsigned drains = 0;

	if (VTD_VER_MAJOR(version) >= 2)
		return 0;
	if (VTD_CAP_DRD(cap))
		drains |= IOMMU_VTD_DRAIN_READS;
	if (VTD_CAP_DWD(cap))
		drains |= IOMMU_VTD_DRAIN_WRITES;
	return drains;
}

/* A global IOTLB invalidation, queued: DR in bit 7, DW in bit 6 (§6.5.2.3). */
void iommu_vtd_qi_iotlb_global(unsigned drains, uint64_t out[2])
{
	out[0] = VTD_QI_TYPE_IOTLB | VTD_QI_G_GLOBAL;
	if (drains & IOMMU_VTD_DRAIN_READS)
		out[0] |= VTD_QI_IOTLB_DR;
	if (drains & IOMMU_VTD_DRAIN_WRITES)
		out[0] |= VTD_QI_IOTLB_DW;
	out[1] = 0;
}

/* ... and through IOTLB_REG: DR in bit 49, DW in bit 48. */
uint64_t iommu_vtd_iotlb_global_register(unsigned drains)
{
	uint64_t v = VTD_IOTLB_IVT | VTD_IOTLB_GLOBAL;

	if (drains & IOMMU_VTD_DRAIN_READS)
		v |= VTD_IOTLB_DR;
	if (drains & IOMMU_VTD_DRAIN_WRITES)
		v |= VTD_IOTLB_DW;
	return v;
}

void iommu_vtd_qi_iec_global(uint64_t out[2])
{
	out[0] = VTD_QI_TYPE_IEC;
	out[1] = 0;
}

int iommu_vtd_qi_iec(uint32_t index, unsigned mask_log2, uint64_t out[2])
{
	if (index > 0xFFFFu || mask_log2 > 16
	    || (index & ((1u << mask_log2) - 1u)) != 0)
		return 0;

	out[0] = VTD_QI_TYPE_IEC | VTD_QI_IEC_BY_INDEX
	       | VTD_QI_IEC_IM(mask_log2) | VTD_QI_IEC_IIDX(index);
	out[1] = 0;
	return 1;
}

int iommu_vtd_qi_wait(uint64_t status_pa, uint32_t data, uint64_t out[2])
{
	if ((status_pa & 3ULL) != 0)
		return 0;

	out[0] = VTD_QI_TYPE_WAIT | VTD_QI_WAIT_SW | VTD_QI_WAIT_DATA(data);
	out[1] = status_pa;
	return 1;
}

/*
 * ── #598: the invalidation queue's ring, over a view ─────────────────
 *
 * Rev 5.20 §11.4.9: IQH at 080h, IQT at 088h, IQA at 090h; the head and the
 * tail are an index in bits 18:4.  See <cpu/iommu_backend.h> for the shape.
 */
#define	VTD_IQH			0x80
#define	VTD_IQT			0x88
#define	VTD_IQA			0x90
#define	VTD_IQ_INDEX(r)		((unsigned)(((r) >> 4) & 0x7FFFu))
#define	VTD_FSTS_IQE		(1u << 4)	/* a descriptor it refused  */
#define	VTD_FSTS_ITE		(1u << 6)	/* an answer that never came */

uint32_t iommu_vtd_queue_place(struct iommu_vtd_queue *q,
			       const uint64_t (*desc)[2], unsigned n)
{
	unsigned head = VTD_IQ_INDEX(*q->iqh);
	unsigned room, t = q->tail;
	uint64_t wait[2];
	uint32_t seq;

	/*
	 * A head outside the ring is not a position this kernel can count
	 * room from, so nothing is written behind it.
	 */
	if (head >= IOMMU_VTD_QUEUE_SLOTS || t >= IOMMU_VTD_QUEUE_SLOTS)
		return 0;

	/*
	 * One slot always stays empty.  A tail that caught up with the head
	 * would read as an empty ring, and the engine would stop with every
	 * descriptor still in it.
	 */
	room = (head + IOMMU_VTD_QUEUE_SLOTS - t - 1u) % IOMMU_VTD_QUEUE_SLOTS;
	if (n >= room)
		return 0;

	/* Never zero: zero is what a cell nobody has written holds. */
	seq = q->seq + 1u;
	if (seq == 0)
		seq = 1;
	if (!iommu_vtd_qi_wait(q->status_pa, seq, wait))
		return 0;

	for (unsigned i = 0; i < n; i++) {
		q->ring[2 * t + 0] = desc[i][0];
		q->ring[2 * t + 1] = desc[i][1];
		t = (t + 1u) % IOMMU_VTD_QUEUE_SLOTS;
	}
	q->ring[2 * t + 0] = wait[0];
	q->ring[2 * t + 1] = wait[1];

	q->tail = (t + 1u) % IOMMU_VTD_QUEUE_SLOTS;
	q->seq = seq;
	return seq;
}

/*
 * ⚠️ After the slots, and nothing between: the slots are ordinary memory and
 * the tail a register, both written through volatile pointers, so neither the
 * compiler nor an x86 processor lets the engine see the new tail before the
 * descriptors it covers.
 *
 * ⚠️ ablations/598-qi-tail-unshifted.patch writes the tail as an index and
 * not in bits 18:4: the fabricated check's ringing case must count it wrong,
 * and an engine never sees its descriptors, so the enable fails.
 */
void iommu_vtd_queue_ring(const struct iommu_vtd_queue *q)
{
	*q->iqt = (uint64_t)q->tail << 4;
}

/*
 * ICE is not here on purpose: a bad device-TLB answer is recorded and the
 * engine "continues with processing of descriptors as normal" (§6.5.2.11),
 * and this kernel sends no device-TLB invalidations to be answered.
 */
int iommu_vtd_queue_wait(const struct iommu_vtd_queue *q, uint32_t seq,
			 unsigned spins)
{
	for (unsigned i = 0; i < spins; i++) {
		if (*q->status == seq)
			return 1;
		if (*q->fsts & (VTD_FSTS_IQE | VTD_FSTS_ITE))
			return -1;
		__asm__ __volatile__("pause" : : : "memory");
	}

	return *q->status == seq ? 1 : 0;
}

/*
 * ── #598 point 1: each engine's queue, live ──────────────────────────
 *
 * One ring per engine, each with its own IQA, and one status frame for all of
 * them, a cache line each.  The lock is the ring's own and masks interrupts
 * (hw_lock).  Every caller today also holds iommu_domain_lock, a mutex -- but
 * the remapping phases will forget interrupt entries from paths that cannot
 * sleep, and a ring two of those share must not depend on a lock they do not
 * take.
 */
#define	VTD_QUEUE_SPINS		1000000u
#define	VTD_STATUS_STRIDE	64u

static struct iommu_vtd_queue		vtd_queue[IOMMU_MAX_UNITS];
static struct iommu_queue_counts	vtd_counts[IOMMU_MAX_UNITS];
static hw_lock_data_t			vtd_queue_lock[IOMMU_MAX_UNITS];
static uint64_t				vtd_status_frame;

/*
 * Rev 5.20 §6.5.2, in its order: nothing in flight through the registers, the
 * tail at zero, the ring's address and size, then QIE -- and QIES read back,
 * because the queue is not on until the engine says so.
 *
 * ⚠️ A queue whoever ran before us left on is drained and turned off first.
 * IQA "should not be modified while the invalidation queue is not empty", and
 * turning the queue off is the only thing that puts IQH back to zero.  An
 * engine whose old queue never drains -- an error left pending in it -- is
 * not taken over at all.
 */
static int vtd_queue_start(unsigned unit, volatile uint8_t *regs, unsigned iro)
{
	struct iommu_vtd_queue *q;
	uint64_t ring_pa;
	uint32_t keep;

	if (unit >= IOMMU_MAX_UNITS)
		return 0;
	q = &vtd_queue[unit];

	if (*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_QIES) {
		unsigned spin = 0;

		while (VTD_IQ_INDEX(*(volatile uint64_t *)(regs + VTD_IQH))
		       != VTD_IQ_INDEX(*(volatile uint64_t *)(regs + VTD_IQT)))
			if (++spin == VTD_QUEUE_SPINS)
				return 0;

		keep = *(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_KEEP;
		*(volatile uint32_t *)(regs + VTD_GCMD) =
			keep & ~(uint32_t)VTD_GCMD_QIE;
		if (!wait_bit(regs, VTD_GSTS, VTD_GSTS_QIES, 0, 0))
			return 0;
	}

	if (!wait_bit(regs, VTD_CCMD, VTD_CCMD_ICC, 0, 1)
	    || !wait_bit(regs, iro + 8, VTD_IOTLB_IVT, 0, 1))
		return 0;

	if (vtd_status_frame == 0)
		vtd_status_frame = boot_frame_alloc();
	ring_pa = boot_frame_alloc();
	if (vtd_status_frame == 0 || ring_pa == 0)
		return 0;

	q->iqh = (volatile uint64_t *)(regs + VTD_IQH);
	q->iqt = (volatile uint64_t *)(regs + VTD_IQT);
	q->fsts = (volatile uint32_t *)(regs + VTD_FSTS);
	q->ring = (volatile uint64_t *)(uintptr_t)phys_to_direct(ring_pa);
	q->status_pa = vtd_status_frame + (uint64_t)unit * VTD_STATUS_STRIDE;
	q->status = (volatile uint32_t *)(uintptr_t)phys_to_direct(q->status_pa);
	q->tail = 0;
	q->seq = 0;

	*q->iqt = 0;
	*(volatile uint64_t *)(regs + VTD_IQA) = ring_pa;	/* DW 0, QS 0 */

	keep = *(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_KEEP;
	*(volatile uint32_t *)(regs + VTD_GCMD) = keep | (uint32_t)VTD_GCMD_QIE;
	if (!wait_bit(regs, VTD_GSTS, VTD_GSTS_QIES, 1, 0))
		return 0;

	vtd_counts[unit].on = 1;
	return 1;
}

/*
 * Started by this kernel, by translation or by remapping, whichever
 * came first: the second must not take over a queue the first is using.
 */
static int vtd_queue_running(unsigned unit)
{
	return unit < IOMMU_MAX_UNITS && vtd_counts[unit].on;
}

/*
 * Send `n' descriptors and return once the engine has done them.  A failure
 * is kept, the first time, with the fault status and the two ends as they
 * were, for whoever prints (iommu_queue_counts); this code does not print.
 *
 * ⚠️ A queue the engine stopped (IQE, ITE) stays stopped: every submission
 * after it fails at once on the same bit, which is a loud failure and not a
 * silent one.  Putting it back would mean finding and replacing the descriptor
 * the engine refused, and that is not written yet.
 */
static int vtd_queue_submit(unsigned unit, const uint64_t (*desc)[2], unsigned n)
{
	struct iommu_vtd_queue *q = &vtd_queue[unit];
	struct iommu_queue_counts *c = &vtd_counts[unit];
	unsigned before;
	uint32_t seq;
	int answer = 0;

	hw_lock_lock(&vtd_queue_lock[unit]);

	before = q->tail;
	seq = iommu_vtd_queue_place(q, desc, n);
	if (seq != 0) {
		iommu_vtd_queue_ring(q);
		answer = iommu_vtd_queue_wait(q, seq, VTD_QUEUE_SPINS);
	}

	if (answer == 1) {
		c->waits++;
		c->descriptors += n + 1u;
		if (q->tail < before)
			c->turns++;
	} else if (c->stopped == IOMMU_QUEUE_RUNNING) {
		c->stopped = seq == 0 ? IOMMU_QUEUE_NO_ROOM
			   : answer < 0 ? IOMMU_QUEUE_REFUSED
			   : IOMMU_QUEUE_SILENT;
		c->fsts = *q->fsts;
		c->head = VTD_IQ_INDEX(*q->iqh);
		c->tail = q->tail;
	}

	hw_lock_unlock(&vtd_queue_lock[unit]);
	return answer == 1;
}

/*
 * The context cache and the IOTLB, or the IOTLB alone, globally: through the
 * queue once it is on, through the two registers on an engine that has none.
 * The order needs no wait between the two descriptors: an IOTLB invalidation
 * runs only after every context-cache one ahead of it (§6.5.2.12).
 *
 * 🔴 NEVER BOTH.  Once QIES is set, "software must submit invalidation
 * commands only through the IQ" (§6.5.2) -- and QEMU's engine then ignores a
 * register command and leaves its busy bit set, so the register form would not
 * fail at once: it would spin to its bound and answer no.
 * ablations/598-qi-flush-by-register.patch does that for a flush, and entry
 * 16's grants must then fail.
 *
 * #682: either way the IOTLB invalidation asks for the drains the engine
 * offers (iommu_vtd_drains()), so that a revoke completes only once what the
 * engine had already translated has landed.
 */
static int vtd_forget(unsigned unit, volatile uint8_t *regs, unsigned iro,
		      int contexts)
{
	const struct iommu_unit *u = iommu_unit(unit);
	unsigned drains = u != 0 ? iommu_vtd_drains(u->version,
						    u->vendor_caps[0]) : 0;

	if (unit < IOMMU_MAX_UNITS && vtd_counts[unit].on) {
		uint64_t cc[2], io[2];

		iommu_vtd_qi_context_global(cc);
		iommu_vtd_qi_iotlb_global(drains, io);

		const uint64_t both[2][2] = { { cc[0], cc[1] },
					      { io[0], io[1] } };

		return contexts ? vtd_queue_submit(unit, both, 2)
				: vtd_queue_submit(unit, both + 1, 1);
	}

	if (contexts) {
		*(volatile uint64_t *)(regs + VTD_CCMD) =
			VTD_CCMD_ICC | VTD_CCMD_GLOBAL;
		if (!wait_bit(regs, VTD_CCMD, VTD_CCMD_ICC, 0, 1))
			return 0;
	}

	*(volatile uint64_t *)(regs + iro + 8) =
		iommu_vtd_iotlb_global_register(drains);
	return wait_bit(regs, iro + 8, VTD_IOTLB_IVT, 0, 1);
}

int iommu_queue_counts(unsigned unit, struct iommu_queue_counts *out)
{
	if (unit >= IOMMU_MAX_UNITS || out == 0 || !vtd_counts[unit].on)
		return 0;

	hw_lock_lock(&vtd_queue_lock[unit]);
	*out = vtd_counts[unit];
	hw_lock_unlock(&vtd_queue_lock[unit]);
	return 1;
}

/*
 * Send `n' waits through unit's queue, one submission each, and answer how
 * many came back.  For the boot: enough of them take the tail round the ring,
 * and the head a real engine reports after it wraps is the one thing the
 * fabricated check can only assume.
 */
unsigned iommu_queue_exercise(unsigned unit, unsigned n)
{
	unsigned answered = 0;

	if (unit >= IOMMU_MAX_UNITS || !vtd_counts[unit].on)
		return 0;

	for (unsigned i = 0; i < n; i++)
		answered += (unsigned)vtd_queue_submit(unit, 0, 0);

	return answered;
}

/*
 * ── #598: entries written while the engines may be reading them ──────
 *
 * Which engines remap is this kernel's record, set for each engine that
 * confirmed IRES when remapping was turned on -- not a register read on every
 * write, because an engine this kernel did not turn on is not one whose cache
 * it may assume anything about.
 */
static int	vtd_remapping[IOMMU_MAX_UNITS];
/* #684: GSTS.CFIS as each engine read it once IRES was set. */
static uint8_t	vtd_cfis[IOMMU_MAX_UNITS];
static int	vtd_irt_uncached;	/* a remapping engine has ECAP.C clear */

int iommu_vtd_remapping(void)
{
	for (unsigned i = 0; i < IOMMU_MAX_UNITS; i++)
		if (vtd_remapping[i])
			return 1;
	return 0;
}

/*
 * One 16-byte store (iommu_store_entry16(), C20): a present entry rewritten in two
 * would be, between them, the new vector to the old destination, or the old
 * source let in.  Then the line out of the caches for an engine that does not
 * snoop, and every engine that remaps told to forget the entry, each through
 * its own queue -- register-based invalidation cannot reach the interrupt
 * entry cache (§6.5.1).
 */
static int vtd_irte_write(uint32_t index, const uint64_t e[2])
{
	const struct iommu_interrupt_tables *t = iommu_interrupt_tables();
	volatile uint64_t *slot;
	uint64_t d[2];

	if (t->intel_table == 0 || index >= VTD_IRT_ENTRIES
	    || !iommu_vtd_qi_iec(index, 0, d))
		return 0;

	const uint64_t iec[1][2] = { { d[0], d[1] } };

	slot = (volatile uint64_t *)(uintptr_t)
		phys_to_direct(t->intel_table + (uint64_t)index * 16u);
	if (!iommu_store_entry16(slot, e))
		return 0;

	if (vtd_irt_uncached)
		iommu_flush_line(slot);

	for (unsigned u = 0; u < IOMMU_MAX_UNITS; u++)
		if (vtd_remapping[u] && !vtd_queue_submit(u, iec, 1))
			return 0;
	return 1;
}

/*
 * A pin's entry names the I/O APIC as its only source, so the pin's own
 * redirection entry is the one thing that can use it -- edge or level as the
 * pin is, because a level-triggered pin's entry and redirection entry must
 * agree on the vector for the broadcast EOI to clear it (§5.1.5.1).
 */
int iommu_vtd_remap_pin(unsigned pin, uint16_t source, uint8_t vector,
			uint32_t apic_id, int level, int active_low,
			uint32_t *lo, uint32_t *hi)
{
	struct iommu_irte e = { vector, apic_id, level, source, 0 };
	uint32_t index;
	uint64_t w[2];

	if (!iommu_vtd_irt_index(IOMMU_VTD_IRT_PIN, pin, &index)
	    || !iommu_vtd_irte(&e, vtd_x2apic, w) || !vtd_irte_write(index, w))
		return 0;

	return iommu_vtd_ioapic_rte(index, vector, level, active_low, 0,
				    lo, hi);
}

/* A slot's entry names what the messages of the function given it carry, and is
 * always edge (MSI). */
int iommu_vtd_remap_msi(unsigned slot, uint16_t source, int buses,
			uint8_t vector, uint32_t apic_id, uint64_t *address,
			uint32_t *data)
{
	struct iommu_irte e = { vector, apic_id, 0, source, buses };
	uint32_t index, a, dw;
	uint64_t w[2];

	if (!iommu_vtd_irt_index(IOMMU_VTD_IRT_MSI, slot, &index)
	    || !iommu_vtd_irte(&e, vtd_x2apic, w) || !vtd_irte_write(index, w)
	    || !iommu_vtd_msi(index, &a, &dw))
		return 0;

	*address = a;
	*data = dw;
	return 1;
}

/*
 * The HPET's comparator, whose FSB message carries the requester id the
 * DMAR's HPET scope names; edge, like every message.  The words given back are
 * the remappable format of entry 240 + n, for its FSB route register (#598).
 * The source is matched exactly (SQ 00b), as every entry here is: whether a
 * platform's HPET sends with the function its scope names is for the engine
 * to say, and Linux's answer -- ignore the function -- is taken only if one
 * does not.  Said where it can be: a refused tick stops a -H boot before
 * the fault reporter's thread runs, and -C's burn-in reads the engines out
 * before its panic (iommu_fault_report_now()).
 *
 * Composed by iommu_vtd_hpet_words() and only then written: the words alone
 * are what the boot's self-test decodes back for an invented source
 * (iommu_interrupt_check()), since no QEMU table names an HPET -- in both
 * modes, which is why the mode is an argument and not the table's (#659).
 */
int iommu_vtd_hpet_words(unsigned comparator, uint16_t source, uint8_t vector,
			 uint32_t apic_id, int x2apic, uint32_t *index,
			 uint64_t irte[2], uint32_t *address, uint32_t *data)
{
	struct iommu_irte e = { vector, apic_id, 0, source, 0 };

	return iommu_vtd_irt_index(IOMMU_VTD_IRT_HPET, comparator, index)
	       && iommu_vtd_irte(&e, x2apic, irte)
	       && iommu_vtd_msi(*index, address, data);
}

int iommu_vtd_remap_hpet(unsigned comparator, uint16_t source, uint8_t vector,
			 uint32_t apic_id, uint32_t *address, uint32_t *data)
{
	uint32_t index, a, d;
	uint64_t w[2];

	/*
	 * The caller's words only once the entry is written: a zero answer
	 * leaves them as they came in, as <cpu/iommu.h> has these calls do,
	 * and not naming an entry nobody wrote.
	 */
	if (!iommu_vtd_hpet_words(comparator, source, vector, apic_id,
				  vtd_x2apic, &index, w, &a, &d)
	    || !vtd_irte_write(index, w))
		return 0;
	*address = a;
	*data = d;
	return 1;
}

/*
 * #684: whether a slot's entry is live, read from the table -- Present, bit 0
 * (Rev 5.20 §9.10) -- and not from what a write answered.
 */
int iommu_vtd_msi_live(unsigned slot)
{
	const struct iommu_interrupt_tables *t = iommu_interrupt_tables();
	uint32_t index;

	if (t->intel_table == 0
	    || !iommu_vtd_irt_index(IOMMU_VTD_IRT_MSI, slot, &index)
	    || index >= VTD_IRT_ENTRIES)
		return 0;
	return (((volatile uint64_t *)(uintptr_t)
		 phys_to_direct(t->intel_table + (uint64_t)index * 16u))[0]
		& 1u) != 0;
}

/* #684: answers whether the entry is gone, as AMD's does. */
int iommu_vtd_forget_msi(unsigned slot)
{
	static const uint64_t absent[2] = { 0, 0 };
	uint32_t index;

	if (!iommu_vtd_irt_index(IOMMU_VTD_IRT_MSI, slot, &index))
		return 1;		/* no entry was ever this slot's */
	return vtd_irte_write(index, absent);
}

/*
 * ── #598 phase 4: remapping turned on ────────────────────────────────
 *
 * Rev 5.20 §11.4.4 and §11.4.10, per engine: the queue first -- the only way
 * the interrupt entry cache can be told anything -- then the table out of the
 * caches for an engine whose reads do not snoop, IRTA, SIRTP and IRTPS read
 * back, the whole interrupt entry cache forgotten unless ESIRTPS says SIRTP
 * did it, CFI clear, and IRE with IRES read back.
 *
 * 🔴 CFI CLEAR IS THE POINT.  With it clear a message in compatibility format
 * is refused (fault 25h) -- the raw write #598 is about.  A firmware that left
 * it set would have every such message pass, and the carried-over status in
 * VTD_GSTS_KEEP would keep it set on every later command; so it is cleared,
 * and read back clear, before remapping is turned on.
 *
 * ⚠️ ALL OR NOTHING over the machine.  One table and one format for every
 * source: a remappable message reaching an engine that does not remap is not
 * a remapped interrupt.  An engine that fails turns off the ones turned on
 * before it.
 */
#define	VTD_IRTA_REG		0xB8
#define	VTD_GCMD_IRE		(1ULL << 25)	/* interrupt remapping enable */
#define	VTD_GSTS_IRES		(1ULL << 25)
#define	VTD_GCMD_SIRTP		(1ULL << 24)	/* set interrupt table pointer */
#define	VTD_GSTS_IRTPS		(1ULL << 24)
#define	VTD_GCMD_CFI		(1ULL << 23)	/* compatibility format passes */
#define	VTD_GSTS_CFIS		(1ULL << 23)
#define	VTD_CAP_ESIRTPS(c)	((((c) >> 62) & 0x1) != 0)

static void vtd_ir_off(volatile uint8_t *regs)
{
	uint32_t keep = *(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_KEEP;

	*(volatile uint32_t *)(regs + VTD_GCMD) = keep & ~(uint32_t)VTD_GCMD_IRE;
	(void) wait_bit(regs, VTD_GSTS, VTD_GSTS_IRES, 0, 0);
}

static unsigned vtd_ir_found_on;	/* #659: engines a predecessor left on */

static int vtd_ir_on(unsigned unit, volatile uint8_t *regs,
		     const struct iommu_unit *u,
		     const struct iommu_interrupt_tables *t)
{
	uint32_t keep;

	/*
	 * Off first, where whoever ran before us left remapping on (#659):
	 * EIME "must not" be modified while it is active (IRES=1, Rev 5.20
	 * §11.4.10), and the table it reads is about to be replaced.  Linux,
	 * outside kdump, turns a remapping it finds on off before programming
	 * it.  Counted, for the boot to say: QEMU never leaves it on, so only
	 * a firmware can show this path.
	 */
	if (*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_IRES) {
		vtd_ir_found_on++;
		vtd_ir_off(regs);
		if (*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_IRES)
			return 0;
	}

	if (!vtd_queue_running(unit)
	    && !vtd_queue_start(unit, regs, VTD_ECAP_IRO(u->vendor_caps[1])))
		return 0;

	if (!VTD_ECAP_COHERENT(u->vendor_caps[1])) {
		vtd_irt_uncached = 1;
		for (uint64_t off = 0; off < 4096u; off += 64u)
			iommu_flush_line((const volatile void *)(uintptr_t)
				       phys_to_direct(t->intel_table + off));
	}

	*(volatile uint64_t *)(regs + VTD_IRTA_REG) = t->intel_irta;
	keep = *(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_KEEP;
	*(volatile uint32_t *)(regs + VTD_GCMD) = keep | (uint32_t)VTD_GCMD_SIRTP;
	if (!wait_bit(regs, VTD_GSTS, VTD_GSTS_IRTPS, 1, 0))
		return 0;

	/*
	 * Read back (#659): IRTA_REG is RW (Rev 5.20 §11.4.10), and the word it
	 * holds is this engine's format -- EIME says how wide it reads every
	 * entry's destination, and is RsvdZ on an engine without EIM -- which
	 * the boot then names as read.  An engine that did not take the word as
	 * written is not given the table.
	 */
	if (*(volatile uint64_t *)(regs + VTD_IRTA_REG) != t->intel_irta)
		return 0;

	if (!VTD_CAP_ESIRTPS(u->vendor_caps[0])) {
		uint64_t d[2];

		iommu_vtd_qi_iec_global(d);

		const uint64_t all[1][2] = { { d[0], d[1] } };

		if (!vtd_queue_submit(unit, all, 1))
			return 0;
	}

	keep = *(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_KEEP;
	if (keep & VTD_GSTS_CFIS) {
		keep &= ~(uint32_t)VTD_GCMD_CFI;
		*(volatile uint32_t *)(regs + VTD_GCMD) = keep;
		if (!wait_bit(regs, VTD_GSTS, VTD_GSTS_CFIS, 0, 0))
			return 0;
	}

	*(volatile uint32_t *)(regs + VTD_GCMD) = keep | (uint32_t)VTD_GCMD_IRE;
	if (!wait_bit(regs, VTD_GSTS, VTD_GSTS_IRES, 1, 0))
		return 0;

	/*
	 * #684: and CFIS as it reads with remapping on, which is what the boot
	 * names.  It was read before IRE alone, so "a message in the old format
	 * refused" was a sentence about the request, not the engine.
	 */
	if (unit < IOMMU_MAX_UNITS)
		vtd_cfis[unit] = (*(volatile uint32_t *)(regs + VTD_GSTS)
				  & VTD_GSTS_CFIS) != 0;
	return 1;
}

unsigned iommu_vtd_ir_enable(void)
{
	const struct iommu_interrupt_tables *t = iommu_interrupt_tables();
	unsigned on = 0;

	if (t->intel_table == 0 || iommu_unit_count() > IOMMU_MAX_UNITS)
		return 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs =
			(volatile uint8_t *)(uintptr_t)u->register_va;

		if (regs != 0 && vtd_ir_on(i, regs, u, t)) {
			vtd_remapping[i] = 1;
			on++;
			continue;
		}

		if (regs != 0)
			vtd_ir_off(regs);
		for (unsigned j = 0; j < i; j++) {
			vtd_ir_off((volatile uint8_t *)(uintptr_t)
				   iommu_unit(j)->register_va);
			vtd_remapping[j] = 0;
		}
		return 0;
	}

	return on;
}

/* #684: whether the engine's CFIS read set once its remapping was on. */
int iommu_vtd_unit_cfis(unsigned unit)
{
	return unit < IOMMU_MAX_UNITS && vtd_cfis[unit];
}

int iommu_vtd_unit_remapping(unsigned unit)
{
	return unit < IOMMU_MAX_UNITS && vtd_remapping[unit];
}

unsigned iommu_vtd_ir_found_on(void)
{
	return vtd_ir_found_on;
}

/*
 * #659: a boot that remaps nothing, whose messages are all in the old format:
 * every engine a predecessor left remapping turned off, as Linux turns it off
 * outside kdump, and counted with vtd_ir_on()'s finds.  EIME and CFI are
 * left as found: with IRES clear neither is read (§5.1.4).
 */
void iommu_vtd_ir_off_inherited(void)
{
	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs =
			(volatile uint8_t *)(uintptr_t)u->register_va;

		if (!u->answered || regs == 0
		    || !(*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_IRES))
			continue;
		vtd_ir_found_on++;
		vtd_ir_off(regs);
	}
}

/* How many engines remap now, by their own status rather than this kernel's. */
unsigned iommu_vtd_ir_running(void)
{
	unsigned on = 0;

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs =
			(volatile uint8_t *)(uintptr_t)u->register_va;

		if (u->answered && regs != 0
		    && (*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_IRES))
			on++;
	}
	return on;
}

/*
 * ── #683: every engine taken over as found ──────────────────────────
 *
 * Whoever ran an engine before this kernel may have left its protected memory
 * on, its fault interrupt unmasked, its invalidation queue stopped on an error
 * and its fault records full, and nothing here looked:
 *
 *	PMEN	"DMA requests blocked due to protected memory region violation
 *		are not recorded or reported as remapping faults" (Rev 5.20,
 *		PMEN_REG): a device kept out of memory, and no fault to say so.
 *		Turned off where the engine has protected regions -- CAP.PLMR or
 *		PHMR; without them the register is read-only -- its reserved bits
 *		kept, and PRS waited for, as the register asks before it is
 *		written again.
 *	FECTL	IM clear sends a message at the first fault, on the vector a
 *		predecessor gave: this kernel polls (#599) and claims no such
 *		vector.  Masked, "Hardware is prohibited from sending the
 *		interrupt message when this field is Set".
 *	FSTS	IQE and ITE stop the queue's fetches until software clears them
 *		(§6.5.2.11), and iommu_vtd_queue_wait() answers -1 while either
 *		is set, so turning either on failed after whoever ran before.
 *		ICE with them; all three are cleared by writing them.
 *	records	every fault record a predecessor left, and PFO: the first poll
 *		reported them as this kernel's, as a refusal under
 *		pass-through.  Freed unread, and PFO cleared after them, as the
 *		drain clears it.
 *
 * In every boot, before anything programs an engine; counted, and each engine
 * read back, for the boot to say.
 */
#define	VTD_FECTL		0x38
#define	VTD_FECTL_IM		(1u << 31)	/* no fault message sent       */
#define	VTD_PMEN		0x64
#define	VTD_PMEN_EPM		(1u << 31)	/* protected memory enabled    */
#define	VTD_PMEN_PRS		(1u << 0)	/* ... as its status says      */
#define	VTD_CAP_PLMR(c)		((((c) >> 5) & 0x1) != 0)
#define	VTD_CAP_PHMR(c)		((((c) >> 6) & 0x1) != 0)
#define	VTD_FSTS_ICE		(1u << 5)	/* a device-TLB answer refused */
#define	VTD_FSTS_QUEUE		(VTD_FSTS_IQE | VTD_FSTS_ICE | VTD_FSTS_ITE)
#define	VTD_IQA_DW		(1ULL << 11)	/* 256-bit descriptors         */
#define	VTD_TAKEOVER_FIXES	16u		/* refusals corrected, at most */
#define	VTD_TAKEOVER_DONE	0x683u		/* what its waits write        */

/*
 * One descriptor written into a predecessor's ring, at an offset from its base:
 * IQA's bits 63:12, the queue 2^QS 4 KB pages long (IQA's bits 2:0), and its
 * descriptors 16 bytes, or 32 where IQA.DW says so, whose upper half is zeroed
 * here (Rev 5.20, IQA_REG).  The ring is not this kernel's memory: its page is
 * mapped for the write, and found only through what the engine says of it.
 */
static int vtd_ring_put(volatile uint8_t *regs, uint64_t offset,
			const uint64_t d[2])
{
	uint64_t iqa = *(volatile uint64_t *)(regs + VTD_IQA);
	uint64_t at = (iqa & ~0xFFFULL) + offset % (4096ULL << (iqa & 7u));
	uint64_t va = pmap_map_device(at & ~0xFFFULL, 4096);
	volatile uint64_t *slot;

	if (va == 0)
		return 0;
	slot = (volatile uint64_t *)(uintptr_t)(va + (at & 0xFFFu));
	slot[0] = d[0];
	slot[1] = d[1];
	if (iqa & VTD_IQA_DW) {
		slot[2] = 0;
		slot[3] = 0;
	}
	return 1;
}

/*
 * #683: protected memory a predecessor left on, turned off -- EPM cleared with
 * every other bit written back as read (bits 30:1 are RsvdP, PRS read-only),
 * and PRS waited for, bounded as every wait here is.  Only where CAP.PLMR or
 * CAP.PHMR says the engine has PMEN: with neither the register is not there to
 * write.  Over any view of the register, so that a fabricated engine asks it
 * (iommu_vtd_pmen_check()).
 */
int iommu_vtd_pmen_off(const struct iommu_vtd_pmen *p, int *left)
{
	uint32_t pmen;
	int found = 0;

	*left = 0;
	if (!VTD_CAP_PLMR(p->cap) && !VTD_CAP_PHMR(p->cap))
		return 0;

	pmen = *p->pmen;
	if (pmen & (VTD_PMEN_EPM | VTD_PMEN_PRS)) {
		found = 1;
		*p->pmen = pmen & ~VTD_PMEN_EPM;
		(void) wait_bit((volatile uint8_t *)p->status, 0, VTD_PMEN_PRS,
				0, 0);
	}
	*left = (*p->pmen & VTD_PMEN_EPM) != 0
		|| (*p->status & VTD_PMEN_PRS) != 0;
	return found;
}

void iommu_vtd_take_over(struct iommu_takeover *out)
{
	*out = (struct iommu_takeover){ 0 };

	for (unsigned i = 0; i < iommu_unit_count(); i++) {
		const struct iommu_unit *u = iommu_unit(i);
		volatile uint8_t *regs =
			(volatile uint8_t *)(uintptr_t)u->register_va;
		struct iommu_vtd_records v;
		uint32_t fectl, fsts;

		if (!u->answered || regs == 0)
			continue;
		out->engines++;

		{
			struct iommu_vtd_pmen p;
			int left;

			p.pmen = (volatile uint32_t *)(regs + VTD_PMEN);
			p.status = p.pmen;
			p.cap = u->vendor_caps[0];
			if (iommu_vtd_pmen_off(&p, &left))
				out->pmen_found++;
			if (left)
				out->pmen_left++;
		}

		fectl = *(volatile uint32_t *)(regs + VTD_FECTL);
		if (!(fectl & VTD_FECTL_IM)) {
			out->fectl_found++;
			*(volatile uint32_t *)(regs + VTD_FECTL) =
				fectl | VTD_FECTL_IM;
		}
		if (!(*(volatile uint32_t *)(regs + VTD_FECTL) & VTD_FECTL_IM))
			out->fectl_left++;

		fsts = *(volatile uint32_t *)(regs + VTD_FSTS);
		if (fsts & VTD_FSTS_QUEUE) {
			out->errors_found++;
			*(volatile uint32_t *)(regs + VTD_FSTS) =
				fsts & VTD_FSTS_QUEUE;
		}

		/*
		 * A queue a predecessor left on, quiesced and turned off: this
		 * kernel starts its own where it wants one (vtd_queue_start()).
		 * "Once enabled, to disable the queued invalidation interface,
		 * software must: Quiesce the invalidation queue.  The
		 * invalidation queue is considered quiesced when the queue is
		 * empty (head and tail registers equal) and the last descriptor
		 * completed is an Invalidation Wait Descriptor" (§6.5.2) -- and
		 * QEMU turns off no other.  So:
		 *  - a queue stopped on an error has the descriptor it refused
		 *    corrected, as §6.5.2.11 asks before IQE is cleared: a wait
		 *    in its place, writing this kernel's status cell.  IQE is
		 *    cleared and the tail written again -- QEMU fetches at a
		 *    write of the tail, an engine at the clear -- as often as it
		 *    refuses one, VTD_TAKEOVER_FIXES times at most;
		 *  - once its head is its tail, a wait of this kernel's goes at
		 *    the tail, so that the last descriptor completed is one, and
		 *    its status write is waited for;
		 *  - then it is turned off, and counted off only where QIES
		 *    says so.
		 * The status cell is the one this unit's own queue uses later
		 * (vtd_queue_start()), free until then.
		 */
		if ((*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_QIES)
		    && !vtd_queue_running(i) && i < IOMMU_MAX_UNITS) {
			uint64_t status_pa = 0, d[2];
			volatile uint32_t *status = 0;
			unsigned fixes = 0;
			int quiesced = 0;

			if (vtd_status_frame == 0)
				vtd_status_frame = boot_frame_alloc();
			if (vtd_status_frame != 0) {
				status_pa = vtd_status_frame
					    + (uint64_t)i * VTD_STATUS_STRIDE;
				status = (volatile uint32_t *)(uintptr_t)
					 phys_to_direct(status_pa);
			}

			if (status != 0
			    && iommu_vtd_qi_wait(status_pa, VTD_TAKEOVER_DONE, d)) {
				uint64_t iqa = *(volatile uint64_t *)(regs + VTD_IQA);
				uint64_t t;

				*(volatile uint64_t *)(regs + VTD_IQT) =
					*(volatile uint64_t *)(regs + VTD_IQT);
				for (unsigned spin = 0; spin < VTD_QUEUE_SPINS; spin++) {
					uint32_t f = *(volatile uint32_t *)(regs + VTD_FSTS);

					if (f & VTD_FSTS_IQE) {
						if (fixes == VTD_TAKEOVER_FIXES
						    || !vtd_ring_put(regs,
							   *(volatile uint64_t *)
							   (regs + VTD_IQH)
							   & 0x7FFF0ULL, d))
							break;
						fixes++;
					}
					if (f & VTD_FSTS_QUEUE) {
						*(volatile uint32_t *)(regs + VTD_FSTS) =
							f & VTD_FSTS_QUEUE;
						*(volatile uint64_t *)(regs + VTD_IQT) =
							*(volatile uint64_t *)(regs + VTD_IQT);
						continue;
					}
					if (VTD_IQ_INDEX(*(volatile uint64_t *)(regs + VTD_IQH))
					    == VTD_IQ_INDEX(*(volatile uint64_t *)(regs + VTD_IQT)))
						break;
				}

				t = *(volatile uint64_t *)(regs + VTD_IQT) & 0x7FFF0ULL;
				*status = 0;
				if (VTD_IQ_INDEX(*(volatile uint64_t *)(regs + VTD_IQH))
				    == VTD_IQ_INDEX(t)
				    && !(*(volatile uint32_t *)(regs + VTD_FSTS)
					 & (VTD_FSTS_IQE | VTD_FSTS_ITE))
				    && vtd_ring_put(regs, t, d)) {
					*(volatile uint64_t *)(regs + VTD_IQT) =
						(t + ((iqa & VTD_IQA_DW) ? 32u : 16u))
						% (4096ULL << (iqa & 7u));
					for (unsigned spin = 0;
					     spin < VTD_QUEUE_SPINS
					     && *status != VTD_TAKEOVER_DONE; spin++)
						;
					quiesced = *status == VTD_TAKEOVER_DONE
						   && VTD_IQ_INDEX(*(volatile uint64_t *)
								   (regs + VTD_IQH))
						      == VTD_IQ_INDEX(*(volatile uint64_t *)
								      (regs + VTD_IQT));
				}
			}
			out->corrected += fixes;

			if (quiesced) {
				uint32_t keep = *(volatile uint32_t *)(regs + VTD_GSTS)
						& VTD_GSTS_KEEP;

				*(volatile uint32_t *)(regs + VTD_GCMD) =
					keep & ~(uint32_t)VTD_GCMD_QIE;
				(void) wait_bit(regs, VTD_GSTS, VTD_GSTS_QIES, 0, 0);
			}
			if (*(volatile uint32_t *)(regs + VTD_GSTS) & VTD_GSTS_QIES)
				out->queues_left++;
			else
				out->queues_off++;
		}

		if (iommu_vtd_records_of(i, &v)) {
			int overflow;

			out->records += iommu_vtd_records_forget(&v, &overflow);
			out->overflows += overflow != 0;
		}

		if (*(volatile uint32_t *)(regs + VTD_FSTS)
		    & (VTD_FSTS_QUEUE | VTD_FSTS_PFO | VTD_FSTS_PPF))
			out->errors_left++;
	}
}
