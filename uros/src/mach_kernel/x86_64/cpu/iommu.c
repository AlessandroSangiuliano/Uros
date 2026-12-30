/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What this machine has to police DMA with (#432, stage 1).
 *
 * The storage and the front door.  The readers that fill this in live beside
 * it, one per vendor; iommu_discover() tries each in turn, in an order that
 * does not matter, because a machine has one or the other and never both.
 */

#include <stdint.h>

#include <boot/multiboot2.h>	/* is a reserved region RAM? #610 */
#include <cpu/acpi.h>
#include <cpu/iommu_backend.h>
#include <cpu/iommu_group.h>	/* what is one device to an engine, #1179 */
#include <boot/bootarg.h>	/* iommu=, #619 */
#include <boot/multiboot2.h>	/* mb2_cmdline() */
#include <cpu/ioapic.h>		/* no pin routed before remapping, #598 */
#include <cpu/lapic.h>		/* the mode the entries are for, #659 */
#include <cpu/pci_cfg.h>		/* which of them are there, #610 */
#include <cpu/pci_tree.h>	/* whose id a request carries, #610 */
#include <cpu/regs.h>		/* cpu_has_cmpxchg16b, #598 */
#include <device/pci.h>
#include <sync/atomic.h>	/* iommu_store_entry16(), #598's C20 */
#include <kern/kalloc.h>	/* an identity grant's page list, #599 */
#include <kern/lock.h>		/* iommu_domain_lock, #599 */
#include <kern/misc_protos.h>	/* printf, for the refusals (#432 stage 3d) */
#include <pmap/layout.h>
#include <pmap/pmap.h>		/* pmap_table_frame (#458) */

/*
 * Caps, and the flag that is what makes them safe.
 *
 * Static because this is read once at boot and never grows, and because a list
 * of engines is not the kind of thing that wants an allocator behind it.  The
 * numbers are generous for the hardware that exists -- a large two-socket
 * machine has one unit per socket plus one for the graphics -- and a machine
 * that exceeds them is REPORTED rather than either truncated or panicked over.
 *
 * 🔑 The choice not to panic is the substantive one.  This stage only looks at
 * the machine, and a kernel that stopped booting because it ran out of room to
 * DESCRIBE something would have turned a reporting feature into a regression.
 * The cost of not panicking is that something downstream must check
 * iommu_truncated(), which is why that function exists and says so.
 */
#define	IOMMU_MAX_RESERVED	16

static enum iommu_vendor	found_vendor;
static int			discovered;
static int			truncated;
static int			walk_exact;
static int			both_tables;

static unsigned			platform_address_bits;
static int			platform_interrupt_remapping;
static int			x2apic_discouraged;
static int			dma_remapping_discouraged;	/* #683 */

static struct iommu_unit	units[IOMMU_MAX_UNITS];
static unsigned			nunits;

static struct iommu_reserved	reserved[IOMMU_MAX_RESERVED];
static unsigned			nreserved;

static struct iommu_scope	scopes[IOMMU_MAX_SCOPES];
static unsigned			nscopes;

/*
 * Which of the two lists the last recorded thing was in, so that a scope knows
 * where to attach.  Nothing outside this file can see it, which is the point:
 * see the comment on iommu_record_scope() in the backend header.
 */
#define	LAST_NOTHING	0
#define	LAST_UNIT	1
#define	LAST_RESERVED	2

static int last_kind;
static unsigned last_index;

/* #1179: the functions of this machine that share an id. */
static struct iommu_groups	groups;

int iommu_record_unit(uint16_t segment, uint64_t base, uint64_t size,
		      int covers_rest)
{
	struct iommu_unit *u;

	if (nunits >= IOMMU_MAX_UNITS) {
		truncated = 1;
		last_kind = LAST_NOTHING;
		return -1;
	}

	u = &units[nunits];
	u->segment = segment;
	u->register_base = base;
	u->register_size = size;
	u->covers_rest = covers_rest;
	u->scope_first = nscopes;
	u->scope_count = 0;

	last_kind = LAST_UNIT;
	last_index = nunits;
	nunits++;
	return (int)last_index;
}

/*
 * #610: a region by its whole pages, outward: a device that reaches part of a
 * page reaches the page, and one that may not reach part of it may not be given
 * the page.
 */
static uint64_t region_first(const struct iommu_reserved *r)
{
	return r->base & ~0xFFFULL;
}

static uint64_t region_last(const struct iommu_reserved *r)
{
	return r->limit | 0xFFFULL;
}

int iommu_record_reserved(uint16_t segment, uint64_t base, uint64_t limit,
			  uint8_t access, int every)
{
	struct iommu_reserved *r;

	if (nreserved >= IOMMU_MAX_RESERVED) {
		truncated = 1;
		last_kind = LAST_NOTHING;
		return -1;
	}

	r = &reserved[nreserved];
	r->segment = segment;
	r->access = access;
	r->every = every != 0;
	r->base = base;
	r->limit = limit;
	r->in_ram = mb2_ram_touches(mb2_info(), region_first(r),
				    region_last(r)) != 0;
	r->scope_first = nscopes;
	r->scope_count = 0;

	last_kind = LAST_RESERVED;
	last_index = nreserved;
	nreserved++;
	return (int)last_index;
}

void iommu_record_scope(const struct iommu_scope *scope)
{
	/*
	 * A scope with nothing to attach to is dropped and counted as
	 * truncation, which is the honest description: the table said
	 * something this description does not hold.  It happens when the unit
	 * that owned it did not fit.
	 */
	if (last_kind == LAST_NOTHING || nscopes >= IOMMU_MAX_SCOPES) {
		truncated = 1;
		return;
	}

	scopes[nscopes] = *scope;
	nscopes++;

	if (last_kind == LAST_UNIT)
		units[last_index].scope_count++;
	else
		reserved[last_index].scope_count++;
}

void iommu_record_hardware(unsigned index, uint32_t version,
			   unsigned address_bits, uint32_t page_levels,
			   int interrupt_remapping, int coherent_walk,
			   uint64_t caps0, uint64_t caps1)
{
	struct iommu_unit *u;

	if (index >= nunits)
		return;

	u = &units[index];
	u->answered = 1;
	u->version = version;
	u->address_bits = address_bits;
	u->page_levels = page_levels;
	u->interrupt_remapping = interrupt_remapping;
	u->coherent_walk = coherent_walk;
	u->vendor_caps[0] = caps0;
	u->vendor_caps[1] = caps1;
}

void iommu_record_interrupt(unsigned index,
			    const struct iommu_interrupt_caps *caps)
{
	if (index >= nunits || caps == 0)
		return;

	units[index].interrupt = *caps;
}

void iommu_record_vendor(enum iommu_vendor vendor)
{
	found_vendor = vendor;
}

void iommu_record_walk(int exact)
{
	walk_exact = exact;
}

void iommu_record_platform(unsigned address_bits, int interrupt_remapping,
			   int x2apic_off)
{
	platform_address_bits = address_bits;
	platform_interrupt_remapping = interrupt_remapping;
	x2apic_discouraged = x2apic_off;
}

void iommu_record_reset(void)
{
	nunits = 0;
	nreserved = 0;
	nscopes = 0;
	last_kind = LAST_NOTHING;
	truncated = 0;
	walk_exact = 0;
	platform_address_bits = 0;
	platform_interrupt_remapping = 0;
	x2apic_discouraged = 0;
	dma_remapping_discouraged = 0;
	found_vendor = IOMMU_NONE;
}

/* #683: the DMAR's DMA_REMAP_OPT_OUT, read by iommu_vtd_read(). */
void iommu_record_remapping_opt_out(int off)
{
	dma_remapping_discouraged = off;
}

/*
 * #599: every grant, revoke and domain change holds iommu_domain_lock.
 *
 * device_domains[], each domain's next_iova and grant list, the page tables
 * and the command queue -- AMD-Vi's ring tail and completion token, VT-d's
 * CCMD/IOTLB registers -- had no serialisation, and grant and revoke come
 * from device_master's RPCs on any processor.  Two grants could take one
 * slot or one IOVA, two commands one ring slot (an invalidation lost, a
 * device keeping a window it was refused), and a release compacted the
 * array under another processor's lookup.
 *
 * A mutex and not a spin lock: mapping can wait for a page-table frame
 * (pmap_table_frame -> VM_PAGE_WAIT), and a completion wait spins for up to
 * ten million turns.  Every caller is a thread; no interrupt handler submits
 * a command.  The fault log is not under it: a device's refusal count lives
 * in the log (#599) and never touches device_domains[].
 */
decl_mutex_data(static, iommu_domain_lock)

static uint32_t machine_dword(uint8_t bus, uint8_t dev, uint8_t func,
			      uint16_t reg, void *arg)
{
	(void)arg;
	return pci_cfg_read(0, bus, dev, func, reg);
}

enum iommu_vendor iommu_discover(void)
{
	/*
	 * Once.  The units' registers are mapped by the readers, and the
	 * device region is a bump allocator that never gives anything back --
	 * so a second walk would not be wrong, it would be a slow leak with a
	 * correct answer, which is the shape of thing that is never noticed.
	 */
	if (discovered)
		return found_vendor;

	discovered = 1;
	mutex_init(&iommu_domain_lock, ETAP_MISC_MASTER);	/* #599 */

	/*
	 * #610: the bridges, before the tables that name devices by the route
	 * through them, and here where one processor runs: what comes later
	 * asks the tree without a lock.  A machine with neither table has no
	 * engine to ask about, and is not made to pay the reads.
	 */
	if (acpi_find_table("DMAR") != 0 || acpi_find_table("IVRS") != 0)
		(void) pci_tree();

	/*
	 * ⚠️ The first reader to claim the machine ends it, on the assumption
	 * that a machine has one vendor's tables or the other's and never
	 * both.  That assumption is sound on conforming firmware and it was
	 * SILENT: a machine describing both would have been read as Intel with
	 * nothing said, because the second reader is never asked.
	 *
	 * So the other table is looked for anyway, and found is a FINDING.
	 * The description does not try to hold two vendors -- that would be a
	 * shape invented for a machine nobody has -- it holds the one it read
	 * and says the other was there.
	 *
	 * 🔑 It costs one walk of the ACPI root table, once, in the branch
	 * where a vendor was found, and nothing at all afterwards: this
	 * function runs once at boot and the guard above is what makes that
	 * true.  An assumption converted into an observation for the price of
	 * twenty signature comparisons at boot.
	 *
	 * 🔴 AND THE TRUE BRANCH HAS NEVER RUN.  The lookup is exercised on
	 * every boot with an engine -- it answers no on the Intel machine and
	 * no on the AMD one, which is the arithmetic working -- but no machine
	 * reachable from here can make it answer yes.  QEMU declines:
	 *
	 *	-device amd-iommu: QEMU does not support multiple vIOMMUs
	 *	for x86 yet.
	 *
	 * ⚠️ So its silence is not evidence that no such machine exists.  It
	 * is a report that has been wired up and never fired, which is a
	 * different thing from a report that has fired and said no -- and
	 * saying which is the whole reason this paragraph is here.
	 */
	if (iommu_vtd_read()) {
		iommu_record_vendor(IOMMU_INTEL);
		both_tables = acpi_find_table("IVRS") != 0;
	} else if (iommu_amd_read()) {
		iommu_record_vendor(IOMMU_AMD);
		both_tables = acpi_find_table("DMAR") != 0;
	} else {
		iommu_record_vendor(IOMMU_NONE);
	}

	/* #1179: once the tables have said what sends as what. */
	if (found_vendor != IOMMU_NONE)
		iommu_groups_build(&groups, machine_dword, 0, pci_tree(),
				   scopes, nscopes);
	return found_vendor;
}

int iommu_both_tables(void)
{
	return both_tables;
}

enum iommu_vendor iommu_vendor(void)
{
	return found_vendor;
}

unsigned iommu_unit_count(void)
{
	return nunits;
}

const struct iommu_unit *iommu_unit(unsigned index)
{
	return index < nunits ? &units[index] : 0;
}

unsigned iommu_unit_drains(unsigned index)
{
	if (found_vendor != IOMMU_INTEL || index >= nunits
	    || !units[index].answered)
		return 0;
	return iommu_vtd_drains(units[index].version,
				units[index].vendor_caps[0]);
}

unsigned iommu_reserved_count(void)
{
	return nreserved;
}

const struct iommu_reserved *iommu_reserved(unsigned index)
{
	return index < nreserved ? &reserved[index] : 0;
}

const struct iommu_scope *iommu_scope(unsigned index)
{
	return index < nscopes ? &scopes[index] : 0;
}

int iommu_truncated(void)
{
	return truncated;
}

int iommu_walk_exact(void)
{
	return walk_exact;
}

/* ------------------------------------------------------------------ */
/*  Stage 2a: the tables, built and read back, hardware untouched       */
/* ------------------------------------------------------------------ */

static struct iommu_tables built;

void iommu_record_tables(uint64_t root, uint64_t root_bytes,
			 uint64_t command, uint64_t event,
			 unsigned devices, unsigned contexts, unsigned frames)
{
	built.root = root;
	built.root_bytes = root_bytes;
	built.command = command;
	built.event = event;
	built.devices = devices;
	built.contexts = contexts;
	built.frames = frames;
	built.verified = 1;
}

static int translating;

/*
 * #684: whether translation was turned on to confine devices.  AMD remaps only
 * with its engine on, so on that vendor a boot that remaps interrupts alone
 * turns the engine on too, every device passing through (enable_amd()), and
 * translating is set -- and iommu_can_isolate(), which asked translating alone,
 * then promised isolation in a boot that had not asked for it: every driver's
 * first DMA allocation confined its device.
 */
static int translation_asked;

/*
 * #619: what the command line takes back (<cpu/iommu.h>).  Read where it is
 * asked, like every word of it (<boot/bootarg.h>).
 */
#define	TAKES_DMA		1u
#define	TAKES_INTERRUPTS	2u
#define	TAKES_UNKNOWN		4u	/* nothing, and it is said */

static unsigned iommu_taken_back(const char *line)
{
	if (boot_word_in(line, "iommu", "off") == 1)
		return TAKES_DMA | TAKES_INTERRUPTS;
	if (boot_word_in(line, "iommu", "interrupts") == 1)
		return TAKES_DMA;
	if (boot_word_in(line, "iommu", "dma") == 1)
		return TAKES_INTERRUPTS;
	return boot_word_in(line, "iommu", "on") == -1 ? TAKES_UNKNOWN : 0;
}

int iommu_dma_wanted(void)
{
	return (iommu_taken_back(mb2_cmdline()) & TAKES_DMA) == 0;
}

int iommu_interrupts_wanted(void)
{
	return (iommu_taken_back(mb2_cmdline()) & TAKES_INTERRUPTS) == 0;
}

int iommu_word_unknown(void)
{
	return (iommu_taken_back(mb2_cmdline()) & TAKES_UNKNOWN) != 0;
}

int iommu_words_check(unsigned *ran, unsigned *wrong)
{
	static const struct {
		const char	*line;
		unsigned	takes;
	} asked[] = {
		{ "",				0 },
		{ "-b ramoops=0x1f000000",	0 },
		{ "iommu=on",			0 },
		{ "iommu=dma",			TAKES_INTERRUPTS },
		{ "iommu=interrupts",		TAKES_DMA },
		{ "iommu=off",			TAKES_DMA | TAKES_INTERRUPTS },
		{ "-H iommu=off -C",		TAKES_DMA | TAKES_INTERRUPTS },
		{ "iommu=dma iommu=off",	TAKES_INTERRUPTS },
		{ "iommu=",			TAKES_UNKNOWN },
		{ "iommu=of",			TAKES_UNKNOWN },
		{ "iommu=offf",			TAKES_UNKNOWN },
		{ "iommu=OFF",			TAKES_UNKNOWN },
		{ "iommu=dma,interrupts",	TAKES_UNKNOWN },
		{ "xiommu=off",			0 },
		{ "iommu",			0 },
	};

	*ran = *wrong = 0;
	for (unsigned i = 0; i < sizeof asked / sizeof asked[0]; i++) {
		(*ran)++;
		if (iommu_taken_back(asked[i].line) != asked[i].takes)
			(*wrong)++;
	}
	return *wrong == 0;
}

void iommu_record_registers(unsigned index, uint64_t va)
{
	if (index < nunits)
		units[index].register_va = va;
}

int iommu_translating(void)
{
	return translating;
}

/*
 * ⚠️ The tables must exist first, and this checks rather than assumes.  An
 * engine pointed at a table that was never built is pointed at whatever the
 * allocator would have returned, which is the one mistake in this whole issue
 * that cannot be reported afterwards -- the machine simply stops.
 */
int iommu_enable_passthrough(void)
{
	if (translating)
		return 1;
	if (!built.verified || built.root == 0)
		return 0;

	if (found_vendor == IOMMU_INTEL)
		translating = iommu_vtd_enable();
	else if (found_vendor == IOMMU_AMD)
		translating = iommu_amd_enable();

	return translating;
}

/*
 * ── #610: the ids that pass through, and those that nobody sends ──────
 *
 * Until its device is claimed an id passes through, and the tables of stage 2a
 * let every id do so: all 256 of a bus with a function on it, and AMD's 65536.
 * A device does not send under its own number alone for ever -- a function with
 * SR-IOV, or with phantom functions, sends under others of its bus once its
 * driver has turned them on -- and those numbers passed through, past the
 * domain the device is in.
 *
 * 🔑 So an id passes where something known sends it, and nowhere else: a
 * function that answers in configuration space, each id that such a function
 * may send as (<cpu/iommu_group.h>), and what the tables name one by one -- an
 * I/O APIC's, an HPET's, a device's that is in ACPI alone, an alias.  ⚠️ A range
 * of the tables is no evidence that each id of it exists, and gives none.
 */
static uint8_t	ids_sent[65536 / 8];

static void id_mark(uint8_t *ids, unsigned id)
{
	ids[id >> 3] |= (uint8_t)(1u << (id & 7));
}

static int id_blocked(uint16_t id)
{
	return found_vendor == IOMMU_INTEL ? iommu_vtd_blocks(id)
					   : iommu_amd_blocks(id);
}

static unsigned ids_fill(uint8_t *ids, pci_tree_read_fn read, void *arg,
			 const struct pci_above *above,
			 const struct iommu_groups *g,
			 const struct iommu_scope *sc, unsigned n)
{
	unsigned marked = 0;

	for (unsigned i = 0; i < 65536 / 8; i++)
		ids[i] = 0;

	for (unsigned bus = 0; bus < PCI_TREE_BUSES; bus++) {
		int here = pci_tree_answers(read, arg, above, (uint8_t)bus);

		for (unsigned fn = 0; fn < 256 && here; fn++)
			if ((read((uint8_t)bus, (uint8_t)(fn >> 3),
				  (uint8_t)(fn & 7), PCI_VENDOR_ID, arg)
			     & 0xFFFFu) != 0xFFFFu)
				id_mark(ids, (bus << 8) | fn);
	}
	for (unsigned i = 0; i < g->n; i++)
		id_mark(ids, g->id[i]);

	for (unsigned i = 0; i < n; i++) {
		const struct iommu_scope *s = &sc[i];

		if (s->segment != 0 || !s->located)
			continue;
		if (s->aliased)
			id_mark(ids, s->alias);
		else if (s->bus == s->last_bus && s->dev == s->last_dev
			 && s->func == s->last_func)
			id_mark(ids, ((unsigned)s->bus << 8)
				     | ((unsigned)s->dev << 3) | s->func);
	}

	for (unsigned id = 0; id < 65536; id++)
		marked += (ids[id >> 3] >> (id & 7)) & 1u;
	return marked;
}

unsigned iommu_ids_passing(unsigned *unknown)
{
	unsigned passing = 0;

	*unknown = 0;
	for (unsigned id = 0; id < 65536; id++) {
		if (id_blocked((uint16_t)id))
			continue;
		passing++;
		if (((ids_sent[id >> 3] >> (id & 7)) & 1u) == 0)
			(*unknown)++;
	}
	return passing;
}

/*
 * #684: the one way isolation is asked for.  #610: every
 * id nobody sends is closed first, with no engine on to have cached its entry;
 * where one could not be, or does not read back, nothing is turned on.
 */
int iommu_enable_translation(void)
{
	translation_asked = 1;
	if (!translating && built.verified && built.root != 0) {
		(void) ids_fill(ids_sent, machine_dword, 0, pci_tree(),
				&groups, scopes, nscopes);
		if (!(found_vendor == IOMMU_INTEL
		      ? iommu_vtd_close_ids(ids_sent)
		      : iommu_amd_close_ids(ids_sent)))
			return 0;
	}
	return iommu_enable_passthrough();
}

int iommu_build_passthrough(void)
{
	/*
	 * Once, and only where there is something to build for.  A machine
	 * with no engine gets no tables -- two megabytes for hardware that
	 * does not exist would be a cost paid by every machine to describe
	 * what none of them has.
	 */
	if (built.verified)
		return 1;
	if (found_vendor == IOMMU_NONE)
		return 0;

	if (found_vendor == IOMMU_INTEL)
		return iommu_vtd_build();

	return iommu_amd_build();
}

const struct iommu_tables *iommu_tables(void)
{
	return &built;
}

/* ------------------------------------------------------------------ */
/*  #598: the interrupt tables, built and read back, hardware untouched */
/* ------------------------------------------------------------------ */

static struct iommu_interrupt_tables	interrupt_tables;
static int				interrupt_tables_tried;
static int				interrupt_tables_built;

void iommu_record_interrupt_tables(const struct iommu_interrupt_tables *t)
{
	interrupt_tables = *t;
}

/*
 * #659: whether every engine can carry an x2APIC id, so that one table -- or
 * one format -- serves them all.  No engine is no.
 */
static int every_engine_x2apic(void)
{
	if (nunits == 0)
		return 0;
	for (unsigned i = 0; i < nunits; i++)
		if (!units[i].answered || !units[i].interrupt_remapping
		    || units[i].interrupt.x2apic != 1)
			return 0;
	return 1;
}

/*
 * #659: and a 16-byte store, which an entry for 32-bit ids takes on AMD as on
 * Intel (iommu_store_entry16()), and on Intel a DMAR that says the platform
 * can remap.  What could be; what was is iommu_remaps_x2apic().
 */
int iommu_can_remap_x2apic(void)
{
	return every_engine_x2apic() && cpu_has_cmpxchg16b()
	       && (found_vendor != IOMMU_INTEL
		   || platform_interrupt_remapping == 1);
}

int iommu_build_interrupt_tables(void)
{
	if (!interrupt_tables_tried) {
		int x2apic = lapic_x2apic_planned() && iommu_can_remap_x2apic();

		interrupt_tables_tried = 1;
		if (found_vendor == IOMMU_INTEL)
			interrupt_tables_built = iommu_vtd_irt_build(x2apic);
		else if (found_vendor == IOMMU_AMD)
			interrupt_tables_built = iommu_amd_irt_build(x2apic);
	}

	return interrupt_tables_built;
}

const struct iommu_interrupt_tables *iommu_interrupt_tables(void)
{
	return &interrupt_tables;
}

int iommu_remaps_x2apic(void)
{
	return interrupt_tables_built && interrupt_tables.x2apic;
}

int iommu_names_apic_id(uint32_t apic_id)
{
	return apic_id <= LAPIC_XAPIC_ID_MAX
	       || (iommu_interrupts_remapped() && iommu_remaps_x2apic());
}

/* ------------------------------------------------------------------ */
/*  #598: what a source writes, through remapping or around it          */
/* ------------------------------------------------------------------ */

int iommu_interrupts_remapped(void)
{
	if (found_vendor == IOMMU_INTEL)
		return iommu_vtd_remapping();
	if (found_vendor == IOMMU_AMD)
		return iommu_amd_remapping();
	return 0;
}

/*
 * The requester id of a source the tables name by an enumeration id rather
 * than by its place on a bus: an I/O APIC by its MADT id, the HPET by its
 * sequence number (#598).  Both readers file them the same way -- the DMAR's
 * device scope of type 3 or 4, the IVRS's special entry of variety 1 or 2 --
 * so one walk answers for both kinds and both vendors.
 */
static int named_source(uint8_t kind, uint8_t id, uint16_t *source)
{
	for (unsigned i = 0; i < nunits; i++)
		for (unsigned s = 0; s < units[i].scope_count; s++) {
			const struct iommu_scope *sc =
				&scopes[units[i].scope_first + s];

			if (sc->kind != kind || sc->enumeration_id != id)
				continue;
			if (!sc->located)
				return 0;
			*source = (uint16_t)((sc->bus << 8) | (sc->dev << 3)
					     | sc->func);
			return 1;
		}

	return 0;
}

int iommu_ioapic_source(uint8_t id, uint16_t *source)
{
	return named_source(IOMMU_SCOPE_IOAPIC, id, source);
}

int iommu_hpet_source(uint8_t number, uint16_t *source)
{
	return named_source(IOMMU_SCOPE_HPET, number, source);
}

/*
 * The pin's controller is the first and only one this kernel drives
 * (<cpu/ioapic.h>), so its MADT id is the one a table must name.
 */
int iommu_remap_pin(unsigned pin, uint8_t vector, uint32_t apic_id,
		    int level, int active_low, uint32_t *lo, uint32_t *hi)
{
	const struct acpi_ioapic *a = acpi_ioapic(0);
	uint16_t source;

	if (!iommu_interrupts_remapped() || a == 0
	    || !iommu_ioapic_source(a->id, &source))
		return 0;

	/*
	 * On AMD the words stay as they are -- the vector is the index into
	 * the I/O APIC's own table -- and only the entry is written.
	 */
	if (found_vendor == IOMMU_AMD)
		return iommu_amd_remap_entry(source, vector, apic_id);

	return iommu_vtd_remap_pin(pin, source, vector, apic_id, level,
				   active_low, lo, hi);
}

static unsigned policed(const uint16_t *bdf, const uint16_t **ids);
						/* below, by iommu_unit_for() */

/*
 * #1179: whose messages an Intel entry of `bdf''s is to take, which name their
 * sender as the bridges above it have them do (VT-d Rev 5.20 §5.1.1): its own,
 * a conventional bridge's, or, with *buses, anybody's from behind a PCI Express
 * to PCI one, whose first and last bus the answer is then.
 */
static uint16_t message_source(const struct pci_above *above, uint16_t bdf,
			       int *buses)
{
	uint16_t as;

	*buses = pci_tree_shares_id(above, bdf, &as) == PCI_ABOVE_PCIE_TO_PCI;
	return *buses ? (uint16_t)((as & 0xFF00u) | above[as >> 8].last) : as;
}

/*
 * #619: whether this function's messages meet no engine: none covers it, and it
 * is told to send them in the old format, which the local APICs take as they do
 * on a machine without one.  A function that an engine covers under an id that
 * is not known is not one of them.
 */
static int messages_unseen(uint16_t bdf)
{
	return iommu_unit_for(0, (uint8_t)(bdf >> 8), (uint8_t)((bdf >> 3) & 0x1F),
			      (uint8_t)(bdf & 7)) < 0;
}

int iommu_remap_msi(unsigned slot, uint16_t bdf, uint8_t vector,
		    uint32_t apic_id, uint64_t *address, uint32_t *data)
{
	const uint16_t *ids;
	uint16_t source;
	int buses;

	if (!iommu_interrupts_remapped())
		return 0;

	/*
	 * #610: and only for a function that an engine polices.  An uncovered
	 * one was given an entry and a remappable-format message that no engine
	 * decodes, and one that sends as another an entry for an id its message
	 * does not carry; refused, its caller refuses the message.
	 *
	 * #619: but the uncovered one's driver, where its capability trusts it
	 * with the device, has its messages in the old format, which names a
	 * processor by eight bits.
	 */
	if (policed(&bdf, &ids) == 0)
		return messages_unseen(bdf) && apic_id <= 0xFFu;

	if (found_vendor == IOMMU_AMD)
		return iommu_amd_remap_entry(bdf, vector, apic_id);

	source = message_source(pci_tree(), bdf, &buses);
	return iommu_vtd_remap_msi(slot, source, buses, vector, apic_id,
				   address, data);
}

int iommu_remap_hpet(uint8_t number, unsigned comparator, uint8_t vector,
		     uint32_t apic_id, uint32_t *address, uint32_t *data)
{
	uint16_t source;

	if (!iommu_interrupts_remapped() || !iommu_hpet_source(number, &source))
		return 0;

	/* AMD: the HPET's own table, entry `vector'; the words stay as they are. */
	if (found_vendor == IOMMU_AMD)
		return iommu_amd_remap_entry(source, vector, apic_id);

	return iommu_vtd_remap_hpet(comparator, source, vector, apic_id,
				    address, data);
}

/*
 * #684: whether a slot's entry is live, read from the table itself -- the other
 * half of what iommu_forget_msi() answers, so that the two can be compared.
 */
int iommu_msi_entry_live(unsigned slot, uint16_t bdf, uint8_t vector)
{
	if (!iommu_interrupts_remapped() || messages_unseen(bdf))
		return 0;
	if (found_vendor == IOMMU_AMD)
		return iommu_amd_entry_live(bdf, vector);
	return iommu_vtd_msi_live(slot);
}

int iommu_forget_msi(unsigned slot, uint16_t bdf, uint8_t vector)
{
	if (!iommu_interrupts_remapped() || messages_unseen(bdf))
		return 1;

	if (found_vendor == IOMMU_AMD)
		return iommu_amd_forget_entry(bdf, vector);
	return iommu_vtd_forget_msi(slot);
}

/*
 * #659: on bare metal a local APIC the firmware left in x2APIC mode is
 * remapped only through entries for 32-bit ids
 * (lapic_remapping_needs_x2apic_entries()): the reason, when the tables were
 * built for eight-bit ones -- an engine without EIM, an AMD one with XTSup and
 * no GASup -- and zero otherwise.  Asked before an AMD engine's device table
 * is prepared, too, so that a refusal leaves nothing pointing at the tables.
 */
static const char *x2apic_entries_missing(void)
{
	if (lapic_remapping_needs_x2apic_entries() && interrupt_tables_built
	    && !iommu_remaps_x2apic())
		return "the local apic is in x2APIC mode, which on bare metal"
		       " remapping must carry 32-bit ids for, and an engine"
		       " cannot (SDM 13.12.7, #659)";
	return 0;
}

static const char *pins_not_ready(void);

/*
 * #677: every refusal enable_amd() can make before the engine is involved is
 * asked here first, the pins among them, so that a refusal leaves no entry
 * pointing at the tables; the ones that can only come after the prepare --
 * the engine not turning on -- undo it, iommu_amd_ir_unprepare().
 */
int iommu_prepare_interrupt_remapping(void)
{
	const struct acpi_ioapic *a = acpi_ioapic(0);
	uint16_t source;

	if (found_vendor != IOMMU_AMD)
		return 1;
	if (!interrupt_tables_built
	    || (a != 0 && !iommu_ioapic_source(a->id, &source))
	    || x2apic_entries_missing() != 0
	    || pins_not_ready() != 0)
		return 0;

	return iommu_amd_ir_prepare();
}

/*
 * Why the I/O APIC's pins could not go through remapping, or 0.
 *
 * A pin routed before remapping is on holds its words in the old format, and
 * nothing rewrites them: an Intel engine with CFI clear refuses them, and the
 * I/O APIC's AMD table has no entry for them.  A controller not yet
 * initialised still carries whatever routing the firmware left in it.  The
 * boot masks the controller before remapping and routes every pin after it, and
 * this is what makes both facts rather than an order of calls.
 */
static const char *pins_not_ready(void)
{
	uint32_t first;

	if (acpi_ioapic(0) == 0)
		return 0;
	if (!ioapic_present())
		return "the i/o apic was never initialised, so the firmware's"
		       " routing is still in it";
	first = ioapic_first_gsi();
	for (unsigned p = 0; p < ioapic_pin_count(); p++)
		if (!ioapic_pin_untouched(first + p))
			return "a pin was routed before remapping, in the old format";
	return 0;
}

/*
 * AMD: the IVRS must name the I/O APIC -- QEMU names it only where it can
 * remap (hw/i386/acpi-build.c), so this is also how a board that cannot is
 * told from one that can -- and the entries must have been prepared before
 * the engine was turned on.  The engine is turned on here when translation did
 * not: this vendor remaps only with it on, so asking for remapping is asking
 * for the engine, with every device passing through.
 */
static unsigned enable_amd(const char **why, int *asked)
{
	const struct acpi_ioapic *a = acpi_ioapic(0);
	const char *pins;
	unsigned on;
	uint16_t source;

	for (unsigned i = 0; i < nunits; i++)
		if (!units[i].answered || !units[i].interrupt_remapping) {
			*why = "an engine did not answer";
			return 0;
		}
	if (nunits == 0) {
		*why = "no engine";
		return 0;
	}
	if (a != 0 && !iommu_ioapic_source(a->id, &source)) {
		*why = "the ivrs names no i/o apic, whose pins would be refused";
		return 0;
	}
	if (x2apic_entries_missing() != 0) {
		*why = x2apic_entries_missing();
		return 0;
	}

	/*
	 * #677: from here every refusal undoes what the boot's prepare wrote
	 * before translation: the entries' interrupt halves, which a refusal
	 * left pointing at tables with no entry in them, so that every pin and
	 * slot then routed in the old format was refused by the engine, and
	 * under QEMU even with the engine off.
	 */
	*asked = 1;
	if ((pins = pins_not_ready()) != 0) {
		*why = pins;
		(void) iommu_amd_ir_unprepare();
		return 0;
	}
	if (!interrupt_tables_built) {
		*why = "the interrupt tables were not built";
		(void) iommu_amd_ir_unprepare();
		return 0;
	}
	if (!iommu_amd_remapping() && !iommu_prepare_interrupt_remapping()) {
		*why = "the device table entries could not be prepared";
		(void) iommu_amd_ir_unprepare();
		return 0;
	}
	if (!translating && !iommu_enable_passthrough()) {
		*why = "the engine did not turn on";
		(void) iommu_amd_ir_unprepare();
		return 0;
	}

	on = iommu_amd_ir_enable();
	if (on == 0) {
		*why = "the engine is not on";
		(void) iommu_amd_ir_unprepare();
	}
	return on;
}

unsigned iommu_enable_interrupt_remapping(const char **why, int *asked)
{
	const struct acpi_ioapic *a = acpi_ioapic(0);
	const char *pins;
	unsigned remapping = 0, on;
	uint16_t source;

	*asked = 0;
	if (found_vendor == IOMMU_AMD)
		return enable_amd(why, asked);
	if (found_vendor != IOMMU_INTEL) {
		*why = "no engine";
		return 0;
	}

	for (unsigned i = 0; i < nunits; i++)
		if (units[i].answered && units[i].interrupt_remapping)
			remapping++;

	if (remapping == 0) {
		*why = "no engine remaps interrupts";
		return 0;
	}
	if (remapping != nunits) {
		*why = "some engines cannot remap, and one table serves them all";
		return 0;
	}
	if (platform_interrupt_remapping != 1) {
		*why = "the dmar says the platform cannot";
		return 0;
	}
	for (unsigned i = 0; i < nunits; i++) {
		/*
		 * #659: what was built, not why -- the local APIC not planned
		 * for x2APIC ids, another engine without EIM, no 16-byte
		 * compare-and-exchange.  A table that was not built at all is
		 * said below, as itself.
		 */
		if (units[i].interrupt.x2apic_required && interrupt_tables_built
		    && !iommu_remaps_x2apic()) {
			*why = "an engine remaps only in x2apic mode, and the"
			       " entries were built for 8-bit apic ids";
			return 0;
		}
		if (!units[i].interrupt.can_forget) {
			*why = "an engine has no invalidation queue, so no entry"
			       " could ever change";
			return 0;
		}
	}
	if (!cpu_has_cmpxchg16b()) {
		*why = "the processor has no 16-byte compare-and-exchange";
		return 0;
	}
	if (a != 0 && !iommu_ioapic_source(a->id, &source)) {
		*why = "no table names the i/o apic, whose pins would be refused";
		return 0;
	}
	if (x2apic_entries_missing() != 0) {
		*why = x2apic_entries_missing();
		return 0;
	}

	*asked = 1;
	if ((pins = pins_not_ready()) != 0) {
		*why = pins;
		return 0;
	}
	if (!interrupt_tables_built) {
		*why = "the interrupt table was not built";
		return 0;
	}

	on = iommu_vtd_ir_enable();
	if (on == 0)
		*why = "an engine did not confirm it";
	return on;
}

/*
 * #684: an Intel engine's CFIS as read once its remapping was on -- 1 set, a
 * message in the old format passing; 0 clear -- and -1 where there is no such
 * bit, AMD's.
 */
int iommu_unit_cfis(unsigned unit)
{
	if (found_vendor != IOMMU_INTEL)
		return -1;
	return iommu_vtd_unit_cfis(unit);
}

int iommu_unit_remaps(unsigned unit)
{
	if (found_vendor == IOMMU_AMD)
		return unit < nunits && iommu_amd_remapping();
	return found_vendor == IOMMU_INTEL && iommu_vtd_unit_remapping(unit);
}

/* #677: and AMD's, as #659 did Intel's. */
unsigned iommu_remapping_found_on(void)
{
	if (found_vendor == IOMMU_AMD)
		return iommu_amd_ir_found_on();
	return found_vendor == IOMMU_INTEL ? iommu_vtd_ir_found_on() : 0;
}

void iommu_turn_off_inherited_remapping(void)
{
	if (found_vendor == IOMMU_INTEL)
		iommu_vtd_ir_off_inherited();
	else if (found_vendor == IOMMU_AMD)
		iommu_amd_ir_off_inherited();
}

unsigned iommu_engines_remapping(void)
{
	if (found_vendor == IOMMU_AMD)
		return iommu_amd_ir_running();
	return found_vendor == IOMMU_INTEL ? iommu_vtd_ir_running() : 0;
}

/*
 * #683: and Intel's translation, as #659 did its remapping.  AMD's: an engine
 * on is its remapping's as well, a refused enable turns every engine it reached
 * off again (amd_engines_off()), and one a firmware left on is #677's.
 */
unsigned iommu_translation_found_on(void)
{
	return found_vendor == IOMMU_INTEL ? iommu_vtd_te_found_on() : 0;
}

void iommu_turn_off_inherited_translation(void)
{
	if (found_vendor == IOMMU_INTEL)
		iommu_vtd_te_off_inherited();
}

unsigned iommu_engines_translating(void)
{
	return found_vendor == IOMMU_INTEL ? iommu_vtd_te_running() : 0;
}

void iommu_take_over(struct iommu_takeover *out)
{
	if (found_vendor == IOMMU_INTEL)
		iommu_vtd_take_over(out);
	else
		*out = (struct iommu_takeover){ 0 };
}

unsigned iommu_platform_address_bits(void)
{
	return platform_address_bits;
}

int iommu_platform_interrupt_remapping(void)
{
	return platform_interrupt_remapping;
}

int iommu_x2apic_discouraged(void)
{
	return x2apic_discouraged;
}

int iommu_dma_remapping_discouraged(void)
{
	return dma_remapping_discouraged;
}

/*
 * #683: why translation is declined, or 0.  The DMAR's DMA_REMAP_OPT_OUT asks
 * for it; and an Intel engine of a PCI segment other than 0 would translate its
 * devices by tables that do not describe them -- iommu_vtd_build() builds one
 * root table from segment 0's configuration space and every engine is given
 * it.  A second segment is refused here and said, rather than honoured.  So
 * are engines whose largest address widths differ: that one root table carries
 * one pass-through width, and each engine's must be its largest (Rev 5.20
 * §9.3, iommu_vtd_widths_differ()).  Engines whose registers did not answer
 * have no widths to compare.
 */
const char *iommu_translation_declined(void)
{
	if (iommu_dma_remapping_discouraged())
		return "the firmware asking for no dma remapping";
	if (found_vendor == IOMMU_INTEL) {
		uint32_t widths[IOMMU_MAX_UNITS];
		unsigned n = 0;

		for (unsigned i = 0; i < nunits; i++)
			if (units[i].segment != 0)
				return "an engine of a pci segment other than 0,"
				       " which this kernel's one root table does"
				       " not describe";
		for (unsigned i = 0; i < nunits && n < IOMMU_MAX_UNITS; i++)
			if (units[i].answered)
				widths[n++] = units[i].page_levels;
		if (iommu_vtd_widths_differ(widths, n))
			return "engines whose largest address widths differ,"
			       " which this kernel's one root table cannot give"
			       " each its own pass-through width";
	}
	return 0;
}

/*
 * The minimum over the units, and not the first one's.
 *
 * ⚠️ A unit whose registers did not answer is not skipped -- it makes the
 * answer no.  The question being asked is "may an address this wide be handed
 * to any device on this machine", and an engine we could not read is an engine
 * we cannot promise anything about.  Skipping it would turn a unit we failed
 * to reach into a unit that agrees with us.
 */
/*
 * ── The decode, against answers that were established elsewhere ───────
 *
 * 🔑 A DECODE THAT ONLY RUNS ON THE MACHINE IT WAS WRITTEN FOR IS A DECODE
 * NOBODY CAN CONTRADICT.  These are capability words captured from real
 * hardware and from QEMU, with the answers they must give -- so the arithmetic
 * is checked on every boot, on every board, including the boards that have no
 * remapping hardware at all and could otherwise say nothing about it.
 *
 * The first case is the one that makes this more than a self-consistency test.
 * It is the extended feature register of a physical AMD IOMMU, read out of
 * /sys/class/iommu/ivhd0/amd-iommu/features on the machine this was developed
 * on -- and the operating system that read it published its own decode beside
 * it, naming PPR X2APIC NX GT IA GA PC.  Two implementations, one register,
 * and the bits those names land on are the bits this file uses.
 *
 * ⚠️ Field positions come from the SPECIFICATION, not from that agreement --
 * 48882-PUB Rev 3.11.  The agreement is what caught the revision being wrong:
 * Rev 2.62 calls bit 2 Reserved where this hardware has XTSup set.
 *
 * ⚠️ The synthetic cases are marked as such.  Both real AMD parts report the
 * same HATS, so the encoding's other three values have nothing behind them but
 * the document, and a table that hid that behind two real-looking rows would
 * be claiming evidence it does not have.
 */
static int entries_agree(void);		/* defined below, beside the scopes */

struct decode_case {
	const char	*what;
	int		 amd;
	uint64_t	 a;		/* EFR, or Intel's CAP  */
	uint64_t	 b;		/* Control, or ECAP     */
	unsigned	 bits;
	uint32_t	 levels;
	int		 ir;
	int		 coherent;

	/*
	 * And what the interrupt decode must say of the same words (#598), in
	 * the struct's order: can forget, x2apic, required, x2apic required.
	 */
	struct iommu_interrupt_caps interrupt;

	int		 hat_disabled;	/* #684: AMD's IVHD said HATDis */
};

/* Levels 1..N, which is what AMD's HATS means: a ceiling, not a set. */
#define	UPTO(n)		((uint32_t)(((1u << ((n) + 1)) - 1) & ~1u))

static const struct decode_case decode_cases[] = {
	/*
	 * A physical AMD IOMMU: Zen, ivhd0, EFR 0x206d73ef22254ade.
	 * HATS is 10b, so six levels and a 64-bit device address space.
	 * ⚠️ The control word is the architectural reset value and was not
	 * read from that machine -- only the feature register was.
	 */
	{ "amd, real silicon", 1, 0x206d73ef22254adeULL, 1ULL << 10,
	  64, UPTO(6), 1, 1, { 1, 1, 0, 0 } },

	/* QEMU's amd-iommu, which our own boot reads as 0x29d3. */
	{ "amd, qemu", 1, 0x29d3ULL, 1ULL << 10, 64, UPTO(6), 1, 1,
	  { 1, 0, 0, 0 } },

	/*
	 * #659: x2APIC ids take XTSup and GASup both.  QEMU's xtsup=on adds bit
	 * 2 to the word above, whose GASup, bit 7, is already set; the second
	 * word clears GASup again, and with it the 128-bit entry.
	 */
	{ "amd, qemu with xtsup=on", 1, 0x29d7ULL, 1ULL << 10, 64, UPTO(6),
	  1, 1, { 1, 1, 0, 0 } },
	{ "amd, xtsup without gasup (synthetic)", 1, 0x2957ULL, 1ULL << 10,
	  64, UPTO(6), 1, 1, { 1, 0, 0, 0 } },

	/* Synthetic: the three HATS encodings no part we can reach reports. */
	{ "amd, hats=4 levels (synthetic)", 1, 0x0ULL, 1ULL << 10,
	  48, UPTO(4), 1, 1, { 1, 0, 0, 0 } },
	{ "amd, hats=5 levels (synthetic)", 1, 1ULL << 10, 1ULL << 10,
	  57, UPTO(5), 1, 1, { 1, 0, 0, 0 } },
	/*
	 * Reserved, and the answer must be a refusal.  A decode that clamped
	 * this to the smallest plausible width would be inventing the
	 * safest-looking number for an engine it does not understand.
	 */
	{ "amd, hats reserved (synthetic)", 1, 3ULL << 10, 1ULL << 10,
	  0, 0, 0, 0, { 1, 0, 0, 0 } },
	/*
	 * #684: and the same word with HATDis in the IVHD, which QEMU's
	 * dma-translation=off makes (hw/i386/amd_iommu.c): HATS is not
	 * meaningful, the engine translates nothing and remaps interrupts.
	 */
	{ "amd, hats 11b with hatdis, qemu's dma-translation=off", 1,
	  3ULL << 10, 1ULL << 10, 0, 0, 1, 1, { 1, 0, 0, 0 }, 1 },

	/*
	 * QEMU's intel-iommu on q35, as our own boot reads it.  SAGAW 0x06 is
	 * levels three and four -- a SET and not a ceiling, which is the
	 * difference the description's bitmask exists to hold.
	 */
	{ "intel, qemu q35", 0, 0x80d2008c222f0606ULL, 0x0000000000f00f4aULL,
	  48, (1u << 3) | (1u << 4), 1, 0, { 1, 0, 0, 0 } },

	/*
	 * 🔴 THE CASE THAT CAUGHT A DEFECT, and the reason synthetic cases
	 * earn their place.  SAGAW with every bit set: only bits 1, 2 and 3
	 * mean anything, so the answer is three-, four- and five-level and
	 * nothing else.  The decode used to run over all five bits and would
	 * have claimed a two-level and a six-level table here -- while
	 * agreeing perfectly with the only real value we can produce, whose
	 * reserved bits are clear.
	 *
	 * ⚠️ Its ECAP also reports remapping without the queue, which §11.4.3
	 * rules out -- and the interrupt decode must report exactly that
	 * rather than repair it (#598).
	 */
	{ "intel, sagaw all bits set (synthetic)", 0,
	  (0x1FULL << 8) | (47ULL << 16), 0x9ULL,
	  48, (1u << 3) | (1u << 4) | (1u << 5), 1, 1, { 0, 0, 0, 0 } },

	/* And 57-bit, five levels, which nothing we can run reports. */
	{ "intel, 5-level 57-bit (synthetic)", 0,
	  (0x8ULL << 8) | (56ULL << 16), 0x8ULL,
	  57, 1u << 5, 1, 0, { 0, 0, 0, 0 } },

	/*
	 * 🔴 The two recent bits, each set where the other is clear (#598).
	 * IRREQ and EIMER are neighbours, 62 and 61, and a decode that read
	 * one from the other's place would agree with every engine we can
	 * run -- all of them report both clear.  The second case also has EIM
	 * set and EIMER clear, which is what tells those two apart.
	 */
	{ "intel, x2apic only (synthetic)", 0,
	  0x80d2008c222f0606ULL,
	  (1ULL << 61) | (1ULL << 4) | (1ULL << 3) | (1ULL << 1),
	  48, (1u << 3) | (1u << 4), 1, 0, { 1, 1, 0, 1 } },
	{ "intel, remapping required (synthetic)", 0,
	  0x80d2008c222f0606ULL,
	  (1ULL << 62) | (1ULL << 4) | (1ULL << 3) | (1ULL << 1),
	  48, (1u << 3) | (1u << 4), 1, 0, { 1, 1, 1, 0 } },

	/* Coherency is a bit, and a test that never sees it clear is not one. */
	{ "amd, coherent turned off (synthetic)", 1, 0x29d3ULL, 0,
	  64, UPTO(6), 1, 0, { 1, 0, 0, 0 } },
};

/*
 * Count one more wrong, and name the first (#611): three ablations of #611
 * fall on this check's line, and a count alone would tell them apart only
 * until the next case is added.
 */
#define	DECODE_BAD(name)							\
	do {								\
		bad++;							\
		if (which && *which == 0)				\
			*which = (name);				\
	} while (0)

int iommu_decode_check(unsigned *ran, unsigned *wrong, const char **which)
{
	unsigned n = 0, bad = 0;

	if (which)
		*which = 0;

	for (unsigned i = 0;
	     i < sizeof(decode_cases) / sizeof(decode_cases[0]); i++) {
		const struct decode_case *c = &decode_cases[i];
		unsigned bits = 0;
		uint32_t levels = 0;
		int ir = 0, coherent = 0;
		struct iommu_interrupt_caps in;

		/*
		 * ⚠️ Not an answer, so that a decode which leaves a field
		 * untouched fails here instead of agreeing with a zero.
		 */
		in.can_forget = in.x2apic = -1;
		in.required = in.x2apic_required = -1;

		if (c->amd) {
			iommu_amd_decode(c->a, c->b, c->hat_disabled, &bits,
					 &levels, &ir, &coherent);
			iommu_amd_interrupt_decode(c->a, &in);
		} else {
			iommu_vtd_decode(c->a, c->b, &bits, &levels,
					 &ir, &coherent);
			iommu_vtd_interrupt_decode(c->b, &in);
		}

		n++;
		if (bits != c->bits || levels != c->levels
		    || ir != c->ir || coherent != c->coherent
		    || in.can_forget != c->interrupt.can_forget
		    || in.x2apic != c->interrupt.x2apic
		    || in.required != c->interrupt.required
		    || in.x2apic_required != c->interrupt.x2apic_required)
			DECODE_BAD(c->what);
	}

	/*
	 * The entry encoders travel with the decoders: both are the kernel's
	 * reading of the same documents, and a boot that checks one and not
	 * the other has verified the half that only reports.
	 */
	n++;
	if (!entries_agree())
		DECODE_BAD("the two vendors' empty entries");

	/*
	 * #611: each unit's command ring is a frame of its own, the unit-th
	 * from the base, and no two units share one -- the ring every unit
	 * was pointed at before is the answer this refuses.
	 */
	for (unsigned u = 0; u < IOMMU_MAX_UNITS; u++) {
		uint64_t ring = iommu_amd_command_ring(0x200000ULL, u);

		n++;
		if (ring != 0x200000ULL + (uint64_t)u * 4096u
		    || (u > 0 && ring == iommu_amd_command_ring(0x200000ULL,
								 u - 1)))
			DECODE_BAD("the command rings, one a unit (#611)");
	}

	/*
	 * #611: the Control word an AMD engine is enabled with, every bit
	 * decided.  Bits by Rev 3.11 MMIO Offset 0018h: HtTunEn 1, EventLogEn
	 * 2, PassPW 8, ResPassPW 9, Coherent 10, Isoc 11, CmdBufEn 12, GAEn
	 * 17, SmiFEn 22, SlfWBdis 23, SmiFLogEn 24, BlkStopMrkEn 41, XTEn 50;
	 * the IVHD's flags 0-3 and 5 recommend HtTunEn, PassPW, ResPassPW,
	 * Isoc and Coherent (Tables 92, 98, 101).
	 */
	{
		static const struct {
			uint64_t found;
			uint8_t  flags;
			int	 x2apic;
			uint64_t want;
		} w[] = {
			/* Every bit left set: only the four kept remain. */
			{ ~0ULL, 0, 0,
			  (1ULL << 22) | (1ULL << 23) | (1ULL << 24)
			  | (1ULL << 41) | (1ULL << 12) | (1ULL << 2) },
			/* Nothing left, every recommendation, x2APIC. */
			{ 0, 0x2F, 1,
			  (1ULL << 1) | (1ULL << 8) | (1ULL << 9) | (1ULL << 11)
			  | (1ULL << 10) | (1ULL << 12) | (1ULL << 2)
			  | (1ULL << 17) | (1ULL << 50) },
			/*
			 * pavillion's firmware hands over 0x0000220000000400,
			 * and its type-40h IVHD's flags are 0xB0 -- IotlbSup,
			 * Coherent and PPRSup, read off its IVRS (copied
			 * 15/12/2026): BlkStopMrkEn kept, EPHEn (45) dropped,
			 * and Coherent set because the flags recommend it.
			 */
			{ 0x0000220000000400ULL, 0xB0, 0,
			  (1ULL << 41) | (1ULL << 10) | (1ULL << 12)
			  | (1ULL << 2) },
			/*
			 * QEMU's IVHD flags: HtTunEn, IotlbSup, PrefSup and
			 * PPRSup -- bits 0, 4, 6, 7 -- and an engine at reset.
			 */
			{ 0, 0xD1, 0,
			  (1ULL << 1) | (1ULL << 12) | (1ULL << 2) },
		};

		for (unsigned i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
			n++;
			if (iommu_amd_control_word(w[i].found, w[i].flags,
						   w[i].x2apic) != w[i].want)
				DECODE_BAD("the AMD control word (#611)");
		}
	}

	/*
	 * #611: what a detach of 00:03.0 from domain 7 sends: its entry, then
	 * the domain's pages, all of them (S, the address all ones, and the
	 * directories with them) -- Rev 3.11 Figures 45 and 46, §2.4.2.  #1179:
	 * and of a device of three ids, with room for two commands at a time:
	 * each entry once, the pages last, and then nothing.
	 */
	{
		static const uint16_t one[1] = { 0x0018 };
		static const uint16_t three[3] = { 0x0600, 0x0608, 0x0710 };
		uint64_t c[2][2];
		unsigned at = 0;
		unsigned k = iommu_amd_forget_commands(one, 1, 7, &at, c, 2);

		n++;
		if (k != 2 || c[0][0] != ((2ULL << 60) | 0x0018) || c[0][1] != 0
		    || c[1][0] != ((3ULL << 60) | (7ULL << 32))
		    || c[1][1] != (0x7FFFFFFFFFFFF000ULL | 3ULL))
			DECODE_BAD("a detach's commands (#611)");

		n++;
		at = 0;
		k = iommu_amd_forget_commands(three, 3, 9, &at, c, 2);
		if (k != 2 || c[0][0] != ((2ULL << 60) | 0x0600)
		    || c[1][0] != ((2ULL << 60) | 0x0608))
			DECODE_BAD("a group's detach, its first commands (#1179)");
		k = iommu_amd_forget_commands(three, 3, 9, &at, c, 2);
		if (k != 2 || c[0][0] != ((2ULL << 60) | 0x0710)
		    || c[1][0] != ((3ULL << 60) | (9ULL << 32))
		    || iommu_amd_forget_commands(three, 3, 9, &at, c, 2) != 0)
			DECODE_BAD("a group's detach, its last commands (#1179)");
	}

	/*
	 * #659: the DMAR's x2APIC opt-out, which counts only beside
	 * INTR_REMAP (Rev 5.20 §8.1): bit 1 alone is a flag nobody may read,
	 * and the bits above are other flags.
	 */
	{
		static const struct { uint8_t flags; int out; } f[] = {
			{ 0x0, 0 }, { 0x1, 0 }, { 0x2, 0 }, { 0x3, 1 },
			{ 0x6, 0 }, { 0x7, 1 },
		};

		for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
			n++;
			if (iommu_vtd_dmar_opts_out(f[i].flags) != f[i].out)
				DECODE_BAD("the DMAR's x2APIC opt-out");
		}
	}

	/*
	 * #683: and its DMA_REMAP_OPT_OUT, bit 3 alone (Rev 5.20 §8.1): the
	 * three below it are other flags, and bits 7:4 are reserved.
	 */
	{
		static const struct { uint8_t flags; int out; } f[] = {
			{ 0x0, 0 }, { 0x7, 0 }, { 0x8, 1 }, { 0xF, 1 },
			{ 0x10, 0 }, { 0xF7, 0 },
		};

		for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
			n++;
			if (iommu_vtd_dmar_remap_opt_out(f[i].flags) != f[i].out)
				DECODE_BAD("the DMAR's DMA remapping opt-out");
		}
	}

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;

	return bad == 0;
}

#undef	DECODE_BAD

/*
 * ── #681: IVHD device entries, walked out of literal blocks ───────────
 *
 * The reading of an IVRS's device entries, run over blocks written here, on
 * every board, against the devices AMD IOMMU Rev 3.11 §5.2.2.1 says they name.
 *
 * 🔴 THE FIRST BLOCK IS pavillion's OWN TYPE-40h IVHD's DEVICE ENTRIES, all
 * 172 bytes, as that machine's IVRS reads (copied 15/12/2026).  Its four F0h
 * entries, \_SB.FUR0 to FUR3, are 31 bytes each (Table 110: 22, and a UID of
 * nine) and send as 00:14.5, DeviceID 0x00A5 -- Linux prints them as
 * "rdevid:0xa0", the id with its function bits cleared.  Walked 32 bytes at a
 * time, as it was until #681, the walk read the UID's "B" as an alias select
 * and ".F" as DeviceID 0x462E, named none of the four UARTs, and still came
 * out on the block's end -- which is what that machine's boot of 10/10/2026
 * printed, listing the phantom as 70:5.6.
 *
 * ⚠️ The comparison is of every field of every scope and of the walk's answer,
 * so a walk that names one device too many, one too few, or the right ones and
 * calls itself inexact, is a wrong walk.
 */
struct ivrs_want {
	uint8_t		kind;
	uint16_t	first, last;		/* DeviceIDs, inclusive */
	uint8_t		enumeration_id;
	uint8_t		setting;		/* #684: Table 106 */
	uint16_t	alias;			/* #610: Table 107, or zero */
};

struct ivrs_case {
	const char		*what;
	const uint8_t		*entries;
	unsigned		 length;
	int			 exact;
	const struct ivrs_want	*want;
	unsigned		 nwant;
};

#define	IVRS_HID_UART	'A', 'M', 'D', 'I', '0', '0', '2', '0'
#define	IVRS_HID_I2C	'A', 'M', 'D', 'I', '0', '0', '1', '0'
#define	IVRS_NO_CID	0, 0, 0, 0, 0, 0, 0, 0

/*
 * One of pavillion's UARTs: F0h, as 00:14.5, Lint0Pass in its setting, its
 * UID "\_SB.FURn".
 */
#define	IVRS_FUR(n)	0xF0, 0xA5, 0x00, 0x40, IVRS_HID_UART, IVRS_NO_CID, \
			2, 9, '\\', '_', 'S', 'B', '.', 'F', 'U', 'R', (n)

static const uint8_t ivrs_pavillion[] = {
	0x03, 0x08, 0x00, 0x00,				/* from 00:01.0     */
	0x04, 0xFE, 0xFF, 0x00,				/* to ff:1f.6       */
	0x43, 0x00, 0xFF, 0x00, 0x00, 0xA5, 0x00, 0x00,	/* from ff:00.0,    */
	0x04, 0xFF, 0xFF, 0x00,				/* to ff:1f.7, all  */
							/* as 00:14.5       */
	0x00, 0x00, 0x00, 0x00,				/* padding          */
	0x48, 0x00, 0x00, 0x00, 0x00, 0xA0, 0x00, 0x02,	/* HPET 0, 00:14.0  */
	0x48, 0x00, 0x00, 0xD7, 0x0D, 0xA0, 0x00, 0x01,	/* I/O APIC 13      */
	0x48, 0x00, 0x00, 0x00, 0x0E, 0x01, 0x00, 0x01,	/* I/O APIC 14      */
	IVRS_FUR('0'), IVRS_FUR('1'), IVRS_FUR('2'), IVRS_FUR('3'),
};

static const struct ivrs_want ivrs_pavillion_want[] = {
	{ IOMMU_SCOPE_ENDPOINT,  0x0008, 0xFFFE, 0 },
	{ IOMMU_SCOPE_ENDPOINT,  0xFF00, 0xFFFF, 0, 0, 0x00A5 },
	{ IOMMU_SCOPE_HPET,      0x00A0, 0x00A0, 0 },
	{ IOMMU_SCOPE_IOAPIC,    0x00A0, 0x00A0, 0x0D, 0xD7 },
	{ IOMMU_SCOPE_IOAPIC,    0x0001, 0x0001, 0x0E, 0 },
	{ IOMMU_SCOPE_NAMESPACE, 0x00A5, 0x00A5, 0, 0x40 },
	{ IOMMU_SCOPE_NAMESPACE, 0x00A5, 0x00A5, 0, 0x40 },
	{ IOMMU_SCOPE_NAMESPACE, 0x00A5, 0x00A5, 0, 0x40 },
	{ IOMMU_SCOPE_NAMESPACE, 0x00A5, 0x00A5, 0, 0x40 },
};

/*
 * Three UIDs of three lengths: none (22 bytes, Table 110 note 4), an integer
 * of eight bytes, and a string of fourteen.  🔑 The integer is 2, whose first
 * byte is a select entry's type: stepped 32 bytes at a time from the entry
 * before it, the walk lands on it and reads a select of 00:00.0.
 */
static const uint8_t ivrs_uid_lengths[] = {
	0xF0, 0x10, 0x00, 0x00, IVRS_HID_I2C, IVRS_NO_CID, 0, 0,
	0xF0, 0x11, 0x00, 0x00, IVRS_HID_I2C, IVRS_NO_CID, 1, 8,
	2, 0, 0, 0, 0, 0, 0, 0,
	0xF0, 0x12, 0x00, 0x00, IVRS_HID_UART, IVRS_NO_CID, 2, 14,
	'\\', '_', 'S', 'B', '.', 'P', 'C', 'I', '0', '.', 'G', 'P', 'P', '0',
};

static const struct ivrs_want ivrs_uid_lengths_want[] = {
	{ IOMMU_SCOPE_NAMESPACE, 0x0010, 0x0010, 0 },
	{ IOMMU_SCOPE_NAMESPACE, 0x0011, 0x0011, 0 },
	{ IOMMU_SCOPE_NAMESPACE, 0x0012, 0x0012, 0 },
};

/*
 * A variable-length type nobody defined, between two selects.  Nothing in it
 * says where it ends, so the walk stops there and is inexact -- and it is
 * sixteen bytes long, so that a walk which guessed sixteen, the length the top
 * bits of 80h used to give, would find the second select and come out exact.
 */
static const uint8_t ivrs_unknown_variable[] = {
	0x02, 0x18, 0x00, 0x00,				/* select 00:03.0 */
	0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x02, 0x19, 0x00, 0x00,				/* select 00:03.1 */
};

static const struct ivrs_want ivrs_unknown_variable_want[] = {
	{ IOMMU_SCOPE_ENDPOINT, 0x0018, 0x0018, 0 },
};

/*
 * Special entries of five varieties (Table 109): 01h an I/O APIC, 02h an HPET,
 * and 00h, 03h and FFh reserved, which name nothing this reader can file.
 */
static const uint8_t ivrs_special_varieties[] = {
	0x48, 0x00, 0x00, 0x00, 0x05, 0xA0, 0x00, 0x01,
	0x48, 0x00, 0x00, 0x00, 0x00, 0xA0, 0x00, 0x02,
	0x48, 0x00, 0x00, 0x00, 0x07, 0xA3, 0x00, 0x00,
	0x48, 0x00, 0x00, 0x00, 0x08, 0xA4, 0x00, 0x03,
	0x48, 0x00, 0x00, 0x00, 0x09, 0xA5, 0x00, 0xFF,
};

static const struct ivrs_want ivrs_special_varieties_want[] = {
	{ IOMMU_SCOPE_IOAPIC, 0x00A0, 0x00A0, 0x05 },
	{ IOMMU_SCOPE_HPET,   0x00A0, 0x00A0, 0 },
};

/*
 * #610: the three ways a device sends as another -- a PCI Express to PCI
 * bridge at 00:04.0, whose bus 1 sends as 01:00.0, and a conventional one at
 * 00:05.0, whose bus 2 sends as the bridge, both as QEMU 11.1.3 writes them;
 * and one device, 03:02.0, that sends as 03:00.0.  The range after them has no
 * alias, and takes none from the ranges before.
 */
static const uint8_t ivrs_aliases[] = {
	0x02, 0x20, 0x00, 0x00,				/* select 00:04.0  */
	0x43, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00,	/* from 01:00.0    */
	0x04, 0xFF, 0x01, 0x00,				/* to 01:1f.7      */
	0x02, 0x28, 0x00, 0x00,				/* select 00:05.0  */
	0x43, 0x00, 0x02, 0x00, 0x00, 0x28, 0x00, 0x00,	/* from 02:00.0    */
	0x04, 0xFF, 0x02, 0x00,				/* to 02:1f.7      */
	0x42, 0x10, 0x03, 0x00, 0x00, 0x00, 0x03, 0x00,	/* 03:02.0         */
	0x03, 0x00, 0x04, 0x00,				/* from 04:00.0    */
	0x04, 0xFF, 0x04, 0x00,				/* to 04:1f.7      */
};

static const struct ivrs_want ivrs_aliases_want[] = {
	{ IOMMU_SCOPE_ENDPOINT, 0x0020, 0x0020, 0 },
	{ IOMMU_SCOPE_ENDPOINT, 0x0100, 0x01FF, 0, 0, 0x0100 },
	{ IOMMU_SCOPE_ENDPOINT, 0x0028, 0x0028, 0 },
	{ IOMMU_SCOPE_ENDPOINT, 0x0200, 0x02FF, 0, 0, 0x0028 },
	{ IOMMU_SCOPE_ENDPOINT, 0x0310, 0x0310, 0, 0, 0x0300 },
	{ IOMMU_SCOPE_ENDPOINT, 0x0400, 0x04FF, 0 },
};

/*
 * An F0h entry whose UID runs four bytes past its block, and one whose fixed
 * part does: neither is stepped past the end, neither is recorded, and the
 * walk is inexact.  The select before each still names its device.
 */
static const uint8_t ivrs_uid_past_end[] = {
	0x02, 0x20, 0x00, 0x00,				/* select 00:04.0 */
	IVRS_FUR('9'),
};

static const uint8_t ivrs_fixed_part_past_end[] = {
	0x02, 0x20, 0x00, 0x00,				/* select 00:04.0 */
	0xF0, 0xA0, 0x00, 0x00, IVRS_HID_UART, 0, 0, 0, 0,
};

static const struct ivrs_want ivrs_past_end_want[] = {
	{ IOMMU_SCOPE_ENDPOINT, 0x0020, 0x0020, 0 },
};

#define	IVRS_CASE(what, bytes, cut, exact, want)			\
	{ what, bytes, sizeof(bytes) - (cut), exact, want,		\
	  sizeof(want) / sizeof(want[0]) }

static const struct ivrs_case ivrs_cases[] = {
	IVRS_CASE("pavillion's four ACPI-named UARTs", ivrs_pavillion, 0, 1,
		  ivrs_pavillion_want),
	IVRS_CASE("three UIDs of three lengths", ivrs_uid_lengths, 0, 1,
		  ivrs_uid_lengths_want),
	IVRS_CASE("a variable-length type nobody defined",
		  ivrs_unknown_variable, 0, 0, ivrs_unknown_variable_want),
	IVRS_CASE("special entries of reserved varieties",
		  ivrs_special_varieties, 0, 1, ivrs_special_varieties_want),
	IVRS_CASE("alias entries (#610)", ivrs_aliases, 0, 1, ivrs_aliases_want),
	IVRS_CASE("a UID past its block's end", ivrs_uid_past_end, 4, 0,
		  ivrs_past_end_want),
	IVRS_CASE("an ACPI HID entry's fixed part past its block's end",
		  ivrs_fixed_part_past_end, 0, 0, ivrs_past_end_want),
};

#define	IVRS_SEEN_MAX	16

struct ivrs_seen {
	struct iommu_scope	scope[IVRS_SEEN_MAX];
	unsigned		n;
	int			overflow;
};

static void ivrs_collect(const struct iommu_scope *s, void *arg)
{
	struct ivrs_seen *seen = arg;

	if (seen->n < IVRS_SEEN_MAX)
		seen->scope[seen->n++] = *s;
	else
		seen->overflow = 1;
}

static int ivrs_scope_is(const struct iommu_scope *s, const struct ivrs_want *w)
{
	return s->kind == w->kind && s->segment == 0 && s->depth == 1
	    && s->located
	    && s->enumeration_id == w->enumeration_id
	    && s->setting == w->setting
	    && s->aliased == (w->alias != 0) && s->alias == w->alias
	    && s->bus == (uint8_t)(w->first >> 8)
	    && s->dev == (uint8_t)((w->first >> 3) & 0x1F)
	    && s->func == (uint8_t)(w->first & 0x7)
	    && s->last_bus == (uint8_t)(w->last >> 8)
	    && s->last_dev == (uint8_t)((w->last >> 3) & 0x1F)
	    && s->last_func == (uint8_t)(w->last & 0x7);
}

int iommu_ivrs_check(unsigned *ran, unsigned *wrong, const char **which)
{
	unsigned n = 0, bad = 0;

	if (which)
		*which = 0;

	for (unsigned i = 0; i < sizeof(ivrs_cases) / sizeof(ivrs_cases[0]);
	     i++) {
		const struct ivrs_case *c = &ivrs_cases[i];
		struct ivrs_seen seen;
		int exact, same;

		seen.n = 0;
		seen.overflow = 0;
		exact = iommu_amd_walk_entries(c->entries,
					       c->entries + c->length, 0,
					       ivrs_collect, &seen);

		same = !seen.overflow && seen.n == c->nwant
		    && exact == c->exact;
		for (unsigned k = 0; same && k < seen.n; k++)
			same = ivrs_scope_is(&seen.scope[k], &c->want[k]);

		n++;
		if (!same) {
			bad++;
			if (which && *which == 0)
				*which = c->what;
		}
	}

	/*
	 * #684: and the interrupt pass bits pavillion's entries give three of
	 * its DeviceIDs, as words: 00:14.0 is named by its HPET's entry, setting
	 * 0, and by its I/O APIC's, D7h -- INIT, ExtInt, NMI, LINT0 and LINT1,
	 * bits 56-58, 62 and 63 -- and gets D7h's; 00:14.5, the four UARTs', 40h,
	 * LINT0 alone; 00:01.0, in a range of setting 0, none.  And SysMgt and
	 * ATCPermit, 38h, pass nothing.
	 */
	{
		static const struct { uint16_t id; uint64_t pass; } want[] = {
			{ 0x00A0, 0xC700000000000000ULL },
			{ 0x00A5, 0x4000000000000000ULL },
			{ 0x0008, 0 },
		};
		struct ivrs_seen seen;
		int same;

		seen.n = 0;
		seen.overflow = 0;
		(void) iommu_amd_walk_entries(ivrs_pavillion, ivrs_pavillion
					      + sizeof(ivrs_pavillion), 0,
					      ivrs_collect, &seen);
		same = !seen.overflow && iommu_amd_dte_pass(0x38) == 0;
		for (unsigned k = 0; same && k < sizeof(want) / sizeof(want[0]);
		     k++)
			same = iommu_amd_pass_for(seen.scope, seen.n,
						  want[k].id) == want[k].pass;

		n++;
		if (!same) {
			bad++;
			if (which && *which == 0)
				*which = "the pass bits pavillion's entries"
					 " give its devices";
		}
	}

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;

	return bad == 0;
}

/*
 * ── #683: the DMAR's remapping structures, walked out of literal blocks ─
 *
 * QEMU's DMAR has one DRHD of Size 0 on segment 0, so the walk's rules are
 * asked of blocks written here, on every board: a DRHD or an RMRR shorter than
 * its fixed part makes the walk inexact, Size is bits 3:0 with 7:4 reserved
 * (Rev 5.20 §8.3), and each engine keeps the PCI segment its DRHD names.  Every
 * DRHD below has its registers at 0xFED90000.
 *
 * #610: and a scope's path is followed to the device it ends at, through the
 * bridges of dmar_behind() below -- 00:1c.0, to buses 1 to 3, and behind it
 * 01:00.0, to buses 2 and 3 -- while one through a bridge that is not there is
 * recorded as its first pair and not located; and a sub-hierarchy covers the
 * buses behind its bridge (§8.3.1).
 */
static const uint8_t dmar_one[] = {		/* Size 0, segment 0, all     */
	0x00, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xD9, 0xFE, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t dmar_size_bit4[] = {	/* Size 11h: N is 1, bit 4 not */
	0x00, 0x00, 0x10, 0x00, 0x01, 0x11, 0x00, 0x00,
	0x00, 0x00, 0xD9, 0xFE, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t dmar_short_drhd[] = {	/* twelve bytes of a DRHD      */
	0x00, 0x00, 0x0C, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xD9, 0xFE,
};
static const uint8_t dmar_short_rmrr[] = {	/* twenty bytes of an RMRR     */
	0x01, 0x00, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00,
	0xFF, 0xFF, 0x0E, 0x00,
};
static const uint8_t dmar_segment_1[] = {	/* PCI segment 1               */
	0x00, 0x00, 0x10, 0x00, 0x01, 0x00, 0x01, 0x00,
	0x00, 0x00, 0xD9, 0xFE, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t dmar_endpoint[] = {	/* naming 00:02.0, one hop     */
	0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xD9, 0xFE, 0x00, 0x00, 0x00, 0x00,
	0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00,
};

static const uint8_t dmar_two_hops[] = {	/* an RMRR of 01:03.1's       */
	0x01, 0x00, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00,
	0xFF, 0xFF, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x01, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x1C, 0x00, 0x03, 0x01,
};
static const uint8_t dmar_three_hops[] = {	/* and one of 02:05.0's       */
	0x01, 0x00, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00,
	0xFF, 0xFF, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x01, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x1C, 0x00, 0x00, 0x00, 0x05, 0x00,
};
static const uint8_t dmar_lost_hop[] = {	/* through 00:1b.0, no bridge */
	0x01, 0x00, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00,
	0xFF, 0xFF, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x01, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x1B, 0x00, 0x03, 0x01,
};
static const uint8_t dmar_hierarchy[] = {	/* a DRHD of all below 1c.0   */
	0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xD9, 0xFE, 0x00, 0x00, 0x00, 0x00,
	0x02, 0x08, 0x00, 0x00, 0x00, 0x00, 0x1C, 0x00,
};

/* What the walk makes of a block's one scope, where it has one (#610). */
struct dmar_scope_want {
	uint8_t		kind, bus, dev, func;
	uint8_t		depth, located, below_first, below_last;
};

struct dmar_case {
	const char	*what;
	const uint8_t	*bytes;
	unsigned	 length;
	int		 exact;
	unsigned	 units, reserved, scopes;
	uint16_t	 segment;		/* the unit's, where there is one */
	uint64_t	 size;			/* likewise                        */
	struct dmar_scope_want scope;
};

#define	DMAR_CASE(what, bytes, exact, units, reserved, scopes, seg, size, ...) \
	{ (what), (bytes), sizeof(bytes), (exact), (units), (reserved),	 \
	  (scopes), (seg), (size), { __VA_ARGS__ } }

static const struct dmar_case dmar_cases[] = {
	DMAR_CASE("a DRHD of Size 0 on segment 0", dmar_one, 1, 1, 0, 0, 0,
		  4096, 0),
	DMAR_CASE("a DRHD whose Size has its reserved bit 4 set",
		  dmar_size_bit4, 1, 1, 0, 0, 0, 8192, 0),
	DMAR_CASE("a DRHD twelve bytes long", dmar_short_drhd, 0, 0, 0, 0, 0, 0,
		  0),
	DMAR_CASE("an RMRR twenty bytes long", dmar_short_rmrr, 0, 0, 0, 0, 0, 0,
		  0),
	DMAR_CASE("a DRHD of PCI segment 1", dmar_segment_1, 1, 1, 0, 0, 1,
		  4096, 0),
	DMAR_CASE("a DRHD naming 00:02.0", dmar_endpoint, 1, 1, 0, 1, 0, 4096,
		  IOMMU_SCOPE_ENDPOINT, 0, 2, 0, 1, 1, 0, 0),
	DMAR_CASE("an RMRR's device behind one bridge (#610)", dmar_two_hops, 1,
		  0, 1, 1, 0, 0, IOMMU_SCOPE_ENDPOINT, 1, 3, 1, 2, 1, 0, 0),
	DMAR_CASE("an RMRR's device behind two bridges (#610)",
		  dmar_three_hops, 1, 0, 1, 1, 0, 0,
		  IOMMU_SCOPE_ENDPOINT, 2, 5, 0, 3, 1, 0, 0),
	DMAR_CASE("a path through a bridge that is not there (#610)",
		  dmar_lost_hop, 1, 0, 1, 1, 0, 0,
		  IOMMU_SCOPE_ENDPOINT, 0, 0x1b, 0, 2, 0, 0, 0),
	DMAR_CASE("a DRHD of a sub-hierarchy (#610)", dmar_hierarchy, 1, 1, 0, 1,
		  0, 4096, IOMMU_SCOPE_BRIDGE, 0, 0x1c, 0, 1, 1, 1, 3),
};

struct dmar_seen {
	unsigned		units, reserved, scopes;
	uint16_t		segment;
	uint64_t		base, size;
	struct iommu_scope	scope;
};

static int dmar_unit(uint16_t segment, uint64_t base, uint64_t size,
		     int covers_rest, void *arg)
{
	struct dmar_seen *seen = arg;

	(void) covers_rest;
	seen->units++;
	seen->segment = segment;
	seen->base = base;
	seen->size = size;
	return 0;
}

static int dmar_reserved(uint16_t segment, uint64_t base, uint64_t limit,
			 void *arg)
{
	(void) segment;
	(void) base;
	(void) limit;
	((struct dmar_seen *)arg)->reserved++;
	return 0;
}

static void dmar_scope(const struct iommu_scope *s, void *arg)
{
	struct dmar_seen *seen = arg;

	seen->scopes++;
	seen->scope = *s;
}

/* The bridges of the literal blocks: 00:1c.0 and 01:00.0, of segment 0. */
static int dmar_behind(uint16_t segment, uint16_t bdf, uint8_t *first,
		       uint8_t *last, void *arg)
{
	(void) arg;
	if (segment != 0 || (bdf != 0x00E0u && bdf != 0x0100u))
		return 0;
	*first = bdf == 0x00E0u ? 1 : 2;
	*last = 3;
	return 1;
}

static int dmar_scope_is(const struct iommu_scope *s,
			 const struct dmar_scope_want *w)
{
	return s->kind == w->kind && s->bus == w->bus && s->dev == w->dev
	    && s->func == w->func && s->last_bus == w->bus
	    && s->last_dev == w->dev && s->last_func == w->func
	    && s->depth == w->depth && s->located == w->located
	    && s->below_first == w->below_first
	    && s->below_last == w->below_last && !s->aliased;
}

int iommu_dmar_check(unsigned *ran, unsigned *wrong, const char **which)
{
	unsigned n = 0, bad = 0;

	if (which)
		*which = 0;

	for (unsigned i = 0; i < sizeof(dmar_cases) / sizeof(dmar_cases[0]);
	     i++) {
		const struct dmar_case *c = &dmar_cases[i];
		struct dmar_seen seen = { 0 };
		const struct iommu_vtd_dmar_walk w = {
			dmar_unit, dmar_reserved, dmar_scope, dmar_behind, &seen
		};
		int exact, same;

		exact = iommu_vtd_walk_dmar(c->bytes, c->bytes + c->length, &w);
		same = exact == c->exact && seen.units == c->units
		    && seen.reserved == c->reserved && seen.scopes == c->scopes;
		if (same && c->units != 0)
			same = seen.segment == c->segment
			    && seen.base == 0xFED90000ULL && seen.size == c->size;
		if (same && c->scopes != 0)
			same = dmar_scope_is(&seen.scope, &c->scope);
		n++;
		if (!same) {
			bad++;
			if (which && *which == 0)
				*which = c->what;
		}
	}

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;

	return bad == 0;
}

/*
 * ── #610: IVMD blocks, read out of literal bytes ─────────────────────
 *
 * Rev 3.11 Tables 111 to 113.  No machine here has one, QEMU's IVRS among them,
 * so what a block says of a region -- where, for which DeviceIDs of which
 * segment, and what they may do there -- is asked of blocks written here.
 */
#define	IVMD_BLOCK(type, flags, length, id, aux, seg, start_b2, len_b1)	\
	{ (type), (flags), (length), 0x00,				\
	  (id) & 0xFF, (id) >> 8, (aux) & 0xFF, (aux) >> 8,		\
	  (seg), 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,		\
	  0x00, 0x00, (start_b2), 0x00, 0x00, 0x00, 0x00, 0x00,		\
	  0x00, (len_b1), 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }

static const struct {
	uint8_t			bytes[32];
	unsigned		length;		/* of the bytes there are */
	int			read;
	struct iommu_ivmd	want;
} ivmd_cases[] = {
	/* 00:14.0's, read and written at the same address: unity, IR, IW. */
	{ IVMD_BLOCK(0x21, 0x07, 0x20, 0x00A0, 0, 0, 0x0E, 0x80), 32, 1,
	  { 0x0E0000, 0x0E7FFF, 0, 0x00A0, 0x00A0, 0,
	    IOMMU_RESERVED_READ | IOMMU_RESERVED_WRITE } },
	/* Read only, by a range of segment 1. */
	{ IVMD_BLOCK(0x22, 0x03, 0x20, 0x0100, 0x01FF, 1, 0x0E, 0x10), 32, 1,
	  { 0x0E0000, 0x0E0FFF, 1, 0x0100, 0x01FF, 0, IOMMU_RESERVED_READ } },
	/* Neither, for every device, whatever its reserved fields hold. */
	{ IVMD_BLOCK(0x20, 0x00, 0x20, 0x0008, 0x0010, 1, 0x0F, 0x10), 32, 1,
	  { 0x0F0000, 0x0F0FFF, 0, 0x0000, 0xFFFF, 1, 0 } },
	/* Written alone, at any address: unity clear. */
	{ IVMD_BLOCK(0x21, 0x04, 0x20, 0x0010, 0, 0, 0x0E, 0x10), 32, 1,
	  { 0x0E0000, 0x0E0FFF, 0, 0x0010, 0x0010, 0, IOMMU_RESERVED_WRITE } },
	/* An exclusion range: IR and IW are ignored, and clear. */
	{ IVMD_BLOCK(0x21, 0x08, 0x20, 0x0010, 0, 0, 0x0E, 0x10), 32, 1,
	  { 0x0E0000, 0x0E0FFF, 0, 0x0010, 0x0010, 0,
	    IOMMU_RESERVED_READ | IOMMU_RESERVED_WRITE } },
	/* No length: its first address, to be seen. */
	{ IVMD_BLOCK(0x21, 0x07, 0x20, 0x0010, 0, 0, 0x0E, 0x00), 32, 1,
	  { 0x0E0000, 0x0E0000, 0, 0x0010, 0x0010, 0,
	    IOMMU_RESERVED_READ | IOMMU_RESERVED_WRITE } },
	/* Twenty-eight bytes by its own word; past the table's end; no IVMD. */
	{ IVMD_BLOCK(0x21, 0x07, 0x1C, 0x00A0, 0, 0, 0x0E, 0x10), 32, 0, { 0 } },
	{ IVMD_BLOCK(0x21, 0x07, 0x20, 0x00A0, 0, 0, 0x0E, 0x10), 28, 0, { 0 } },
	{ IVMD_BLOCK(0x23, 0x07, 0x20, 0x00A0, 0, 0, 0x0E, 0x10), 32, 0, { 0 } },
};

#undef	IVMD_BLOCK

int iommu_ivmd_check(unsigned *ran, unsigned *wrong)
{
	unsigned n = 0, bad = 0;

	for (unsigned i = 0; i < sizeof(ivmd_cases) / sizeof(ivmd_cases[0]);
	     i++) {
		const struct iommu_ivmd *w = &ivmd_cases[i].want;
		struct iommu_ivmd got = { 0 };
		int read = iommu_amd_ivmd(ivmd_cases[i].bytes,
					  ivmd_cases[i].bytes
					  + ivmd_cases[i].length, &got);

		n++;
		if (read != ivmd_cases[i].read
		    || (read && (got.base != w->base || got.limit != w->limit
				 || got.segment != w->segment
				 || got.first != w->first || got.last != w->last
				 || got.every != w->every
				 || got.access != w->access)))
			bad++;
	}

	*ran = n;
	*wrong = bad;
	return bad == 0;
}

/*
 * ── #683: an engine's register window, for literal engines ───────────
 *
 * Every engine booted so far keeps its IOTLB registers and its fault records
 * inside the page its DRHD's Size gives -- omen's two at 0x500 and 0x400,
 * QEMU's at 0xF0 and 0x220 -- so the window's growth is asked of engines
 * written here, on every board.  WINDOW_CAP() builds a CAP from its FRO field,
 * in sixteen-byte units, and its count of fault records, which NFR holds less
 * one; WINDOW_ECAP() an ECAP from its IRO field, in sixteen-byte units (Rev
 * 5.20, CAP_REG bits 33:24 and 47:40, ECAP_REG bits 17:8).
 */
#define	WINDOW_CAP(fro, records)					\
	(((uint64_t)(fro) << 24) | ((uint64_t)((records) - 1) << 40))
#define	WINDOW_ECAP(iro)	((uint64_t)(iro) << 8)

static const struct window_case {
	const char	*what;
	uint64_t	 size, cap, ecap, window;
} window_cases[] = {
	{ "omen's engine 0", 4096,
	  0x01c0000c40660462ULL, 0x0000019e2ff0505eULL, 4096 },
	{ "omen's engine 1", 4096,
	  0x00d2008c40660462ULL, 0x0000000000f050daULL, 4096 },
	{ "QEMU's engine", 4096,
	  0x80d2008c222f0606ULL, 0x0000000000000f42ULL, 4096 },
	{ "an engine whose IOTLB registers end where its page does", 4096,
	  WINDOW_CAP(0x40, 1), WINDOW_ECAP(0xFF), 4096 },
	{ "an engine whose IOTLB registers lie past its page", 4096,
	  WINDOW_CAP(0x40, 1), WINDOW_ECAP(0x100), 8192 },
	{ "an engine whose sixteenth fault record lies past its page", 4096,
	  WINDOW_CAP(0xF8, 16), WINDOW_ECAP(0x50), 8192 },
	{ "a DRHD of two pages with every register in the first", 8192,
	  0x01c0000c40660462ULL, 0x0000019e2ff0505eULL, 8192 },
	{ "an engine with the widest fields and 256 fault records", 4096,
	  WINDOW_CAP(0x3FF, 256), WINDOW_ECAP(0x3FF), 20480 },
};

int iommu_vtd_window_check(unsigned *ran, unsigned *wrong, const char **which)
{
	unsigned n = 0, bad = 0;

	if (which)
		*which = 0;

	for (unsigned i = 0; i < sizeof(window_cases) / sizeof(window_cases[0]);
	     i++) {
		const struct window_case *c = &window_cases[i];

		n++;
		if (iommu_vtd_register_window(c->size, c->cap, c->ecap)
		    != c->window) {
			bad++;
			if (which && *which == 0)
				*which = c->what;
		}
	}

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;

	return bad == 0;
}

/*
 * ── #683: one pass-through width, for literal sets of engines ────────
 *
 * Every machine booted so far has had engines of one width -- omen's two
 * 4-level, QEMU's one 3- and 4-level -- so whether two engines' largest widths
 * differ, which declines translation, is asked of sets written here, on every
 * board.  A width is the mask of page-table depths an engine supports, bit L
 * for L levels, as iommu_vtd_decode() gives it.
 */
#define	WIDTH_L3	(1u << 3)
#define	WIDTH_L4	(1u << 4)
#define	WIDTH_L5	(1u << 5)

static const struct widths_case {
	const char	*what;
	unsigned	 n;
	uint32_t	 levels[3];
	int		 differ;
} widths_cases[] = {
	{ "omen's two engines, both 4-level", 2,
	  { WIDTH_L4, WIDTH_L4 }, 0 },
	{ "QEMU's one engine, 3- and 4-level", 1,
	  { WIDTH_L3 | WIDTH_L4 }, 0 },
	{ "a 3- and 4-level engine beside a 4-level one", 2,
	  { WIDTH_L3 | WIDTH_L4, WIDTH_L4 }, 0 },
	{ "a 4-level engine beside a 4- and 5-level one", 2,
	  { WIDTH_L4, WIDTH_L4 | WIDTH_L5 }, 1 },
	{ "three engines whose largest is 5-level", 3,
	  { WIDTH_L4 | WIDTH_L5, WIDTH_L4 | WIDTH_L5,
	    WIDTH_L3 | WIDTH_L4 | WIDTH_L5 }, 0 },
	{ "a 3-level engine beside a 3- and 4-level one", 2,
	  { WIDTH_L3, WIDTH_L3 | WIDTH_L4 }, 1 },
	{ "an engine with no width between two 4-level ones", 3,
	  { WIDTH_L4, 0, WIDTH_L4 }, 0 },
	{ "no engine at all", 0, { 0 }, 0 },
};

int iommu_vtd_widths_check(unsigned *ran, unsigned *wrong, const char **which)
{
	unsigned n = 0, bad = 0;

	if (which)
		*which = 0;

	for (unsigned i = 0; i < sizeof(widths_cases) / sizeof(widths_cases[0]);
	     i++) {
		const struct widths_case *c = &widths_cases[i];

		n++;
		if (iommu_vtd_widths_differ(c->levels, c->n) != c->differ) {
			bad++;
			if (which && *which == 0)
				*which = c->what;
		}
	}

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;

	return bad == 0;
}

/*
 * ── #683: protected memory a predecessor left on, on a fabricated engine ─
 *
 * QEMU's engine has no PMEN -- its CAP has neither PLMR nor PHMR -- and omen's
 * firmware leaves it off on both engines, so the takeover's part is asked of a
 * fabricated engine, on every board: its PMEN a word of memory, and PRS read
 * from a word of its own, which each case sets to what an engine would answer
 * once EPM is written (Rev 5.20, PMEN_REG: EPM bit 31, PRS bit 0, bits 30:1
 * RsvdP; CAP_REG: PLMR bit 5, PHMR bit 6).
 *
 *	M1: PLMR, EPM and PRS found set, PRS clear once written: found and
 *	    turned off, every other bit written back as read.
 *	M2: PHMR alone, EPM found set beside reserved bits: found, EPM
 *	    cleared and the reserved bits kept.
 *	M3: neither PLMR nor PHMR, EPM and PRS in the word: the register is
 *	    not there, so nothing is found and nothing written.
 *	M4: PLMR and PHMR, PMEN clear: nothing found, nothing left.
 *	M5: PLMR, EPM found set and PRS still set once it is written: found,
 *	    and left on -- what the boot says WRONG of.
 */
#define	FAKE_PMEN_EPM	(1u << 31)
#define	FAKE_PMEN_PRS	(1u << 0)
#define	FAKE_CAP_PLMR	(1ULL << 5)
#define	FAKE_CAP_PHMR	(1ULL << 6)

static const struct pmen_case {
	uint64_t	cap;
	uint32_t	pmen;		/* as found                         */
	uint32_t	status;		/* PRS, once EPM is written         */
	int		found, left;
	uint32_t	after;		/* the word once the takeover is done */
} pmen_cases[] = {
	{ FAKE_CAP_PLMR, FAKE_PMEN_EPM | FAKE_PMEN_PRS, 0, 1, 0,
	  FAKE_PMEN_PRS },
	{ FAKE_CAP_PHMR, FAKE_PMEN_EPM | 0x00000F00u, 0, 1, 0, 0x00000F00u },
	{ 0, FAKE_PMEN_EPM | FAKE_PMEN_PRS, FAKE_PMEN_PRS, 0, 0,
	  FAKE_PMEN_EPM | FAKE_PMEN_PRS },
	{ FAKE_CAP_PLMR | FAKE_CAP_PHMR, 0, 0, 0, 0, 0 },
	{ FAKE_CAP_PLMR, FAKE_PMEN_EPM, FAKE_PMEN_PRS, 1, 1, 0 },
};

int iommu_vtd_pmen_check(unsigned *ran, unsigned *wrong)
{
	*ran = 0;
	*wrong = 0;

	for (unsigned i = 0; i < sizeof(pmen_cases) / sizeof(pmen_cases[0]);
	     i++) {
		const struct pmen_case *c = &pmen_cases[i];
		uint32_t word = c->pmen, status = c->status;
		struct iommu_vtd_pmen p;
		int found, left;

		p.pmen = &word;
		p.status = &status;
		p.cap = c->cap;
		found = iommu_vtd_pmen_off(&p, &left);
		(*ran)++;
		if (found != c->found || left != c->left || word != c->after)
			(*wrong)++;
	}

	return *wrong == 0;
}

/*
 * ── #611: a command ring restarted, on a fabricated engine ───────────
 *
 * QEMU's engine goes on after a command error, so the restart is asked of a
 * fabricated one, as #599 asks the event log's: its registers are words of
 * memory and its CONTROL writes are kept in order.
 *
 *	C1: stopped -- CmdBufRun clear -- with CmdBufEn set and two commands
 *	    queued: restarted, CONTROL written twice, CmdBufEn off and THEN on
 *	    and every other bit as it was, head and tail at zero.
 *	C2: still running: nothing written, and no restart answered.
 */
int iommu_amd_command_check(unsigned *ran, unsigned *wrong)
{
	uint64_t head, tail, status, control;
	uint64_t log[IOMMU_AMD_CONTROL_LOG];
	unsigned logged;
	struct iommu_amd_cmdring v = { &head, &tail, &status, &control,
				       log, &logged };
	const uint64_t on = (1ULL << 0) | (1ULL << 2) | (1ULL << 12);
	const uint64_t cmdbuf_en = 1ULL << 12, cmdbuf_run = 1ULL << 4;
	int r;

	*ran = 0;
	*wrong = 0;

	head = 0x40;
	tail = 0x60;
	status = 0;
	control = on;
	logged = 0;
	r = iommu_amd_command_restart(&v);
	(*ran)++;
	if (r != 1 || logged != 2 || log[0] != (on & ~cmdbuf_en)
	    || log[1] != on || head != 0 || tail != 0 || control != on)
		(*wrong)++;

	head = 0x40;
	tail = 0x60;
	status = cmdbuf_run;
	control = on;
	logged = 0;
	r = iommu_amd_command_restart(&v);
	(*ran)++;
	if (r != 0 || logged != 0 || head != 0x40 || tail != 0x60
	    || control != on)
		(*wrong)++;

	return *wrong == 0;
}

/*
 * #681: whether an AMD engine's registers answered, asked of words whose
 * answers are known: QEMU's engine as this kernel reads it (Control at its
 * reset, Coherent set; EFR 0x29d3) and pavillion's EFR, which answered; a
 * Control or an EFR of all ones, which is what an engine reads like when its
 * capability's Enable bit is clear and nothing decodes its registers.
 */
int iommu_amd_answer_check(unsigned *ran, unsigned *wrong)
{
	static const struct { uint64_t control, features; int answer; } c[] = {
		{ 1ULL << 10, 0x29d3ULL, 1 },
		{ 0x0000220000000400ULL, 0x206d73ef22254adeULL, 1 },
		{ ~0ULL, 0x29d3ULL, 0 },
		{ 1ULL << 10, ~0ULL, 0 },
		{ ~0ULL, ~0ULL, 0 },
	};

	*ran = 0;
	*wrong = 0;
	for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		(*ran)++;
		if (iommu_amd_registers_answer(c[i].control, c[i].features)
		    != c[i].answer)
			(*wrong)++;
	}
	return *wrong == 0;
}

/*
 * The entries stage 2 will write, against the bit patterns the specifications
 * define.  Same discipline as the decode check and for a sharper reason: an
 * entry is written once and read only by hardware, so a wrong bit does not
 * produce a wrong answer -- it produces a device that is not policed, or one
 * that faults on everything, and neither says which bit was wrong.
 *
 * 🔴 The first two cases are the asymmetry, asserted rather than remembered:
 * a zeroed Intel context entry BLOCKS and a zeroed AMD device table entry
 * FORWARDS.  If either of those ever stops being true, this says so before
 * anything is allocated.
 */
static int entries_agree(void)
{
	uint64_t d[4], c[2];
	int ok = 1;

	/* AMD: valid, translation mode zero, both permissions, domain 1. */
	iommu_amd_dte_passthrough(1, d);
	ok &= d[0] == 0x6000000000000003ULL && d[1] == 1 && d[2] == 0
	   && d[3] == 0;

	/* Blocked: an empty table of three levels, neither permission, and the
	 * domain id of nothing else (#610). */
	iommu_amd_dte_blocked(0x123456000ULL, d);
	ok &= d[0] == 0x0000000123456603ULL && d[1] == 0xFFFE;

	/*
	 * 🔴 And an AMD entry of all zeros is NOT blocked: V=0 forwards.  The
	 * blocked encoder above must therefore differ from zero, or a table
	 * that was merely allocated would be a table that permits everything.
	 */
	ok &= d[0] != 0;

	/* Intel: present, pass-through, four levels means AW 010b, domain 1. */
	iommu_vtd_context_passthrough(1, 4, c);
	ok &= c[0] == 0x9ULL && c[1] == 0x102ULL;

	/* 🔴 And here zero IS blocked, which is the opposite of above. */
	iommu_vtd_context_blocked(c);
	ok &= c[0] == 0 && c[1] == 0;

	/* Five levels is AW 011b, and nothing else moves. */
	iommu_vtd_context_passthrough(1, 5, c);
	ok &= c[0] == 0x9ULL && c[1] == 0x103ULL;

	/* A root entry keeps the pointer's page and sets present. */
	iommu_vtd_root_entry(0x123456000ULL, c);
	ok &= c[0] == 0x123456001ULL && c[1] == 0;

	/*
	 * ── The page-table entries (stage 3) ─────────────────────────
	 *
	 * 🔴 The AMD cases assert the Next Level field, which is the field
	 * Intel does not have and the one a reader coming from Intel would
	 * leave at zero.  Zero is legal there and means "this entry is the
	 * translation" -- so a directory built without it would be read as a
	 * mapping of the table it was supposed to point at, and the device
	 * would reach the page table instead of the page.  Nothing would
	 * complain.
	 */
	ok &= iommu_amd_pte(0x1000, 1, 1) == 0x6000000000001001ULL;
	ok &= iommu_amd_pte(0x1000, 1, 0) == 0x2000000000001001ULL;
	ok &= iommu_amd_pte(0x1000, 0, 0) == 0x0000000000001001ULL;

	/* A directory at level two: 010b in bits 11:9, which is 0x400. */
	ok &= iommu_amd_pde(0x2000, 2) == 0x6000000000002401ULL;

	/* ⚠️ And a directory must NOT come out looking like a translation. */
	ok &= (iommu_amd_pde(0x2000, 2) & (7ULL << 9)) != 0;

	/* Intel's, where the level is the depth and no field says it. */
	ok &= iommu_vtd_ss_pte(0x1000, 1, 1) == 0x1003ULL;
	ok &= iommu_vtd_ss_pte(0x1000, 1, 0) == 0x1001ULL;
	ok &= iommu_vtd_ss_pte(0x1000, 0, 0) == 0x1000ULL;
	ok &= iommu_vtd_ss_pde(0x2000) == 0x2003ULL;

	/*
	 * ⚠️ Bit 7 clear in a directory.  Set, it is a large-page translation
	 * and the address becomes a page frame -- the same bits meaning
	 * something else, with nothing to complain until a device read the
	 * wrong memory.
	 */
	ok &= (iommu_vtd_ss_pde(0x2000) & (1ULL << 7)) == 0;

	/*
	 * ── Reading them back (stage 3b) ─────────────────────────────
	 *
	 * 🔴 THE DECODERS AGAINST LITERALS, NEVER AGAINST THE ENCODERS ABOVE.
	 * The builder and the walker share these decoders, so checking one
	 * against the other would let both halves hold the same wrong bit and
	 * call the result verified.  Every word below was copied out of a
	 * figure, and several are words no encoder here can produce.
	 */
	{
		struct iommu_pt_step s;

		/* AMD Figure 9: PR, IR, IW, Next Level 000b -- a 4-Kbyte page. */
		ok &= iommu_amd_pt_decode(0x6000000000001001ULL, 1, &s)
		   && s.next == 0x1000ULL && s.level == 0 && s.read && s.write;

		/* Figure 8: PR clear is not present, whatever else is set. */
		ok &= !iommu_amd_pt_decode(0xFFFFFFFFFFFFFFFEULL, 1, &s);

		/* Figure 10: Next Level 010b, found in a level-3 table. */
		ok &= iommu_amd_pt_decode(0x6000000000002401ULL, 3, &s)
		   && s.next == 0x2000ULL && s.level == 2;

		/*
		 * 🔴 The SAME word one level down is a fault, not a directory:
		 * Rev 3.11 §2.2.3 makes a Next Level at or above the table's
		 * own level an IO_PAGE_FAULT.  One word, two answers, and the
		 * level is the only thing that told them apart.
		 */
		ok &= !iommu_amd_pt_decode(0x6000000000002401ULL, 2, &s);

		/* 111b is the self-sized page: refused rather than guessed at. */
		ok &= !iommu_amd_pt_decode(0x6000000000001E01ULL, 3, &s);

		/*
		 * 🔴 AMD says "mapped, and refused" -- PR set, no permissions.
		 * Intel's identical-looking word says "not mapped".  The two
		 * lines below are the same idea in the two formats, and they
		 * disagree about whether there is a mapping at all.
		 */
		ok &= iommu_amd_pt_decode(0x0000000000001001ULL, 1, &s)
		   && s.level == 0 && !s.read && !s.write;
		ok &= !iommu_vtd_pt_decode(0x0000000000001000ULL, 1, &s);

		/* Rev 5.20 Table 47: read in bit 0, write in bit 1. */
		ok &= iommu_vtd_pt_decode(0x1003ULL, 1, &s)
		   && s.next == 0x1000ULL && s.level == 0 && s.read && s.write;
		ok &= iommu_vtd_pt_decode(0x1002ULL, 1, &s)
		   && !s.read && s.write;

		/* Table 46: bit 7 clear, so the level is the depth. */
		ok &= iommu_vtd_pt_decode(0x2003ULL, 3, &s) && s.level == 2;

		/* Table 45: bit 7 set at level 2 is a 2-Mbyte page. */
		ok &= iommu_vtd_pt_decode(0x200083ULL, 2, &s)
		   && s.next == 0x200000ULL && s.level == 0;

		/*
		 * ⚠️ And the same bit at level 4, where §3.7 reserves it, makes
		 * the entry unusable rather than enormous.
		 */
		ok &= !iommu_vtd_pt_decode(0x200083ULL, 4, &s);

		/*
		 * 🔴 A large page whose address is not that size aligned is
		 * REFUSED, on both vendors, and not quietly rounded down.  Both
		 * specifications make those low address bits reserved, and a
		 * reader that rounded would hand back an address the hardware
		 * would have faulted on.
		 */
		ok &= !iommu_vtd_pt_decode(0x2083ULL, 2, &s);
		ok &= !iommu_amd_pt_decode(0x6000000000002001ULL, 2, &s);
		ok &= iommu_amd_pt_decode(0x6000000000200001ULL, 2, &s)
		   && s.next == 0x200000ULL && s.level == 0;
	}

	/*
	 * ── The entries that point a device at a table (stage 3c) ────
	 *
	 * 🔴 The pass-through pair above and this pair differ in more than a
	 * pointer, which is the reason they are four encoders and not two with
	 * a parameter.  Intel's TYPE changes from 10b to 00b, and AMD's MODE
	 * from "translation off" to a depth -- and on AMD the root pointer is
	 * IGNORED in the entry above, so adding one to it would have produced
	 * an entry that still forwarded everything untranslated.
	 */
	{
		uint64_t c[2], d[4];

		/* Intel: present, type 00b, the root in 63:12, AW 010b, dom 2. */
		iommu_vtd_context_domain(2, 4, 0x123456000ULL, c);
		ok &= c[0] == 0x123456001ULL && c[1] == 0x202ULL;

		/* ⚠️ Type 00b means those two bits are CLEAR where 10b set one. */
		ok &= (c[0] & 0xCULL) == 0;

		/* AMD: valid, mode 100b for four levels, root, both permissions. */
		iommu_amd_dte_domain(2, 4, 0x123456000ULL, d);
		ok &= d[0] == 0x6000000123456803ULL && d[1] == 2
		   && d[2] == 0 && d[3] == 0;

		/* Three levels is mode 011b, and only that field moves. */
		iommu_amd_dte_domain(2, 3, 0x123456000ULL, d);
		ok &= d[0] == 0x6000000123456603ULL;

		/*
		 * 🔴 And neither may be mistaken for its pass-through twin: on
		 * AMD that one has mode 000b and NO pointer, so an entry built
		 * by adding a pointer to it would forward everything while
		 * looking configured.
		 */
		iommu_amd_dte_passthrough(2, d);
		ok &= (d[0] & (7ULL << 9)) == 0
		   && (d[0] & 0x000FFFFFFFFFF000ULL) == 0;
	}

	return ok;
}

/*
 * Whether one scope's numbers contain this bus, device and function, whatever
 * its kind: inside its range, or on a bus behind the bridge it names (#610).  A
 * scope the PCI tree could not follow to its end holds nothing, since its
 * numbers are the first bridge's of a route (struct iommu_scope's located).
 */
static int scope_holds(const struct iommu_scope *s, uint16_t segment,
		       uint8_t bus, uint8_t dev, uint8_t func)
{
	uint32_t want, first, last;

	if (s->segment != segment || !s->located)
		return 0;
	if (s->below_first != 0 && bus >= s->below_first && bus <= s->below_last)
		return 1;

	/*
	 * Compared as one number rather than three, because a range is
	 * ordered by the device id as a whole: 00:1f.7 to 01:00.0 is a legal
	 * range with a smaller function at its end, and three independent
	 * comparisons would exclude it.
	 */
	want  = ((uint32_t)bus << 8) | ((uint32_t)dev << 3) | func;
	first = ((uint32_t)s->bus << 8) | ((uint32_t)s->dev << 3) | s->func;
	last  = ((uint32_t)s->last_bus << 8) | ((uint32_t)s->last_dev << 3)
	      | s->last_func;

	return want >= first && want <= last;
}

/*
 * Whether one scope says its engine polices this device.
 *
 * #610: only a PCI function's or a bridge's does.  An I/O APIC's, an HPET's or
 * a namespace's names something that is not a PCI device -- its bus, device
 * and function are a requester id the engine remaps interrupts from, not a
 * function a driver programs.  Each was taken as covering the function at
 * those numbers, so an engine that named none was said to police it, and a
 * grant gave it a domain no engine reads.
 */
static int scope_covers(const struct iommu_scope *s, uint16_t segment,
			uint8_t bus, uint8_t dev, uint8_t func)
{
	return (s->kind == IOMMU_SCOPE_ENDPOINT || s->kind == IOMMU_SCOPE_BRIDGE)
	    && scope_holds(s, segment, bus, dev, func);
}

/*
 * #610: which of the `n' units in `us' is responsible for a function, their
 * scopes in `sc' -- the one that names it, or else the one that claims the
 * rest of its segment, or -1.  iommu_unit_for() asks it of this machine's
 * tables and the boot of literal ones (iommu_coverage_check()).
 */
static int unit_for_in(const struct iommu_unit *us, unsigned n,
		       const struct iommu_scope *sc, uint16_t segment,
		       uint8_t bus, uint8_t dev, uint8_t func)
{
	int catch_all = -1;

	for (unsigned i = 0; i < n; i++) {
		const struct iommu_unit *u = &us[i];

		for (unsigned s = 0; s < u->scope_count; s++)
			if (scope_covers(&sc[u->scope_first + s], segment,
					 bus, dev, func))
				return (int)i;

		/*
		 * Remembered rather than returned, so that a unit which names
		 * this device explicitly wins over one that merely claims
		 * everything else -- which is what "everything else" means.
		 */
		if (u->covers_rest && u->segment == segment)
			catch_all = (int)i;
	}

	return catch_all;
}

int iommu_unit_for(uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func)
{
	return unit_for_in(units, nunits, scopes, segment, bus, dev, func);
}

/*
 * #610: whether a function's requests carry an id that is not its own alone --
 * a bridge above it puts another in its place, or the IVRS says it sends as
 * another, or others send as it.  *as is the id they carry.  An engine finds
 * the domain by that id, so one given to the function under its own numbers is
 * one its DMA does not go through.
 */
static int shares_id_in(const struct iommu_scope *sc, unsigned n,
			const struct pci_above *above, uint16_t bdf,
			uint16_t *as)
{
	if (pci_tree_shares_id(above, bdf, as) != PCI_ABOVE_NONE)
		return 1;

	for (unsigned i = 0; i < n; i++) {
		const struct iommu_scope *s = &sc[i];
		int one = s->bus == s->last_bus && s->dev == s->last_dev
		       && s->func == s->last_func;

		if (!s->aliased || s->segment != 0)
			continue;
		if (one && s->alias == ((s->bus << 8) | (s->dev << 3) | s->func))
			continue;	/* it sends as itself, alone */
		if (s->alias == bdf
		    || scope_holds(s, 0, (uint8_t)(bdf >> 8),
				   (uint8_t)((bdf >> 3) & 0x1F),
				   (uint8_t)(bdf & 7))) {
			*as = s->alias;
			return 1;
		}
	}
	return 0;
}

int iommu_shares_id(uint16_t bdf, uint16_t *as)
{
	return shares_id_in(scopes, nscopes, pci_tree(), bdf, as);
}

uint16_t iommu_group_of(uint16_t bdf)
{
	return iommu_groups_name(&groups, bdf);
}

const struct iommu_groups *iommu_groups(void)
{
	return &groups;
}

/*
 * #1179: the ids that `bdf' is one device with, from *ids on, and how many --
 * itself alone, or its group's.  Zero where they are not all known: more than
 * there was room for, or a function that was not there when they were read.
 */
static unsigned group_ids(const uint16_t *bdf, const uint16_t **ids)
{
	unsigned n = iommu_groups_ids(&groups, bdf, ids);
	uint16_t as;

	if (n == 1 && iommu_shares_id(*bdf, &as) && (as != *bdf || groups.more))
		return 0;
	return n;
}

/*
 * #610: the ids that an engine polices `bdf' by, and how many.  Zero where it is
 * policed by none: no engine covers one of them, or they are not all known, and
 * a domain would be one that some of its requests do not go through.
 */
static unsigned policed(const uint16_t *bdf, const uint16_t **ids)
{
	unsigned n = group_ids(bdf, ids);

	for (unsigned i = 0; i < n; i++) {
		uint16_t id = (*ids)[i];

		if (iommu_unit_for(0, (uint8_t)(id >> 8),
				   (uint8_t)((id >> 3) & 0x1F),
				   (uint8_t)(id & 7)) < 0)
			return 0;
	}
	return n;
}

/*
 * #684: an engine that answered and translates nothing -- AMD's HATDis, which
 * passes every device through and walks no table.  It bounds no address and
 * no depth, and is left out of the questions that only translation asks.
 */
static int unit_translates_nothing(unsigned i)
{
	return found_vendor == IOMMU_AMD && units[i].answered
	    && iommu_amd_hat_disabled(i);
}

int iommu_address_bits_ok(unsigned bits)
{
	if (nunits == 0)
		return 0;

	for (unsigned i = 0; i < nunits; i++) {
		if (unit_translates_nothing(i))
			continue;
		if (!units[i].answered || units[i].address_bits < bits)
			return 0;
	}

	return 1;
}

/*
 * ── Stage 3b: a page table, and the walk that reads it back ──────────
 *
 * The two vendors index their tables identically -- nine bits per level, the
 * lowest twelve untranslated -- which is the one place they agree completely,
 * both having taken it from the processor's own paging.  So the indexing is
 * here, once, and everything the two disagree about is behind the decoders.
 *
 * ⚠️ Level 1 is the bottom.  Table 15 of AMD Rev 3.11 and §3.6 of Intel Rev
 * 5.20 number them the same way, so an entry fetched from a level-L table is
 * chosen by address bits (12 + 9L - 1):(12 + 9(L-1)).
 */
static unsigned level_index(uint64_t iova, unsigned level)
{
	return (unsigned)((iova >> (12u + 9u * (level - 1u))) & 511u);
}

static int pt_decode(enum iommu_vendor vendor, uint64_t entry, unsigned level,
		     struct iommu_pt_step *step)
{
	if (vendor == IOMMU_INTEL)
		return iommu_vtd_pt_decode(entry, level, step);

	return iommu_amd_pt_decode(entry, level, step);
}

static uint64_t pt_pde(enum iommu_vendor vendor, uint64_t next_table_pa,
		       unsigned next_level)
{
	if (vendor == IOMMU_INTEL)
		return iommu_vtd_ss_pde(next_table_pa);

	return iommu_amd_pde(next_table_pa, next_level);
}

static uint64_t pt_pte(enum iommu_vendor vendor, uint64_t pa, int read,
		       int write)
{
	if (vendor == IOMMU_INTEL)
		return iommu_vtd_ss_pte(pa, read, write);

	return iommu_amd_pte(pa, read, write);
}

static volatile uint64_t *table_at(uint64_t pa)
{
	return (volatile uint64_t *)(uintptr_t)phys_to_direct(pa);
}

/*
 * ── #598's C7: tables an engine reads from memory ────────────────────
 *
 * An Intel engine whose ECAP.C is clear reads its root, context and
 * second-stage tables, and the interrupt remapping table, without snooping the
 * processor's caches (Rev 5.20 Appendix A), so a line this kernel wrote is, to
 * it, still the old one until the line leaves the caches.  So every line
 * written goes out before the invalidation that tells the engine to read it.
 * The invalidation queue is always snooped, and AMD's page walks snoop while a
 * DTE's SD is clear, which this kernel never sets: neither is flushed.
 *
 * ⚠️ Asked of the engines each time rather than recorded once, so that the
 * answer does not depend on whether the vendor or the units were recorded
 * first.  flush_forced is the check's, below.
 */
static int		flush_forced;
static uint64_t		lines_flushed;

int iommu_tables_uncached(void)
{
	if (flush_forced)
		return 1;
	if (found_vendor != IOMMU_INTEL)
		return 0;
	for (unsigned i = 0; i < nunits; i++)
		if (units[i].answered && !units[i].coherent_walk)
			return 1;
	return 0;
}

uint64_t iommu_table_lines_flushed(void)
{
	return lines_flushed;
}

/*
 * 🔴 ONE 16-BYTE STORE (#598's C20), for an entry an engine may be reading:
 * Intel's context entry -- "software performing an SSPTPTR or Translation
 * Type (TT) field update must use a 16-Byte aligned atomic operation" (VT-d
 * Rev 5.20 §6.2.2.1) -- or an interrupt remapping entry, which VT-d hardware
 * reads whole "as software may change the contents of the IRTE atomically"
 * (§5.1.4), and AMD's 128-bit one (#659), whose RemapEn is in one half and
 * whose vector and destination's high byte are in the other (Rev 3.11
 * Figure 19).  Written as two stores, a present entry is, between them, an
 * entry nobody wrote.  On a processor without the instruction it answers no,
 * and nothing is written.
 */
int iommu_store_entry16(volatile uint64_t *at, const uint64_t e[2])
{
	volatile struct atomic128 *slot = (volatile struct atomic128 *)at;
	struct atomic128 was, now = { e[0], e[1] };

	if (!cpu_has_cmpxchg16b())
		return 0;
	was.lo = slot->lo;
	was.hi = slot->hi;
	while (!atomic_cmpxchg128(slot, &was, now))
		;
	return 1;
}

/* One line out of the caches; the fence orders it before what follows. */
void iommu_flush_line(const volatile void *p)
{
	__asm__ volatile("clflush %0" : : "m"(*(const volatile uint8_t *)p)
			 : "memory");
	__asm__ volatile("mfence" : : : "memory");
	lines_flushed++;
}

/* A table entry written, out of the caches if an engine reads memory. */
void iommu_table_written(const volatile void *entry)
{
	if (iommu_tables_uncached())
		iommu_flush_line(entry);
}

/* A whole table written -- zeroed, or built -- every line of it. */
void iommu_table_frame_written(uint64_t pa)
{
	volatile uint8_t *f = (volatile uint8_t *)table_at(pa);

	if (!iommu_tables_uncached())
		return;
	for (unsigned off = 0; off < 4096u; off += 64u)
		iommu_flush_line(f + off);
}

/*
 * A frame for a page table, from whichever allocator owns physical memory
 * right now.
 *
 * 🔥 pmap_table_frame() AND NOT boot_frame_alloc(), and the difference is the
 * whole reason stage 3d could not have been written by copying stage 3b.  The
 * boot allocator is EMPTY after vm_page_bootstrap(): the VM takes every
 * remaining page through pmap_next_page(), which on this machine *is*
 * boot_frame_alloc().  A domain built during the boot self-test therefore
 * works, and the same code called from a device_dma_alloc RPC gets zero and
 * maps half a range.
 *
 * 🔑 THE CLASS WAS ALREADY NAMED, one file over.  pmap_create()'s comment
 * calls it "asks the boot allocator for a frame after the VM has taken it
 * over" and lists its three members -- pmap_create itself, the large-page
 * split in pmap/map.c, and pv_alloc() in pmap/pv.c.  This is the fourth, and
 * it was going to join by being called at a new time rather than by being
 * written wrongly: the line was correct for every caller it had.
 */
static uint64_t domain_frame(void)
{
	return pmap_table_frame();
}

int iommu_domain_create(struct iommu_domain *d, enum iommu_vendor vendor,
			uint16_t id, unsigned levels)
{
	if (vendor == IOMMU_NONE || levels < 2 || levels > 5)
		return 0;

	d->root = domain_frame();
	if (d->root == 0)
		return 0;
	iommu_table_frame_written(d->root);	/* zeroed by the processor */

	d->vendor = vendor;
	d->levels = levels;
	d->id = id;
	d->frames = 1;
	d->pages = 0;
	return 1;
}

int iommu_domain_map(struct iommu_domain *d, uint64_t iova, uint64_t pa,
		     uint64_t size, int read, int write)
{
	if (d->root == 0 || size == 0)
		return 0;

	/*
	 * ⚠️ Refused rather than rounded.  A caller that asked to map half a
	 * page meant something, and mapping the whole one would grant a device
	 * reach over memory the caller never named.
	 */
	if (((iova | pa | size) & 0xFFFULL) != 0)
		return 0;

	/*
	 * 🔴 AND NOTHING MAY EVER TRANSLATE INTO THE INTERRUPT RANGE.  Both
	 * vendors say so in their own words -- see the citations in
	 * <cpu/iommu_backend.h> -- and the reason is worse than a rule: that
	 * range is the local APIC's, so a domain that mapped a device onto it
	 * would let the device raise interrupts by writing its own DMA buffer.
	 * Refused here, where every mapping passes, rather than trusted to
	 * every future caller.
	 */
	if (pa + size > IOMMU_INTERRUPT_RANGE_BASE
	    && pa <= IOMMU_INTERRUPT_RANGE_LIMIT)
		return 0;

	for (uint64_t off = 0; off < size; off += 4096) {
		uint64_t here = iova + off;
		uint64_t table = d->root;
		unsigned level = d->levels;

		/*
		 * Down to the bottom, building the road where there is none.
		 * The descent reads each entry through the same decoder the
		 * walk uses, so a directory this loop cannot understand is one
		 * the walk could not have understood either.
		 */
		while (level > 1) {
			volatile uint64_t *entries = table_at(table);
			unsigned index = level_index(here, level);
			struct iommu_pt_step step;
			uint64_t below;

			if (pt_decode(d->vendor, entries[index], level,
				      &step)) {
				/*
				 * ⚠️ A translation here is a large page over
				 * this address, and mapping inside it means
				 * splitting it.  Refused: nothing here builds
				 * one, so the split would be code no boot runs
				 * -- and a splitter that is wrong leaves a
				 * device reaching the memory either side.
				 */
				if (step.level == 0)
					return 0;

				table = step.next;
				level = step.level;
				continue;
			}

			below = domain_frame();
			if (below == 0)
				return 0;
			iommu_table_frame_written(below);

			d->frames++;
			entries[index] = pt_pde(d->vendor, below, level - 1u);
			iommu_table_written(&entries[index]);
			table = below;
			level--;
		}

		table_at(table)[level_index(here, 1)]
			= pt_pte(d->vendor, pa + off, read, write);
		iommu_table_written(&table_at(table)[level_index(here, 1)]);
		d->pages++;
	}

	return 1;
}

/*
 * #610: clear what [iova, iova + size) maps, and nothing else.
 *
 * 🔴 BY THE ADDRESSES THE DEVICE WAS GIVEN, AND NO FRAME.  Every unmap went
 * through iommu_domain_map() with no access, which wants a frame and holds it
 * to the interrupt range -- and the revoke of a scatter-gather grant handed it
 * the grant's first frame with the grant's whole size, a range nobody mapped:
 * a buffer whose first frame lay within that size below 0xFEE00000 was
 * refused, nothing was unmapped, and its pages were freed with every one of
 * them still mapped.  Taking a mapping away makes nothing reachable, so there
 * is nothing for that guard to keep out here.
 *
 * And no road is built: a level with nothing under it maps nothing there, where
 * the old unmap allocated tables to clear an entry that never was.  Each entry
 * cleared goes out of the caches as a mapping's does (#598's C7), and counts
 * as a page entry written.
 */
static int domain_unmap(struct iommu_domain *d, uint64_t iova, uint64_t size)
{
	if (d->root == 0 || size == 0 || ((iova | size) & 0xFFFULL) != 0)
		return 0;

	for (uint64_t off = 0; off < size; off += 4096) {
		uint64_t here = iova + off;
		uint64_t table = d->root;
		unsigned level = d->levels;
		int none = 0;

		while (level > 1) {
			volatile uint64_t *entries = table_at(table);
			struct iommu_pt_step step;

			if (!pt_decode(d->vendor,
				       entries[level_index(here, level)], level,
				       &step)) {
				none = 1;
				break;
			}
			/* A large page over it: nothing here builds one. */
			if (step.level == 0)
				return 0;
			table = step.next;
			level = step.level;
		}
		if (none)
			continue;

		table_at(table)[level_index(here, 1)] = 0;
		iommu_table_written(&table_at(table)[level_index(here, 1)]);
		d->pages++;
	}

	return 1;
}

int iommu_domain_walk(const struct iommu_domain *d, uint64_t iova,
		      uint64_t *pa, int *read, int *write)
{
	uint64_t table = d->root;
	unsigned level = d->levels;
	int r = 1, w = 1;

	if (d->root == 0)
		return 0;

	/*
	 * ⚠️ Bounded by the depth, and the bound cannot be reached: every step
	 * either ends the walk or moves to a strictly lower level, which the
	 * decoders enforce.  It is written as a bound anyway so that a decoder
	 * which ever stopped enforcing that stops this walk instead of the
	 * machine.
	 */
	for (unsigned step_count = 0; step_count < d->levels; step_count++) {
		struct iommu_pt_step step;
		uint64_t entry = table_at(table)[level_index(iova, level)];

		if (!pt_decode(d->vendor, entry, level, &step))
			return 0;

		/*
		 * Both vendors AND permission down the whole walk, so a
		 * directory that withholds one withholds it from everything
		 * below.  Accumulated here rather than in the decoders because
		 * it is the one rule the two formats state identically.
		 */
		r &= step.read;
		w &= step.write;

		if (step.level == 0) {
			*pa = step.next | (iova & (iommu_level_span(level) - 1ULL));
			*read = r;
			*write = w;
			return 1;
		}

		/*
		 * 🔴 Levels the entry skipped must have been chosen by address
		 * bits that are zero -- AMD Rev 3.11 §2.2.3, "if a translation
		 * skips levels and any of the skipped virtual address bits are
		 * non-zero, translation terminates with an IO_PAGE_FAULT".
		 *
		 * 🔑 Without this the walk would arrive at the table below
		 * having never consumed the bits that chose it, index it with
		 * the wrong ones, and land on a real entry.  The answer would
		 * be a physical address, wrong, and shaped exactly like a right
		 * one.  Intel cannot express a skip, so this is never true
		 * there -- which is why the check that exercises it reports one
		 * vendor and not two.
		 */
		if (step.level + 1u != level) {
			/*
			 * The levels passed over are step.level+1 up to
			 * level-1, and the bits they would have been indexed
			 * by are everything below this level's own down to
			 * where the next one starts.
			 */
			uint64_t skipped = iommu_level_span(level)
					 - iommu_level_span(step.level + 1u);

			if ((iova & skipped) != 0)
				return 0;
		}

		/*
		 * ⚠️ The next level comes from the ENTRY and not from level-1.
		 * On AMD the entry is where the answer lives, and a walk that
		 * counted down instead of reading would be right on every table
		 * this kernel builds and wrong on one built by anything else.
		 */
		table = step.next;
		level = step.level;
	}

	return 0;
}

/*
 * ── And the check that all of the above is worth anything ────────────
 *
 * Build a table for each vendor, map a range into it, walk every page back.
 *
 * 🔴 BOTH VENDORS ON EVERY MACHINE.  A page table is arithmetic and memory,
 * and nothing here needs an engine -- so the AMD format is built and walked on
 * Intel hardware and on machines with no remapping hardware at all.  The
 * alternative is that each format is only ever exercised where its silicon is,
 * which means the format that is wrong is the one this machine cannot run.
 *
 * The cost is twelve frames and about four thousand memory reads, once, at
 * boot, on every board.
 */
#define	PT_CHECK_LEVELS		4u
#define	PT_CHECK_PAGES		1025u
#define	PT_CHECK_PA_BASE	0x00000000AB000000ULL

/*
 * 🔴 A DIFFERENT INDEX AT EVERY LEVEL, AND NONE OF THEM ZERO.  A range starting
 * at zero has every index zero, so a walk with the shift wrong at one level
 * reads entry zero of the right table and answers correctly.  This one puts 5,
 * 4, 3 and 2 at levels 4 down to 1, so a wrong shift lands somewhere empty --
 * where the walk alone has it wrong.  The builder and the walk take theirs from
 * one function, and what sees that one wrong is check_places() below (#610).
 */
static uint64_t check_iova(void)
{
	uint64_t v = 0;

	for (unsigned l = 1; l <= PT_CHECK_LEVELS; l++)
		v |= (uint64_t)(l + 1u) << (12u + 9u * (l - 1u));

	return v;
}

/*
 * 🔴 REVERSED, so that the mapping is not a function of the address.  An
 * identity map cannot tell a walk that read the tables from a walk that
 * returned its own argument, and an offset cannot tell it from one that added a
 * constant.  Running backwards, the only way to get the right answer is to have
 * read the entry.
 */
static uint64_t check_pa(unsigned page)
{
	return PT_CHECK_PA_BASE
	     + (uint64_t)(PT_CHECK_PAGES - 1u - page) * 4096u;
}

/* Every third page read-only, so the permission bits are carried, not assumed. */
static int check_write(unsigned page)
{
	return (page % 3u) != 0u;
}

static int pt_ablate(enum iommu_vendor vendor, unsigned kind, unsigned level,
		     uint64_t *entry)
{
	if (vendor == IOMMU_INTEL)
		return iommu_vtd_pt_ablate(kind, level, entry);

	return iommu_amd_pt_ablate(kind, level, entry);
}

/* Where one address's entry lives at a given level, or nothing. */
static volatile uint64_t *entry_at(const struct iommu_domain *d, uint64_t iova,
				   unsigned want_level)
{
	uint64_t table = d->root;
	unsigned level = d->levels;

	while (level > want_level) {
		struct iommu_pt_step step;

		if (!pt_decode(d->vendor,
			       table_at(table)[level_index(iova, level)],
			       level, &step))
			return 0;

		if (step.level == 0)
			return 0;

		table = step.next;
		level = step.level;
	}

	if (level != want_level)
		return 0;

	return &table_at(table)[level_index(iova, level)];
}

/*
 * The damage, and what it should do.  `answers' is whether a walk still
 * produces an address afterwards -- which is the whole difficulty with these
 * structures: two of the three mistakes below leave the walk succeeding, at a
 * different place, with nothing anywhere to say so.
 */
static const struct {
	unsigned	kind;
	unsigned	level;
	int		answers;
} pt_ablations[] = {
	{ IOMMU_ABLATE_ROAD_IS_DESTINATION,	2, 1 },
	{ IOMMU_ABLATE_DENY_ON_THE_ROAD,	2, 1 },
	{ IOMMU_ABLATE_SKIP_A_LEVEL,		3, 0 },
};

static int pt_skip(enum iommu_vendor vendor, uint64_t next_table_pa,
		   unsigned next_level, uint64_t *entry)
{
	if (vendor == IOMMU_INTEL)
		return iommu_vtd_pt_skip(next_table_pa, next_level, entry);

	return iommu_amd_pt_skip(next_table_pa, next_level, entry);
}

/*
 * ── Skipping a level, the legal way and the illegal one ──────────────
 *
 * 🔴 ONE SKIP THAT MUST BE FOLLOWED, AND ONE THAT MUST BE REFUSED, and neither
 * means anything without the other.
 *
 *	Without the accepted one, a walk that takes the next level from
 *	`level - 1' instead of from the entry passes everything: no table this
 *	kernel builds skips, and the ablation that skips wrongly is expected to
 *	be refused anyway.  A walker that refused all skipping would score
 *	perfectly.
 *
 *	Without the refused one, the rule that skipped address bits must be
 *	zero -- AMD Rev 3.11 §2.2.3 -- is a guard that never fires.  It was
 *	exactly that when this was first written: removing it changed no
 *	answer, because the walk it should have stopped ran into an entry that
 *	refused it for an unrelated reason.
 *
 * So the illegal skip is aimed at a page that IS there.  Then the only thing
 * standing between the walk and a plausible wrong physical address is the rule
 * being tested.
 *
 * ⚠️ Neither address is 2-Mbyte aligned, and neither has a zero index at the
 * level below the skip.  Both are ways a walk that lost a level lands on
 * something that happens to be right.
 */
#define	PT_CHECK_SKIP_PA	0x00000000AC001000ULL
#define	PT_CHECK_DECOY_PA	0x00000000AD002000ULL

static unsigned check_skipping(struct iommu_domain *d, uint64_t probe,
			       unsigned *walked)
{
	uint64_t under = check_iova() & ~(iommu_level_span(3) - 1ULL);
	uint64_t over_zeros = under | (7ULL << 12);

	/*
	 * The decoy sits at the index the illegal walk would use: `probe' has
	 * bits 20:12 of its own, and this is the page they would find in the
	 * table the skip arrives at.  Without it the illegal walk stops on an
	 * empty entry and the rule under test never gets a turn.
	 */
	uint64_t decoy = under | (probe & (iommu_level_span(2) - 1ULL));

	volatile uint64_t *directory;
	struct iommu_pt_step step;
	uint64_t below, saved, skipping, pa = 0;
	int read = 0, write = 0;
	unsigned bad = 0;

	if (!iommu_domain_map(d, over_zeros, PT_CHECK_SKIP_PA, 4096u, 1, 1)
	    || !iommu_domain_map(d, decoy, PT_CHECK_DECOY_PA, 4096u, 1, 1))
		return 1;

	/* The bottom table, found before the road to it is rewritten. */
	{
		volatile uint64_t *middle = entry_at(d, over_zeros, 2);

		if (middle == 0 || !pt_decode(d->vendor, *middle, 2, &step)
		    || step.level != 1)
			return 1;

		below = step.next;
	}

	directory = entry_at(d, over_zeros, 3);
	if (directory == 0)
		return 1;

	saved = *directory;

	if (!pt_skip(d->vendor, below, 1u, &skipping))
		return 0;

	*directory = skipping;

	/* The legal one: the skipped bits are zero, so the page is found. */
	(*walked)++;
	if (!iommu_domain_walk(d, over_zeros, &pa, &read, &write)
	    || pa != PT_CHECK_SKIP_PA || !read || !write)
		bad++;

	/*
	 * 🔴 And the illegal one through the SAME entry: `probe' has a nonzero
	 * index at the level being skipped, so the walk must refuse -- with a
	 * mapped page waiting at the far end for it to find if it does not.
	 */
	(*walked)++;
	if (iommu_domain_walk(d, probe, &pa, &read, &write))
		bad++;

	*directory = saved;
	(*walked)++;
	if (!iommu_domain_walk(d, over_zeros, &pa, &read, &write)
	    || pa != PT_CHECK_SKIP_PA)
		bad++;

	return bad;
}

/*
 * #610: and where a page's entries must be, level by level, written out.
 *
 * 🔴 WHAT THE TABLES SAY TO AN ENGINE, WHICH HAS NO level_index().  That one
 * function builds the tables and walks them, so with two of its levels swapped
 * it put every entry where the wrong bits of the address say, read it back by
 * the same wrong bits, and agreed with itself on all thousand pages -- while a
 * device's own walk would have found nothing, or another page.  An engine takes
 * bits 47:39 of the address at level 4, 38:30 at 3, 29:21 at 2 and 20:12 at 1
 * (AMD Rev 3.11 Table 15, Intel Rev 5.20 §3.6); these are check_iova()'s pages
 * on either side of each end of a bottom table, and the last.
 */
static const struct {
	unsigned	page;
	unsigned	index[PT_CHECK_LEVELS];		/* level 4's first */
} pt_places[] = {
	{    0, { 5, 4, 3,   2 } },
	{  509, { 5, 4, 3, 511 } },
	{  510, { 5, 4, 4,   0 } },
	{ 1021, { 5, 4, 4, 511 } },
	{ 1022, { 5, 4, 5,   0 } },
	{ 1024, { 5, 4, 5,   2 } },
};

static unsigned check_places(const struct iommu_domain *d, unsigned *walked)
{
	unsigned bad = 0;

	for (unsigned i = 0; i < sizeof(pt_places) / sizeof(pt_places[0]);
	     i++) {
		uint64_t at = d->root;
		int found = 1;

		for (unsigned n = 0; found && n < PT_CHECK_LEVELS; n++) {
			unsigned level = PT_CHECK_LEVELS - n;
			struct iommu_pt_step step;

			found = pt_decode(d->vendor,
					  table_at(at)[pt_places[i].index[n]],
					  level, &step)
				&& step.level == level - 1u;
			if (found)
				at = step.next;
		}
		(*walked)++;
		if (!found || at != check_pa(pt_places[i].page))
			bad++;
	}
	return bad;
}

static unsigned check_one_vendor(enum iommu_vendor vendor, unsigned *walked)
{
	struct iommu_domain d;
	uint64_t base = check_iova();
	uint64_t probe = base + 4096u;		/* page 1: writable */
	uint64_t good_pa = 0;
	int good_read = 0, good_write = 0;
	unsigned bad = 0;

	if (!iommu_domain_create(&d, vendor, IOMMU_DOMAIN_PASSTHROUGH + 1u,
				 PT_CHECK_LEVELS))
		return 1;

	for (unsigned i = 0; i < PT_CHECK_PAGES; i++)
		if (!iommu_domain_map(&d, base + (uint64_t)i * 4096u,
				      check_pa(i), 4096u, 1, check_write(i)))
			return 1;

	for (unsigned i = 0; i < PT_CHECK_PAGES; i++) {
		uint64_t pa = 0;
		int read = 0, write = 0;

		(*walked)++;
		if (!iommu_domain_walk(&d, base + (uint64_t)i * 4096u,
				       &pa, &read, &write)
		    || pa != check_pa(i) || !read
		    || write != check_write(i))
			bad++;
	}

	bad += check_places(&d, walked);		/* #610 */

	/*
	 * 🔴 AND ONE ADDRESS THAT WAS NEVER MAPPED, WHICH MUST NOT ANSWER.
	 * Every check above is a walk that succeeds, and a walk that answered
	 * for everything would pass all thousand of them.  The page below the
	 * range is in a table that exists, so this asks about an empty entry
	 * and not about an empty table.
	 */
	{
		uint64_t pa = 0;
		int read = 0, write = 0;

		(*walked)++;
		if (iommu_domain_walk(&d, base - 4096u, &pa, &read, &write))
			bad++;
	}

	/*
	 * 🔴 AND A MAPPING ONTO THE INTERRUPT RANGE MUST BE REFUSED.  Both
	 * vendors forbid it in their own words, and the consequence of allowing
	 * it is a device that raises interrupts by writing its own buffer.
	 * Asked at three places: one page below the range, which is legal; the
	 * first page of it; and a range that merely overlaps its end.
	 */
	{
		uint64_t away = base + (uint64_t)PT_CHECK_PAGES * 4096u;

		if (!iommu_domain_map(&d, away, IOMMU_INTERRUPT_RANGE_BASE
					       - 4096u, 4096u, 1, 1))
			bad++;
		if (iommu_domain_map(&d, away + 4096u,
				     IOMMU_INTERRUPT_RANGE_BASE, 4096u, 1, 1))
			bad++;
		if (iommu_domain_map(&d, away + 8192u,
				     IOMMU_INTERRUPT_RANGE_LIMIT + 1u - 4096u,
				     8192u, 1, 1))
			bad++;
	}

	if (!iommu_domain_walk(&d, probe, &good_pa, &good_read, &good_write))
		return bad + 1u;

	for (unsigned a = 0; a < sizeof(pt_ablations) / sizeof(pt_ablations[0]);
	     a++) {
		volatile uint64_t *slot
			= entry_at(&d, probe, pt_ablations[a].level);
		uint64_t saved, damaged, pa = 0;
		int read = 0, write = 0, answered;

		if (slot == 0) {
			bad++;
			continue;
		}

		saved = *slot;
		damaged = saved;

		/*
		 * 🔑 A format that cannot express a mistake cannot make it.
		 * Intel has no field with which to skip a level, so it has no
		 * way to skip one wrongly, and that case is AMD's alone.
		 */
		if (!pt_ablate(vendor, pt_ablations[a].kind,
			       pt_ablations[a].level, &damaged))
			continue;

		*slot = damaged;
		(*walked)++;
		answered = iommu_domain_walk(&d, probe, &pa, &read, &write);

		if (answered != pt_ablations[a].answers)
			bad++;
		else if (answered && pa == good_pa && read == good_read
			 && write == good_write)
			bad++;		/* the damage changed nothing */

		/*
		 * ⚠️ And put it back, then walk again.  Without this the check
		 * would leave a table it had broken and could not say whether
		 * the walk noticed the damage or had simply stopped working.
		 */
		*slot = saved;
		(*walked)++;
		if (!iommu_domain_walk(&d, probe, &pa, &read, &write)
		    || pa != good_pa || read != good_read
		    || write != good_write)
			bad++;
	}

	return bad + check_skipping(&d, probe, walked);
}

/*
 * #598's C7, asked of a scratch domain: with an engine that reads its tables
 * from memory, every line of every new table and every entry written must
 * have left the caches -- 64 lines a frame, the root's included, one for each
 * directory entry that links a new table, and one for each page entry.  Forced
 * on for the question, so the answer does not depend on the board.  What a
 * boot can show is that the flushes are made; QEMU models no caches, so not
 * that they were needed.
 */
int iommu_flush_check(unsigned *expected, unsigned *made)
{
	struct iommu_domain d;
	uint64_t before = lines_flushed;
	int ok;

	flush_forced = 1;
	ok = iommu_domain_create(&d, IOMMU_INTEL, 1, 4)
	     && iommu_domain_map(&d, 0x40000000ULL, 0x200000ULL, 4096u, 1, 1);
	flush_forced = 0;

	*expected = ok ? d.frames * 64u + (d.frames - 1u) + d.pages : 0;
	*made = (unsigned)(lines_flushed - before);
	return ok && *made == *expected;
}

int iommu_domain_check(unsigned *walked, unsigned *wrong)
{
	unsigned n = 0, bad = 0;

	bad += check_one_vendor(IOMMU_INTEL, &n);
	bad += check_one_vendor(IOMMU_AMD, &n);

	if (walked)
		*walked = n;
	if (wrong)
		*wrong = bad;

	return bad == 0;
}

/*
 * ── The fault decode, against the figures ────────────────────────────
 *
 * 🔴 THE ONLY CHECK THIS CODE CAN GET, ON ALMOST EVERY BOOT.  A fault record
 * is read exactly when something has already gone wrong, and a machine whose
 * drivers behave produces none at all -- so without this the reader would be
 * exercised for the first time on the day it was needed, which is the day
 * nobody wants to be debugging it.
 *
 * The words below are written from Rev 5.20 Figure 11-15 and Rev 3.11 Figure
 * 56 by hand, and several are words neither engine we can run would produce.
 */
struct fault_case {
	const char		*what;
	int			 amd;
	uint64_t		 lo;
	uint64_t		 hi;
	int			 decodes;
	uint64_t		 address;
	uint16_t		 source;
	uint16_t		 domain;
	uint8_t			 reason;
	uint8_t			 kind;
	uint8_t			 write;
	uint32_t		 index;
};

static const struct fault_case fault_cases[] = {
	/*
	 * Intel, a write refused for want of write permission at
	 * 0x00000000deadb000, from 00:1f.2 -- which is q35's own AHCI, and the
	 * device this issue exists to put behind a domain.
	 *
	 * F set, T1=T2=0 (write), FR=5, SID=0x00FA.
	 */
	{ "intel, write denied", 0,
	  0x00000000deadb000ULL,
	  (1ULL << 63) | (0x05ULL << 32) | 0x00FAULL,
	  1, 0x00000000deadb000ULL, 0x00FA, IOMMU_FAULT_NO_DOMAIN,
	  0x05, IOMMU_FAULT_PAGE, 1, IOMMU_FAULT_NO_INDEX },

	/*
	 * The same record with T1 set: a READ refused, and the ONLY difference
	 * in the whole word is bit 126.  A decode that dropped the type would
	 * pass every other assertion here.
	 */
	{ "intel, read denied", 0,
	  0x00000000deadb000ULL,
	  (1ULL << 63) | (1ULL << 62) | (0x06ULL << 32) | 0x00FAULL,
	  1, 0x00000000deadb000ULL, 0x00FA, IOMMU_FAULT_NO_DOMAIN,
	  0x06, IOMMU_FAULT_PAGE, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * 🔴 T1 CLEAR AND T2 SET IS A PAGE REQUEST, NOT A WRITE.  This is the
	 * case that fails on a reader carrying the pre-5.x single-bit T, and
	 * it cannot fail on any hardware we can run -- QEMU issues no page
	 * requests.
	 */
	{ "intel, page request (synthetic)", 0,
	  0x1000ULL,
	  (1ULL << 63) | (1ULL << 28) | (0x05ULL << 32) | 0x00FAULL,
	  1, 0x1000ULL, 0x00FA, IOMMU_FAULT_NO_DOMAIN,
	  0x05, IOMMU_FAULT_PAGE, 0, IOMMU_FAULT_NO_INDEX },

	/* And 11b, an AtomicOp, which is likewise not a read. */
	{ "intel, atomicop (synthetic)", 0,
	  0x1000ULL,
	  (1ULL << 63) | (1ULL << 62) | (1ULL << 28) | (0x06ULL << 32)
	  | 0x00FAULL,
	  1, 0x1000ULL, 0x00FA, IOMMU_FAULT_NO_DOMAIN,
	  0x06, IOMMU_FAULT_PAGE, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * 🔴 F CLEAR IS NOT A FAULT, whatever else the record holds.  Every
	 * other field here says "a write from 00:1f.2 was denied", and the
	 * answer must still be no -- this is the state of every unfaulted
	 * record on the machine, so a reader that got it wrong would report
	 * NFR+1 faults on the first poll of every boot.
	 */
	{ "intel, F clear", 0,
	  0x00000000deadb000ULL, (0x05ULL << 32) | 0x00FAULL,
	  0, 0, 0, 0, 0, 0, 0, IOMMU_FAULT_NO_INDEX },

	/* Ah is a ROOT entry's reserved field, and Ch is a page entry's. */
	{ "intel, root reserved", 0,
	  0x2000ULL, (1ULL << 63) | (0x0AULL << 32) | 0x0100ULL,
	  1, 0x2000ULL, 0x0100, IOMMU_FAULT_NO_DOMAIN,
	  0x0A, IOMMU_FAULT_ENTRY, 1, IOMMU_FAULT_NO_INDEX },
	{ "intel, page entry reserved", 0,
	  0x2000ULL, (1ULL << 63) | (0x0CULL << 32) | 0x0100ULL,
	  1, 0x2000ULL, 0x0100, IOMMU_FAULT_NO_DOMAIN,
	  0x0C, IOMMU_FAULT_PAGE, 1, IOMMU_FAULT_NO_INDEX },

	/* An engine that could not read its own table: neither of the above. */
	{ "intel, context unreadable", 0,
	  0x3000ULL, (1ULL << 63) | (0x09ULL << 32) | 0x0100ULL,
	  1, 0x3000ULL, 0x0100, IOMMU_FAULT_NO_DOMAIN,
	  0x09, IOMMU_FAULT_HARDWARE, 1, IOMMU_FAULT_NO_INDEX },

	/*
	 * ⚠️ The low twelve bits of FI are RsvdZ and the address is a PAGE
	 * address.  A record whose low bits are set is one the engine should
	 * not produce -- and a decode that let them through would hand a
	 * caller an address that is not the page that faulted.
	 */
	{ "intel, low bits are not address", 0,
	  0x0000000012345FFFULL, (1ULL << 63) | (0x05ULL << 32) | 0x00FAULL,
	  1, 0x0000000012345000ULL, 0x00FA, IOMMU_FAULT_NO_DOMAIN,
	  0x05, IOMMU_FAULT_PAGE, 1, IOMMU_FAULT_NO_INDEX },

	/*
	 * AMD, an IO_PAGE_FAULT for a page that is not present: PR clear, so
	 * the entry carries NO direction and the decode must not invent one
	 * out of RW -- which is set here precisely to catch a reader that does.
	 */
	{ "amd, page not present", 1,
	  (2ULL << 60) | (1ULL << 53) | (7ULL << 32) | 0x0102ULL,
	  0x00000000deadb000ULL,
	  1, 0x00000000deadb000ULL, 0x0102, 7,
	  0x2, IOMMU_FAULT_PAGE, 0, IOMMU_FAULT_NO_INDEX },

	/* Present, not a translation, not an interrupt, RW set: a write. */
	{ "amd, write denied", 1,
	  (2ULL << 60) | (1ULL << 53) | (1ULL << 52) | (7ULL << 32) | 0x0102ULL,
	  0x00000000deadb000ULL,
	  1, 0x00000000deadb000ULL, 0x0102, 7,
	  0x2, IOMMU_FAULT_PAGE, 1, IOMMU_FAULT_NO_INDEX },

	/* The same with RW clear: a read. */
	{ "amd, read denied", 1,
	  (2ULL << 60) | (1ULL << 52) | (7ULL << 32) | 0x0102ULL,
	  0x00000000deadb000ULL,
	  1, 0x00000000deadb000ULL, 0x0102, 7,
	  0x2, IOMMU_FAULT_PAGE, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * 🔴 GN SET MAKES D/P A PASID, NOT A DOMAIN.  The sixteen bits are
	 * identical and only this one says which they are, so a decode that
	 * ignored it would report a domain id that is somebody's PASID -- a
	 * number that looks exactly like an answer.
	 */
	{ "amd, guest address carries a pasid", 1,
	  (2ULL << 60) | (1ULL << 52) | (1ULL << 48) | (7ULL << 32) | 0x0102ULL,
	  0x1000ULL,
	  1, 0x1000ULL, 0x0102, IOMMU_FAULT_NO_DOMAIN,
	  0x2, IOMMU_FAULT_PAGE, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * An unusable device table entry is not a page fault -- and its
	 * record is not laid out as one (#681).  Figure 55 puts a PASID in
	 * +04[15:0], here 7, which a decode reading IO_PAGE_FAULT's fields
	 * would call domain 7; and its RW counts with TR and I clear and no
	 * PR, which has no bit here, so a write it is.
	 */
	{ "amd, illegal dte", 1,
	  (1ULL << 60) | (1ULL << 53) | (7ULL << 32) | 0x0102ULL, 0x4000ULL,
	  1, 0x4000ULL, 0x0102, IOMMU_FAULT_NO_DOMAIN,
	  0x1, IOMMU_FAULT_ENTRY, 1, IOMMU_FAULT_NO_INDEX },

	/*
	 * Nor is the engine failing to read the table at all.  Figure 57:
	 * +04[18:0] reserved, bit 20 S, and RW counting with TR and I clear.
	 * Here RW is set and S clear: a write, which a decode taking bit 20
	 * for PR would call no direction -- and no domain at all.
	 */
	{ "amd, device table hardware error", 1,
	  (3ULL << 60) | (1ULL << 53) | 0x0102ULL, 0x5000ULL,
	  1, 0x5000ULL, 0x0102, IOMMU_FAULT_NO_DOMAIN,
	  0x3, IOMMU_FAULT_HARDWARE, 1, IOMMU_FAULT_NO_INDEX },

	/*
	 * A page table the engine could not read: Figure 58 has D/P, here
	 * domain 9, and RW with TR and I clear and no PR (#681).
	 */
	{ "amd, page table hardware error", 1,
	  (4ULL << 60) | (1ULL << 53) | (9ULL << 32) | 0x0102ULL, 0x9000ULL,
	  1, 0x9000ULL, 0x0102, 9,
	  0x4, IOMMU_FAULT_HARDWARE, 1, IOMMU_FAULT_NO_INDEX },

	/*
	 * 🔴 THE TWO COMMAND ERRORS NAME NO DEVICE (#681).  Figures 59 and
	 * 60: +00 is reserved, and the address is the command's, or where the
	 * engine was reading commands.  A decode that read them as page
	 * faults charged 00:00.0 with a refused transfer at the address of a
	 * command of this kernel's own.
	 */
	{ "amd, illegal command", 1,
	  5ULL << 60, 0x7000ULL,
	  1, 0x7000ULL, 0, IOMMU_FAULT_NO_DOMAIN,
	  0x5, IOMMU_FAULT_COMMAND, 0, IOMMU_FAULT_NO_INDEX },
	{ "amd, command hardware error", 1,
	  (6ULL << 60) | (1ULL << 57), 0x8000ULL,
	  1, 0x8000ULL, 0, IOMMU_FAULT_NO_DOMAIN,
	  0x6, IOMMU_FAULT_COMMAND, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * 🔴 AN ALL-ZERO ENTRY IS NOT AN EVENT.  This is what an unwritten
	 * ring slot reads as, and the ring is ordinary memory -- so a decode
	 * that accepted event code 0000b would turn every empty slot into a
	 * fault at address zero from device 0000.
	 */
	{ "amd, empty ring slot", 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * A code no figure assigns.  Reported with its raw number and no
	 * reading -- inventing a kind for an event this kernel does not
	 * understand would be worse than saying so -- and with no domain, its
	 * fields being nobody's to read.
	 *
	 * ⚠️ 1111b, and not the 1010b this case used (#681): Figure 66 gives
	 * 1010b to EVENT_COUNTER_ZERO, Table 42's row listing it as 1001b
	 * beside INVALID_PPR_REQUEST is the typo, and 1011b to 1110b are the
	 * guest, vIOMMU and RMP events of Figures 67 to 70.
	 */
	{ "amd, reserved event code (synthetic)", 1,
	  (0xFULL << 60) | 0x0102ULL, 0x6000ULL,
	  1, 0x6000ULL, 0x0102, IOMMU_FAULT_NO_DOMAIN,
	  0xF, IOMMU_FAULT_UNKNOWN, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * ── Interrupts refused (#598), from Rev 5.20 Table 15 and §11.4.7.6,
	 * and Rev 3.11 Table 57 ──
	 *
	 * 🔴 25h WITH SOMETHING IN FI.  The field is undefined for this reason,
	 * so the decode must report no entry whatever the low word holds -- the
	 * bits here are what a reader that always took 63:48 would turn into
	 * entry 5.  This is the refusal #598 sets out to provoke: a message in
	 * compatibility format while those are blocked, from 00:04.0.
	 */
	{ "intel, compatibility format blocked", 0,
	  (5ULL << 48) | 0xdead000ULL,
	  (1ULL << 63) | (0x25ULL << 32) | 0x0020ULL,
	  1, 0, 0x0020, IOMMU_FAULT_NO_DOMAIN,
	  0x25, IOMMU_FAULT_INTERRUPT, 0, IOMMU_FAULT_NO_INDEX },

	/* 22h names its entry: the one that was not present, here 5. */
	{ "intel, entry not present", 0,
	  5ULL << 48,
	  (1ULL << 63) | (0x22ULL << 32) | 0x0020ULL,
	  1, 0, 0x0020, IOMMU_FAULT_NO_DOMAIN,
	  0x22, IOMMU_FAULT_INTERRUPT, 0, 5 },

	/*
	 * 26h, a device using an entry that names another source -- the
	 * refusal that makes remapping isolate at all.  The index has bit 15
	 * set, the one the request carries apart from the other fifteen.
	 *
	 * ⚠️ T1 and T2 are CLEAR, which on any other record means a write.
	 * Here they mean nothing, and the decode must not say write.
	 */
	{ "intel, source not accepted", 0,
	  0x8001ULL << 48,
	  (1ULL << 63) | (0x26ULL << 32) | 0x0020ULL,
	  1, 0, 0x0020, IOMMU_FAULT_NO_DOMAIN,
	  0x26, IOMMU_FAULT_INTERRUPT, 0, 0x8001 },

	/* 2Bh, refused because remapping is off where it is required. */
	{ "intel, remapping required and off (synthetic)", 0,
	  7ULL << 48,
	  (1ULL << 63) | (0x2BULL << 32) | 0x0020ULL,
	  1, 0, 0x0020, IOMMU_FAULT_NO_DOMAIN,
	  0x2B, IOMMU_FAULT_INTERRUPT, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * AMD: an IO_PAGE_FAULT with I set and PR clear -- an interrupt whose
	 * entry has RemapEn clear -- from 00:04.0 in domain 7, at the address
	 * it wrote.  RW is set to catch a reader that takes a direction from
	 * an interrupt; the specification gives one only when I is clear.
	 */
	{ "amd, interrupt blocked", 1,
	  (2ULL << 60) | (1ULL << 53) | (1ULL << 51) | (7ULL << 32) | 0x0020ULL,
	  0x00000000fee00000ULL,
	  1, 0x00000000fee00000ULL, 0x0020, 7,
	  0x2, IOMMU_FAULT_INTERRUPT, 0, IOMMU_FAULT_NO_INDEX },

	/* The same through the HyperTransport window, Table 3's other one. */
	{ "amd, interrupt blocked, hypertransport window", 1,
	  (2ULL << 60) | (1ULL << 51) | (7ULL << 32) | 0x0020ULL,
	  0x000000fdf8001000ULL,
	  1, 0x000000fdf8001000ULL, 0x0020, 7,
	  0x2, IOMMU_FAULT_INTERRUPT, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * 🔴 The window as a real engine wrote it: pavillion's, refusing the
	 * I/O APIC's pin (00:14.0) whose entry had been left empty, logged the
	 * address sign-extended from bit 39 (§2.2.5's FFFF_FFFD_F800_0000h),
	 * and before the 64-bit form was asked this read as a transfer (#598,
	 * 09/10/2026).  The line gave the device, the code and the address;
	 * I is set here because an interrupt is what the pin sends.
	 */
	{ "amd, the i/o apic's pin refused, as pavillion logged it", 1,
	  (2ULL << 60) | (1ULL << 51) | 0x00a0ULL,
	  0xfffffffdf8400000ULL,
	  1, 0xfffffffdf8400000ULL, 0x00a0, 0,
	  0x2, IOMMU_FAULT_INTERRUPT, 0, IOMMU_FAULT_NO_INDEX },

	/* I set one byte past the window's 64-bit form: not an interrupt. */
	{ "amd, i set just past the 64-bit hypertransport window", 1,
	  (2ULL << 60) | (1ULL << 51) | 0x00a0ULL,
	  0xfffffffdf9000000ULL,
	  1, 0xfffffffdf9000000ULL, 0x00a0, 0,
	  0x2, IOMMU_FAULT_PAGE, 0, IOMMU_FAULT_NO_INDEX },

	/*
	 * 🔴 A WORD AN ENGINE WE RUN DOES PRODUCE: QEMU 11.1.1's amd-iommu
	 * refusing 00:04.0's DMA with interrupts remapped too, read off a boot.
	 *  I is set and the address is zero, and an interrupt request is a
	 *  write to an
	 * interrupt address, so this is the memory request it was (#598).
	 */
	{ "amd, qemu's refused dma, i set and no address", 1,
	  0x200a000000000020ULL, 0,
	  1, 0, 0x0020, 0,
	  0x2, IOMMU_FAULT_PAGE, 0, IOMMU_FAULT_NO_INDEX },

	/* I set one byte past the interrupt range: not an interrupt either. */
	{ "amd, i set just past the interrupt range", 1,
	  (2ULL << 60) | (1ULL << 51) | (7ULL << 32) | 0x0020ULL,
	  0x00000000fef00000ULL,
	  1, 0x00000000fef00000ULL, 0x0020, 7,
	  0x2, IOMMU_FAULT_PAGE, 0, IOMMU_FAULT_NO_INDEX },
};

/*
 * ── Stage 3d: one domain per device ──────────────────────────────────
 *
 * A flat table, because there are as many entries as there are devices this
 * kernel drives and that is a handful.  ⚠️ Full is REPORTED and not grown: a
 * grant that cannot be recorded must fail, since the alternative is a device
 * that thinks it was granted memory and an engine that was never told.
 *
 * 🔴 A DEVICE'S DOMAIN ID IS ITS OWN (#610).  Two ids are never handed out:
 * zero, which Intel reserves on an engine that reports Caching Mode, and one,
 * IOMMU_DOMAIN_PASSTHROUGH, the domain every other device is in.  Nor is an id
 * a live domain carries, nor one an engine cannot hold (CAP.ND): both vendors
 * tag their caches by domain id, and entries that share one must share one
 * table (VT-d Rev 5.20 §9.3, DID; AMD 48882 Rev 3.11, DTE[DomainID]).  This
 * said the id started at one with pass-through at zero, and it gave the first
 * device domain pass-through's id, and a domain opened after a release the id
 * of one still live (domain_id_pick()).
 */
/*
 * One grant, so it can be taken back.
 *
 * 🔑 KEYED BY THE PHYSICAL ADDRESS, because that is what a free path holds:
 * device_dma_free is given a kernel address, extracts the frame under it, and
 * knows nothing about what any device was told.  The IOVA is what this
 * remembers FOR it.
 *
 * ⚠️ A scatter-gather grant is ONE record and not one per page -- its pages
 * get consecutive addresses, so the window is a base and a length like any
 * other, and `pa' is the first frame.  Without that a four-megabyte buffer
 * would fill this table a thousand times over.
 */
struct iommu_granted {
	uint64_t	pa;
	uint64_t	iova;
	uint64_t	size;

	/*
	 * #599: an identity domain's scatter-gather grant, page by page.  Its
	 * frames are mapped where they are, so the range [pa, pa + size) is
	 * not what was mapped, and a revoke that unmapped it would take pages
	 * this device was given by somebody else and leave these reachable.
	 * The grant keeps its own copy of the list (kalloc'd, `size' / 4096
	 * entries), so that the revoke undoes exactly what the grant did
	 * whoever calls it.  Zero for every other grant.
	 */
	uint64_t	*pages;

	/*
	 * #1179: the device it was made to, one of those whose domain this is,
	 * and what that may do with it, IOMMU_RESERVED_READ and _WRITE; and
	 * whether it is being taken back, and gives nobody anything any more.
	 */
	uint16_t	bdf;
	uint8_t		access;
	uint8_t		going;
};

/* A domain's, which is a device's, or a group's of a few. */
#define	IOMMU_MAX_GRANTS	32

/* #1181: what a bridge does not send up, first address to last. */
struct iommu_window {
	uint64_t		first, last;
};

/* As many as there can be claims, DEVICE_MAX_CLAIMS. */
#define	IOMMU_MAX_USERS	16

struct device_domain {
	/*
	 * #1179: whose it is, a device's or a group's (iommu_group_of()), and
	 * the devices among those that a driver has it for.  With none it is at
	 * rest (`regions'), or a check's own.
	 */
	uint16_t		group;
	uint16_t		user[IOMMU_MAX_USERS];
	unsigned		nusers;
	int			identity;	/* iova == pa, by request */
	unsigned		ngrants;
	struct iommu_granted	grants[IOMMU_MAX_GRANTS];
	struct iommu_domain	domain;

	/*
	 * #417: the low window's cursor -- where the next search starts, so
	 * that a freed range comes back only once the window has gone round.
	 */
	uint64_t		next_low;

	/*
	 * #610: the reserved regions that are its device's, a bit for each of
	 * `reserve', this machine's or a check's own.  With one its device must
	 * reach, a slot with no users is a device resting: its driver has gone,
	 * and it is in this domain still, the regions alone in it.
	 */
	uint32_t			regions;
	const struct iommu_reserved	*reserve;

	/* #1181: the bridges' windows its addresses go round, this machine's
	 * or a check's own. */
	const struct iommu_window	*windows;
	unsigned			nwindows;
};

_Static_assert(IOMMU_MAX_RESERVED <= 32, "a slot has a bit for each region");

/* The top of the RAM below 4 GiB, exclusive; zero closes the low window. */
static uint64_t			low_window_top;

void iommu_set_low_window(uint64_t top)
{
	low_window_top = top;
}

static struct iommu_window	machine_windows[IOMMU_MAX_WINDOWS];
static unsigned			nmachine_windows;

void iommu_avoid_window(uint64_t first, uint64_t last)
{
	struct iommu_window *w;

	/* The deepest table there is has five levels, 57 bits of address. */
	if (last >= 1ULL << 57)
		last = (1ULL << 57) - 1;
	if (first > last || last < IOMMU_IOVA_BASE)
		return;
	if (nmachine_windows < IOMMU_MAX_WINDOWS) {
		w = &machine_windows[nmachine_windows++];
		w->first = first;
		w->last = last;
		return;
	}
	w = &machine_windows[IOMMU_MAX_WINDOWS - 1];
	if (first < w->first)
		w->first = first;
	if (last > w->last)
		w->last = last;
}

static struct device_domain	device_domains[IOMMU_MAX_DEVICE_DOMAINS];
static unsigned			ndevice_domains;

const char *iommu_open_why(void)
{
	/*
	 * ⚠️ Many separate noes, and the truncation one is the one that would
	 * be missed.  A description that did not fit is a set of engines
	 * nobody programs, and iommu_truncated() says so -- promising
	 * isolation on such a machine would be promising it for the devices
	 * some unrecorded engine covers, which is the promise #432
	 * exists to make true rather than plausible.
	 */
	if (found_vendor == IOMMU_NONE || nunits == 0)
		return "this machine has no remapping hardware, or its firmware"
		       " does not say so";
	/*
	 * #684: and translation asked for, not merely on -- on AMD remapping
	 * interrupts turns the engine on with every device passing through,
	 * and that is not a request to confine anything.
	 */
	if (!translating || !translation_asked) {
		if (!iommu_dma_wanted())
			return iommu_interrupts_wanted()
			       ? "iommu=interrupts asked for it"
			       : "iommu=off asked for it";
		if (iommu_translation_declined() != 0)
			return iommu_translation_declined();
		if (!built.verified)
			return "this kernel's tables for its engines were not"
			       " built";
		return "an engine did not turn on";
	}
	if (truncated || !walk_exact)
		return "the tables that describe its engines were read in part";

	/*
	 * #684: and every engine translates.  An AMD engine with HATDis
	 * passes every device through and walks no table: a domain given to a
	 * device behind it would confine nothing.
	 */
	for (unsigned i = 0; i < nunits; i++)
		if (units[i].page_levels == 0)
			return "an engine translates nothing";

	for (unsigned i = 0; i < nunits; i++)
		if (!units[i].answered || units[i].register_va == 0)
			return "an engine did not answer";

	/*
	 * And on Intel the instruction a present context entry changes with
	 * (#598's C20): without it attach writes nothing, and a yes here would
	 * promise a confinement no device gets.
	 */
	if (found_vendor == IOMMU_INTEL && !cpu_has_cmpxchg16b())
		return "the processor has no 16-byte compare-and-exchange";

	return 0;
}

int iommu_can_isolate(void)
{
	return iommu_open_why() == 0;
}

/* #1179: the domain that `bdf' and all it is one device with are in, whether a
 * driver has it for one of them or it is at rest; or none. */
static struct device_domain *group_slot(uint16_t bdf)
{
	uint16_t group = iommu_group_of(bdf);

	for (unsigned i = 0; i < ndevice_domains; i++)
		if (device_domains[i].group == group)
			return &device_domains[i];

	return 0;
}

/* The domain that a driver has for `bdf', or none. */
static struct device_domain *domain_slot(uint16_t bdf)
{
	struct device_domain *s = group_slot(bdf);

	for (unsigned i = 0; s != 0 && i < s->nusers; i++)
		if (s->user[i] == bdf)
			return s;

	return 0;
}

int iommu_domain_confined(uint16_t bdf)
{
	int confined;

	mutex_lock(&iommu_domain_lock);
	confined = domain_slot(bdf) != 0;
	mutex_unlock(&iommu_domain_lock);
	return confined;
}

unsigned iommu_domain_count(void)
{
	unsigned n = 0;

	for (unsigned i = 0; i < ndevice_domains; i++)
		n += device_domains[i].nusers;
	return n;
}

/*
 * How deep a table this machine's engines will walk that holds the address
 * `reach', the highest of the device's reserved memory, or zero.
 *
 * ⚠️ The SHALLOWEST depth every engine supports, not the deepest.  A domain is
 * one table and a device may be behind any engine, so a depth one engine
 * cannot walk is a root pointer it refuses -- and a refused root pointer is
 * not a wrong translation, it is an engine that stops working with nothing to
 * read.
 */
static uint64_t depth_top(unsigned levels);		/* below, by domain_top() */

static unsigned levels_for(uint32_t common, uint64_t reach)
{
	/*
	 * 🔴 FROM THREE AND NOT FROM TWO, because the depth has to reach the
	 * addresses this kernel hands out.  Each level is nine bits over a
	 * twelve-bit page: two levels reach 30 bits and IOMMU_IOVA_BASE needs
	 * 33.  A two-level table would be built, verified, attached, and then
	 * refuse every address in the window it exists to translate -- which
	 * looks exactly like an engine that does not work.
	 *
	 * ⚠️ Shallowest of the ones that DO reach, not deepest: a level costs a
	 * frame and a memory access on every walk, and the space beyond 39 bits
	 * is space nothing here asks for -- but a device whose reserved memory
	 * lies there (#610).
	 */
	for (unsigned l = 3; l <= 5; l++)
		if ((common & (1u << l)) && depth_top(l) >= reach)
			return l;

	return 0;
}

static unsigned domain_levels(uint64_t reach)
{
	uint32_t common = 0xFFFFFFFFu;

	for (unsigned i = 0; i < nunits; i++)
		if (!unit_translates_nothing(i))	/* #684 */
			common &= units[i].page_levels;

	return levels_for(common, reach);
}

/*
 * #610: the ids every engine holds -- the fewest an Intel engine's CAP.ND says,
 * over every engine that answered, since a domain's context entry is written in
 * each; an AMD DTE carries sixteen bits, all of them software's, of which
 * domain_id_pick() leaves the last two.
 */
static unsigned domain_id_limit(void)
{
	unsigned limit = 65536u;

	if (found_vendor != IOMMU_INTEL)
		return limit;
	for (unsigned i = 0; i < nunits; i++)
		if (units[i].answered
		    && iommu_vtd_domain_ids(units[i].vendor_caps[0]) < limit)
			limit = iommu_vtd_domain_ids(units[i].vendor_caps[0]);
	return limit;
}

/*
 * #610: the id a new domain is given -- the lowest from IOMMU_DOMAIN_FIRST_ID
 * up that none of the `n' live domains in `slots' carries, none of the
 * `nretired' in `retired' is, and that is below `limit', or zero when there is
 * none, which is never an id this hands out.  A retired id is one an attach
 * could not take back for certain: an engine may still hold an entry naming it
 * with that attach's table (IOMMU_ATTACH_STUCK).  Nor is the id of the AMD
 * devices that are blocked handed out, or the one after it, which a fault that
 * names no domain is said to have.
 * domain_open() asks it of device_domains[], and the boot of tables of its own
 * (iommu_domain_id_check()).  It was `ndevice_domains + 1': one, pass-through's,
 * for the first device domain; and since a release moves the last slot into
 * the freed one, the next domain opened took the id of one still live.
 */
#define	IOMMU_DOMAIN_FIRST_ID	(IOMMU_DOMAIN_PASSTHROUGH + 1u)

static uint16_t domain_id_pick(const struct device_domain *slots, unsigned n,
			       const uint16_t *retired, unsigned nretired,
			       unsigned limit)
{
	for (unsigned id = IOMMU_DOMAIN_FIRST_ID;
	     id < limit && id < IOMMU_AMD_DOMAIN_CLOSED; id++) {
		unsigned i, k;

		for (i = 0; i < n && slots[i].domain.id != id; i++)
			;
		for (k = 0; k < nretired && retired[k] != id; k++)
			;
		if (i == n && k == nretired)
			return (uint16_t)id;
	}
	return 0;
}

/* #610: the ids retired so, for good; when full, no domain is opened again. */
static uint16_t	retired_ids[IOMMU_MAX_DEVICE_DOMAINS];
static unsigned	nretired_ids;

/*
 * ── #610: a device's reserved memory, in the domain it is given ──────
 *
 * What the tables say a device must go on reaching -- an RMRR, an IVMD with IR
 * or IW -- is mapped one to one into its domain before it is moved there: "the
 * second-stage translation structures for the respective devices are expected
 * to be set up to provide identity mapping for the specified reserved memory
 * regions" (VT-d Rev 5.20 §3.16).  It was recorded and printed, and mapped by
 * nothing, so the first grant to a USB controller or an integrated graphics
 * would have cut it off from the memory its firmware runs it in.
 *
 * 🔴 AND A DEVICE WHOSE REGIONS A DOMAIN CANNOT HOLD IS GIVEN NONE, rather than
 * one without them.  Its grants are refused, and it goes on as firmware left
 * it: unpoliced, and said to be.
 */

/* The regions of `rs' that are `bdf''s, a bit for each: its own, and all's. */
static uint32_t regions_of(const struct iommu_reserved *rs, unsigned n,
			   const struct iommu_scope *sc, uint16_t bdf)
{
	uint32_t mine = 0;

	for (unsigned i = 0; i < n; i++) {
		int its = rs[i].every;

		for (unsigned k = 0; !its && k < rs[i].scope_count; k++)
			its = scope_holds(&sc[rs[i].scope_first + k], 0,
					  (uint8_t)(bdf >> 8),
					  (uint8_t)((bdf >> 3) & 0x1F),
					  (uint8_t)(bdf & 7));
		if (its)
			mine |= 1u << i;
	}
	return mine;
}

/* #1179: and those of each of `many' ids: one domain holds them all. */
static uint32_t regions_of_all(const struct iommu_reserved *rs, unsigned n,
			       const struct iommu_scope *sc,
			       const uint16_t *ids, unsigned many)
{
	uint32_t all = 0;

	for (unsigned i = 0; i < many; i++)
		all |= regions_of(rs, n, sc, ids[i]);
	return all;
}

/* Region `i' where it is one of this device's, or zero. */
static const struct iommu_reserved *region_at(const struct device_domain *s,
					      unsigned i)
{
	return (s->regions & (1u << i)) != 0 ? &s->reserve[i] : 0;
}

/*
 * The first of this device's regions that [first, last] touches: one it must
 * reach, which its domain maps one to one, or with `never' one it must not.
 */
static const struct iommu_reserved *region_over(const struct device_domain *s,
						uint64_t first, uint64_t last,
						int never)
{
	for (unsigned i = 0; i < IOMMU_MAX_RESERVED; i++) {
		const struct iommu_reserved *r = region_at(s, i);

		if (r != 0 && (r->access == 0) == (never != 0)
		    && first <= region_last(r) && region_first(r) <= last)
			return r;
	}
	return 0;
}

/* The highest address this device must reach in its regions, or zero. */
static uint64_t regions_reach(const struct device_domain *s)
{
	uint64_t reach = 0;

	for (unsigned i = 0; i < IOMMU_MAX_RESERVED; i++) {
		const struct iommu_reserved *r = region_at(s, i);

		if (r != 0 && r->access != 0 && region_last(r) > reach)
			reach = region_last(r);
	}
	return reach;
}

/*
 * Why a domain whose addresses end at `top' cannot hold its device's regions,
 * and in *which the one in the way, or zero.
 *
 * ⚠️ Page by page and with no large page, four gibibytes of a region are a
 * million entries in two thousand frames: more than that is taken for a table
 * misread before it is taken for a device, since a mapping waits for its frames
 * with the domains locked.
 */
#define	REGION_MOST	(1ULL << 32)

static const char *regions_refused(const struct device_domain *s, uint64_t top,
				   unsigned *which)
{
	for (unsigned i = 0; i < IOMMU_MAX_RESERVED; i++) {
		const struct iommu_reserved *r = region_at(s, i);

		if (r == 0)
			continue;
		*which = i;
		if (r->limit < r->base)
			return "which ends before it begins";
		if (r->access == 0)
			continue;
		if (r->in_ram)
			return "which lies in memory this system hands out";
		if (region_first(r) <= IOMMU_INTERRUPT_RANGE_LIMIT
		    && region_last(r) >= IOMMU_INTERRUPT_RANGE_BASE)
			return "which touches the interrupt range";
		if (region_last(r) > top)
			return "which is past what every engine translates";
		if (region_last(r) - region_first(r) >= REGION_MOST)
			return "which is larger than a domain maps page by page";
		if (region_over(s, region_first(r), region_last(r), 1) != 0)
			return "some of which another region says is never to"
			       " be mapped";
	}
	return 0;
}

/*
 * Map this device's regions one to one, each with the access it asks.  Two of
 * them may share a page, by the pages' rounding if nothing else, and the page
 * then has what either asks.
 */
static int regions_map(struct device_domain *s)
{
	for (unsigned i = 0; i < IOMMU_MAX_RESERVED; i++) {
		const struct iommu_reserved *r = region_at(s, i);

		if (r == 0 || r->access == 0)
			continue;
		for (uint64_t at = region_first(r); at < region_last(r);
		     at += 4096u) {
			int read = 0, write = 0;
			uint64_t pa;

			if (!iommu_domain_walk(&s->domain, at, &pa, &read,
					       &write))
				read = write = 0;
			read |= (r->access & IOMMU_RESERVED_READ) != 0;
			write |= (r->access & IOMMU_RESERVED_WRITE) != 0;
			if (!iommu_domain_map(&s->domain, at, at, 4096u, read,
					      write))
				return 0;
		}
	}
	return 1;
}

/*
 * How many pages this device's regions are, one shared by two counted twice,
 * and in *held how many its domain maps one to one with the access they ask.
 */
static unsigned regions_pages(const struct device_domain *s, unsigned *held)
{
	unsigned n = 0;

	*held = 0;
	for (unsigned i = 0; i < IOMMU_MAX_RESERVED; i++) {
		const struct iommu_reserved *r = region_at(s, i);

		if (r == 0 || r->access == 0)
			continue;
		for (uint64_t at = region_first(r); at < region_last(r);
		     at += 4096u) {
			int read = 0, write = 0;
			uint64_t pa = 0;

			n++;
			if (iommu_domain_walk(&s->domain, at, &pa, &read, &write)
			    && pa == at
			    && (read || !(r->access & IOMMU_RESERVED_READ))
			    && (write || !(r->access & IOMMU_RESERVED_WRITE)))
				(*held)++;
		}
	}
	return n;
}

/* Below, by the placement that asks it first. */
static uint64_t domain_top(const struct device_domain *s, uint64_t limit);

/*
 * Make `s' the domain of a device with these regions of this machine's, as far
 * as its depth: the shallowest that holds them, or, where none does, one for
 * regions_refused() to say so of.  And answer what that says.
 */
static const char *regions_given(struct device_domain *s, uint32_t regions,
				 unsigned *which)
{
	s->reserve = reserved;
	s->regions = regions;
	s->domain.vendor = found_vendor;
	s->domain.levels = domain_levels(regions_reach(s));
	if (s->domain.levels == 0)
		s->domain.levels = domain_levels(0);
	return regions_refused(s, domain_top(s, ~0ULL), which);
}

/* A slot nobody's, for the boot's questions and, under the lock, a claim's. */
static struct device_domain	region_scratch;

const char *iommu_reserved_refusal(unsigned index)
{
	uint32_t regions;
	unsigned which;

	if (index >= nreserved)
		return 0;

	/* The region by itself, and those that forbid some of it to anybody. */
	regions = 1u << index;
	for (unsigned i = 0; i < nreserved; i++)
		if (reserved[i].every && reserved[i].access == 0)
			regions |= 1u << i;
	return regions_given(&region_scratch, regions, &which);
}

/*
 * Whether a refusal of this device's domain is still to be said.  Under
 * iommu_domain_lock.
 */
static int say_once(uint16_t bdf)
{
	static uint16_t	said[8];
	static unsigned	nsaid;

	for (unsigned k = 0; k < nsaid; k++)
		if (said[k] == bdf)
			return 0;
	if (nsaid == 8)
		return 0;
	said[nsaid++] = bdf;
	return 1;
}

/*
 * Create a device's domain and move it into it, in that order, atomically as
 * far as anything outside can tell: a slot is claimed only once both halves
 * have succeeded.
 *
 * 🔴 AN EMPTY DOMAIN DENIES EVERYTHING, which is why the caller of this must
 * map before it lets the device run -- and why iommu_grant() is one call.  A
 * device attached here and not granted anything is a device that has just lost
 * all of memory, and it would look exactly like a device that was never
 * attached until the first transfer failed.
 */
static struct device_domain *domain_open(uint16_t bdf, int identity)
{
	struct device_domain *s = group_slot(bdf);
	const uint16_t *ids;
	const char *refused;
	unsigned which = 0, n;
	uint16_t id;
	int ok;

	/*
	 * #610: one left in its domain with its reserved memory alone is in it
	 * still: the domain is a driver's again, and no engine need be told.
	 *
	 * #1179: and one whose group has a domain is in that, which is as the
	 * first of them had it opened.  ⚠️ A device that has to be given physical
	 * addresses is refused where the others are given others: a page of
	 * theirs may be where one of its is.
	 */
	if (s != 0) {
		if (s->nusers == IOMMU_MAX_USERS
		    || (s->nusers != 0 && identity && !s->identity))
			return 0;
		if (s->nusers == 0) {
			s->identity = identity;
			s->next_low = 0;
			s->domain.next_iova = IOMMU_IOVA_BASE;
		}
		s->user[s->nusers++] = bdf;
		return s;
	}

	if (ndevice_domains >= IOMMU_MAX_DEVICE_DOMAINS || domain_levels(0) == 0)
		return 0;

	/*
	 * 🔴 #610: and only for a device that an engine polices.  This asked
	 * only iommu_can_isolate(), which answers for the machine: a device
	 * behind no engine was given a domain no engine reads, and one whose
	 * requests carry a bridge's id a domain they do not go through, and
	 * either an IOVA its DMA then used as a physical address, with
	 * iommu_domain_confined() saying yes of it.  Refused here, the grant,
	 * the identity request and the claim to be confined are refused with
	 * it; said once a device.
	 */
	n = policed(&bdf, &ids);
	if (n == 0) {
		if (say_once(bdf))
			printf("iommu: %02x:%02x.%u %s, so it is given no domain "
			       "and its grants are refused (#610)\n",
			       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
			       (unsigned)(bdf & 7),
			       group_ids(&bdf, &ids) == 0
			       ? "shares the id its requests carry with devices "
				 "that are not all known"
			       : "sends under an id that no engine covers");
		return 0;
	}

	if (nretired_ids >= IOMMU_MAX_DEVICE_DOMAINS)
		return 0;
	id = domain_id_pick(device_domains, ndevice_domains, retired_ids,
			    nretired_ids, domain_id_limit());
	if (id == 0)
		return 0;

	s = &device_domains[ndevice_domains];
	s->group = iommu_group_of(bdf);
	s->nusers = 0;
	s->identity = identity;

	s->ngrants = 0;
	s->next_low = 0;
	s->windows = machine_windows;			/* #1181 */
	s->nwindows = nmachine_windows;

	/* #610: the memory it must go on reaching, which decides the depth. */
	refused = regions_given(s, regions_of_all(reserved, nreserved, scopes,
						  ids, n), &which);
	if (refused != 0) {
		if (say_once(bdf))
			printf("iommu: %02x:%02x.%u%s has a reserved region, "
			       "0x%llx-0x%llx, %s, so it is given no domain and "
			       "its grants are refused (#610)\n",
			       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
			       (unsigned)(bdf & 7), n == 1 ? "" : "'s group",
			       (unsigned long long)reserved[which].base,
			       (unsigned long long)reserved[which].limit, refused);
		return 0;
	}

	if (!iommu_domain_create(&s->domain, found_vendor, id, s->domain.levels))
		return 0;

	s->domain.next_iova = IOMMU_IOVA_BASE;

	/*
	 * #610: before the attach, so that there is no moment at which the
	 * device is in this domain and out of reach of what firmware runs it
	 * in.
	 */
	if (!regions_map(s))
		return 0;

	ok = found_vendor == IOMMU_INTEL
	     ? iommu_vtd_attach(ids, n, &s->domain)
	     : iommu_amd_attach(ids, n, &s->domain);

	/*
	 * #610: an attach that failed has put the device's entry back, and the
	 * id is named by nothing (IOMMU_ATTACH_UNDONE) -- or could not make
	 * sure of that, and an engine may hold an entry naming this id with
	 * this table: the id is retired for good (IOMMU_ATTACH_STUCK).  It was
	 * left in the entry either way, its slot unrecorded, and the next
	 * domain opened took it.  The table's frames stay, as a release's do.
	 */
	if (ok == IOMMU_ATTACH_STUCK) {
		retired_ids[nretired_ids++] = id;
		printf("iommu: %02x:%02x.%u: an attach whose invalidation failed "
		       "could not be undone for certain, so domain id %u is "
		       "retired and the device refused a domain (#610)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned)id);
		return 0;
	}
	if (ok != IOMMU_ATTACHED)
		return 0;

	for (unsigned i = 0; i < nreserved; i++)
		if ((s->regions & (1u << i)) && reserved[i].access != 0)
			printf("iommu: %02x:%02x.%u goes on reaching its %sreserved "
			       "0x%llx-0x%llx in the domain it is given (#610)\n",
			       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
			       (unsigned)(bdf & 7), n == 1 ? "" : "group's ",
			       (unsigned long long)reserved[i].base,
			       (unsigned long long)reserved[i].limit);

	s->user[0] = bdf;
	s->nusers = 1;
	ndevice_domains++;
	return s;
}

/* Every id it sends under blocked, and forgotten by the engines. */
static int engines_detach(const uint16_t *ids, unsigned n)
{
	return found_vendor == IOMMU_INTEL ? iommu_vtd_detach(ids, n)
					   : iommu_amd_detach(ids, n);
}

/*
 * #610: the scratch domain that the checks of a revoke and of a failed grant
 * run on (iommu_grant_take_back_check(), iommu_failed_grant_check()).  Its
 * tables are real and no engine holds it, so its flush sends nothing: it
 * answers what the check says an engine would have, the first `refuse' of
 * them "no", and keeps how many were asked and how many of the pages in `at'
 * the device would still have reached at the last.
 */
static struct device_domain	take_back_scratch;

static struct {
	uint64_t	at[4];
	unsigned	n;
	unsigned	refuse;
	unsigned	asked;
	unsigned	reached;
} scratch_flush;

/*
 * Whether the device would reach `iova': a translation that lets it read or
 * write.  An AMD page entry written with no access stays present (its PR is
 * always set, iommu_amd_pte()), and the unmap before domain_unmap() left every
 * entry so; out of reach either way, so reach is what is asked, not presence.
 */
static int take_back_reachable(uint64_t iova)
{
	uint64_t pa;
	int read = 0, write = 0;

	return iommu_domain_walk(&take_back_scratch.domain, iova, &pa, &read,
				 &write)
	       && (read || write);
}

static int scratch_flush_answer(void)
{
	scratch_flush.asked++;
	scratch_flush.reached = 0;
	for (unsigned k = 0; k < scratch_flush.n; k++)
		if (take_back_reachable(scratch_flush.at[k]))
			scratch_flush.reached++;

	if (scratch_flush.refuse == 0)
		return 1;
	scratch_flush.refuse--;
	return 0;
}

static int domain_flush(const struct iommu_domain *d)
{
	if (d == &take_back_scratch.domain)
		return scratch_flush_answer();

	return found_vendor == IOMMU_INTEL ? iommu_vtd_flush(d)
					   : iommu_amd_flush(d);
}

/*
 * Let iommu_domain_lock go, saying first what the engines' invalidation queues
 * did (#598) -- here because the vendor code does not print, and on the way
 * out of the lock because every path that reaches a queue holds it.  At eight
 * waits answered and at every doubling after -- by a threshold and not by
 * "a power of two", because one operation can send two submissions and step
 * over the exact number -- which says the queue is the path in use, with how
 * many times its tail went round; and once, the moment a queue stops, why.
 */
static void domain_unlock(void)
{
	static uint64_t	say_at[IOMMU_MAX_UNITS];
	static unsigned	said_stop[IOMMU_MAX_UNITS];

	for (unsigned i = 0; i < nunits; i++) {
		struct iommu_queue_counts c;

		if (!iommu_queue_counts(i, &c))
			continue;

		if (say_at[i] == 0)
			say_at[i] = 8;
		if (c.waits >= say_at[i]) {
			say_at[i] = 2 * c.waits;
			printf("iommu: unit %u's invalidation queue has answered "
			       "%llu waits for %llu descriptors, and gone round "
			       "its ring %llu time(s) (#598)\n", i,
			       (unsigned long long)c.waits,
			       (unsigned long long)c.descriptors,
			       (unsigned long long)c.turns);
		}

		if (c.stopped != IOMMU_QUEUE_RUNNING && said_stop[i] == 0) {
			said_stop[i] = c.stopped;
			printf("iommu: unit %u's invalidation queue STOPPED — %s "
			       "(fault status 0x%x, head %u, tail %u); every "
			       "invalidation after it fails (#598)\n", i,
			       c.stopped == IOMMU_QUEUE_NO_ROOM ? "no room"
			       : c.stopped == IOMMU_QUEUE_REFUSED
				 ? "the engine refused a descriptor or lost an answer"
				 : "a wait's answer never came",
			       c.fsts, c.head, c.tail);
		}
	}

	mutex_unlock(&iommu_domain_lock);
}

/*
 * The domain this device is in, opened if it has none, with room to record one
 * more grant.  Null when any of those is not possible.
 *
 * 🔴 THE ROOM IS CHECKED BEFORE THE MAPPING, not after.  A grant that is made
 * and cannot be recorded is memory the device can reach and nothing can take
 * back -- the exact hole this issue exists to close, arrived at by running out
 * of a table.
 */
static struct device_domain *domain_for_grant(uint16_t bdf)
{
	struct device_domain *s;

	if (!iommu_can_isolate())
		return 0;

	s = domain_slot(bdf);
	if (s == 0)
		s = domain_open(bdf, 0);
	if (s == 0)
		return 0;

	return s->ngrants >= IOMMU_MAX_GRANTS ? 0 : s;
}

/*
 * The highest address a table of `levels' levels holds: nine bits a level over
 * a twelve-bit page.  #610: the window was bounded by the engines alone, and
 * past this a new address lands on the entry of an old one, since each level
 * keeps nine bits of it.
 */
static uint64_t depth_top(unsigned levels)
{
	unsigned bits = 12u + 9u * levels;

	return bits >= 64 ? ~0ULL : (1ULL << bits) - 1;
}

/*
 * The highest address this domain may hand a device whose DMA reaches
 * `limit': the lowest of that, the table's depth, and every engine's width.
 */
static uint64_t domain_top(const struct device_domain *s, uint64_t limit)
{
	uint64_t top = limit;

	if (top > depth_top(s->domain.levels))
		top = depth_top(s->domain.levels);
	/* #610: a table deep enough for them, as a region may ask for. */
	if (s->domain.vendor == IOMMU_AMD && top >= IOMMU_AMD_SPECIAL_BASE)
		top = IOMMU_AMD_SPECIAL_BASE - 1;
	if (!iommu_address_bits_ok(64))
		for (unsigned i = 0; i < nunits; i++)
			if (!unit_translates_nothing(i)		/* #684 */
			    && units[i].address_bits < 64
			    && top > (1ULL << units[i].address_bits) - 1)
				top = (1ULL << units[i].address_bits) - 1;
	return top;
}

/* A live grant of `s' that [iova, iova + size) overlaps, or none. */
static const struct iommu_granted *grant_over(const struct device_domain *s,
					       uint64_t iova, uint64_t size)
{
	for (unsigned i = 0; i < s->ngrants; i++) {
		const struct iommu_granted *g = &s->grants[i];

		if (iova < g->iova + g->size && g->iova < iova + size)
			return g;
	}
	return 0;
}

/*
 * #610: where the reserved region [iova, iova + size) meets ends, or `iova'
 * where it meets none.  "Software is also responsible for ensuring that any
 * input addresses used for device accesses to OS-visible memory do not overlap
 * with the reserved system memory address ranges" (VT-d Rev 5.20 §3.16): a
 * buffer mapped over one would take it from the device, and its revoke would
 * leave a hole there.  #1181: or a bridge's window, which it would not leave.
 */
static uint64_t past_regions(const struct device_domain *s, uint64_t iova,
			     uint64_t size)
{
	const struct iommu_reserved *r = region_over(s, iova, iova + size - 1, 0);

	if (r != 0)
		return region_last(r) + 1;
	for (unsigned i = 0; i < s->nwindows; i++)
		if (iova <= s->windows[i].last
		    && s->windows[i].first <= iova + size - 1)
			return s->windows[i].last + 1;
	return iova;
}

/*
 * #417: `size' bytes of the low window, [IOMMU_IOVA_LOW_BASE, top], that no
 * live grant holds -- searched from the cursor up to `top', then from the
 * window's base up to the cursor, so that a freed range comes back only after
 * everything above it has been handed out since.  A grant in the way moves
 * the search to its end, forward each time; there are at most
 * IOMMU_MAX_GRANTS of them.
 */
static int low_take(struct device_domain *s, uint64_t size, uint64_t top,
		    uint64_t *out)
{
	uint64_t start = s->next_low;

	if (top < IOMMU_IOVA_LOW_BASE
	    || top - IOMMU_IOVA_LOW_BASE < size - 1)
		return 0;
	if (start < IOMMU_IOVA_LOW_BASE || start > top)
		start = IOMMU_IOVA_LOW_BASE;

	for (int turn = 0; turn < 2; turn++) {
		uint64_t c = turn == 0 ? start : IOMMU_IOVA_LOW_BASE;

		while (c <= top && top - c >= size - 1
		       && (turn == 0 || c < start)) {
			const struct iommu_granted *g = grant_over(s, c, size);
			uint64_t past = past_regions(s, c, size);

			if (g == 0 && past == c) {
				s->next_low = c + size;
				*out = c;
				return 1;
			}
			if (g != 0 && past < g->iova + g->size)
				past = g->iova + g->size;
			c = past;
		}
	}
	return 0;
}

/*
 * Where `size' bytes go in a translated domain, at or below `top': the window
 * from IOMMU_IOVA_BASE where that reaches, and the low window where it does
 * not (#417) -- which ends below `low_top', the top of the RAM below 4 GiB,
 * and below the interrupt range whatever that says.  A device whose window
 * above has run out goes on in the low one, as Linux places anywhere below the
 * mask.
 *
 * Running out of the window above is never wrapped: a wrapped bump would hand
 * out an address still mapped to somebody else's buffer, and the device would
 * reach it perfectly.
 */
static int iova_place(struct device_domain *s, uint64_t size, uint64_t top,
		      uint64_t low_top, uint64_t *out)
{
	uint64_t iova = s->domain.next_iova, past;

	/* #610: over the device's regions, each once: they only go up. */
	while (iova + size > iova
	       && (past = past_regions(s, iova, size)) > iova)
		iova = past;

	if (iova + size > iova && iova + size - 1 <= top) {
		s->domain.next_iova = iova + size;
		*out = iova;
		return 1;
	}

	if (low_top == 0)
		return 0;
	if (low_top > IOMMU_INTERRUPT_RANGE_BASE)
		low_top = IOMMU_INTERRUPT_RANGE_BASE;
	if (top > low_top - 1)
		top = low_top - 1;
	return low_take(s, size, top, out);
}

/*
 * Take `size' bytes of address space for a device whose DMA reaches `limit'.
 *
 * ⚠️ Page aligned by construction: the caller's size is rounded and both
 * windows start aligned, so the bump and the search preserve it.  Written as
 * an assertion of the invariant rather than a rounding, because a bump that
 * quietly aligned would hide a caller passing a size the mapping is going to
 * refuse anyway.
 *
 * ⚠️ An identity domain hands back the physical address and takes nothing out
 * of either window.  Its grants are still recorded and still revoked; what it
 * does not do is translate -- and its address is held to the device's reach
 * and to the table's depth like any other (#610: a frame past 2^39 was mapped
 * at its address modulo 2^39).  A scatter-gather grant there is page by page,
 * and grant_pages_locked() holds each page to them.
 */
static int iova_take(struct device_domain *s, uint64_t pa, uint64_t size,
		     uint64_t limit, uint64_t *out)
{
	uint64_t top = domain_top(s, limit);

	if ((size & 0xFFFULL) != 0 || size == 0)
		return 0;

	if (s->identity) {
		if (pa + size < pa || pa + size - 1 > top
		    || past_regions(s, pa, size) != pa)		/* #610 */
			return 0;
		*out = pa;
		return 1;
	}

	return iova_place(s, size, top, low_window_top, out);
}

static void grant_record(struct device_domain *s, const struct iommu_granted *g)
{
	s->grants[s->ngrants] = *g;
	s->grants[s->ngrants].going = 0;
	s->ngrants++;
}

/* The page of a grant where its frames are mapped each at its own address. */
static uint64_t grant_page(const struct iommu_granted *g, uint64_t k)
{
	return g->pages != 0 ? g->pages[k] : g->pa + k * 4096u;
}

/*
 * #1179: what the grants that stand let the devices of an identity domain do
 * with the page at `pa'.  Two of a group may be granted one page, a buffer lent
 * to both, and there it has one address and one entry for the two: what each
 * was granted is more than that entry says alone.  One device has a page once.
 */
static unsigned identity_access(const struct device_domain *s, uint64_t pa)
{
	unsigned access = 0;

	for (unsigned i = 0; s->nusers > 1 && i < s->ngrants; i++) {
		const struct iommu_granted *g = &s->grants[i];

		for (uint64_t k = 0; !g->going && k < g->size / 4096u; k++)
			if (grant_page(g, k) == pa) {
				access |= g->access;
				break;
			}
	}
	return access;
}

/* A page of an identity domain as those grants have it, and `more'. */
static int identity_set(struct device_domain *s, uint64_t pa, unsigned more)
{
	unsigned access = identity_access(s, pa) | more;

	if (access == 0)
		return domain_unmap(&s->domain, pa, 4096u);
	return iommu_domain_map(&s->domain, pa, pa, 4096u,
				(access & IOMMU_RESERVED_READ) != 0,
				(access & IOMMU_RESERVED_WRITE) != 0);
}

/*
 * #610: what a revoke does to a grant's mapping, before its flush -- taken
 * back where it was mapped.  An identity grant's frames are each mapped where
 * they are; a translated grant, contiguous or scatter-gather, is mapped from
 * its IOVA on, whatever its frames.  The revoke of a scatter-gather grant
 * handed iommu_domain_map() the grant's first frame and its whole size, which
 * the interrupt range's guard refused whenever that frame lay within the size
 * below 0xFEE00000.  Here and not inline so that the boot asks the same code a
 * revoke runs (iommu_grant_take_back_check()).
 *
 * An identity address is the frame's own, so a page left mapped is reachable by
 * the device whether or not anybody was told the address (#599); and one that
 * another device of the group was granted too stays, as that one has it
 * (#1179).  `g' is `going' by now, where it is one of the slot's.
 */
static int grant_take_back(struct device_domain *s,
			   const struct iommu_granted *g)
{
	int ok = 1;

	if (!s->identity && g->pages == 0)
		return domain_unmap(&s->domain, g->iova, g->size);

	for (uint64_t k = 0; k < g->size / 4096u; k++)
		if (!identity_set(s, grant_page(g, k), 0))
			ok = 0;
	return ok;
}

/*
 * #610: a grant that failed after it began to map takes back what it may have
 * mapped, and flushes, before it says no -- its caller frees the memory next,
 * and a mapping left behind would reach it.  All of the grant's range, or all
 * of its frames in an identity domain: where it had not mapped yet there is
 * nothing to clear.  Taken back as a revoke takes it.  This said that an
 * address nobody was told is unreachable, and the next one of a bump is
 * predictable (#610, item 2).
 *
 * 🔴 AND WHERE EVEN THAT FAILS THE GRANT STANDS, and is recorded so: its memory
 * was freed under a device that might still reach it, whatever this had
 * answered.  Recorded, its range is handed out to nothing else -- the low
 * window was closed for good instead (#417) -- and the free of the memory finds
 * it, tries again, and keeps the pages if that fails too.  There is room: the
 * grant had a record of its own waiting (domain_for_grant()).
 */
static int grant_undo(struct device_domain *s, const struct iommu_granted *g)
{
	int ok = grant_take_back(s, g);

	if (!domain_flush(&s->domain))
		ok = 0;
	if (ok)
		return IOMMU_NOT_GRANTED;

	grant_record(s, g);
	if (s != &take_back_scratch)	/* a device's, not a check's own */
		printf("iommu: %02x:%02x.%u: a grant that failed at 0x%llx could "
		       "not be taken back, so it stands until a revoke takes it "
		       "(#610)\n",
		       (unsigned)(g->bdf >> 8), (unsigned)((g->bdf >> 3) & 0x1F),
		       (unsigned)(g->bdf & 7), (unsigned long long)g->iova);
	return IOMMU_STILL_MAPPED;
}

/* The directions of a grant, as it is recorded (#1179). */
static uint8_t access_of(int read, int write)
{
	return (uint8_t)((read ? IOMMU_RESERVED_READ : 0)
			 | (write ? IOMMU_RESERVED_WRITE : 0));
}

/*
 * A contiguous grant to `bdf' in `s', which has room to record it: the domain
 * it is in, or a check's own (iommu_failed_grant_check(), #610).
 */
static int grant_into(struct device_domain *s, uint16_t bdf, uint64_t pa,
		      uint64_t size, int read, int write, uint64_t limit,
		      uint64_t *iova_out)
{
	struct iommu_granted g = { pa, 0, size, 0, bdf, access_of(read, write),
				   0 };
	int ok = 1;

	/* #610: memory this device may never reach is granted by nobody. */
	if (size == 0 || pa + size < pa
	    || region_over(s, pa, pa + size - 1, 1) != 0)
		return IOMMU_NOT_GRANTED;
	if (!iova_take(s, pa, size, limit, &g.iova))
		return IOMMU_NOT_GRANTED;

	if (!s->identity)
		ok = iommu_domain_map(&s->domain, g.iova, pa, size, read, write);
	for (uint64_t at = 0; s->identity && ok && at < size; at += 4096u)
		ok = identity_set(s, pa + at, g.access);
	if (!ok || !domain_flush(&s->domain))
		return grant_undo(s, &g);

	grant_record(s, &g);
	*iova_out = g.iova;
	return IOMMU_GRANTED;
}

static int grant_locked(uint16_t bdf, uint64_t pa, uint64_t size, int read,
			int write, uint64_t limit, uint64_t *iova_out)
{
	struct device_domain *s = domain_for_grant(bdf);

	if (s == 0 || iova_out == 0)
		return IOMMU_NOT_GRANTED;

	return grant_into(s, bdf, pa, size, read, write, limit, iova_out);
}

int iommu_grant(uint16_t bdf, uint64_t pa, uint64_t size, int read, int write,
		uint64_t limit, uint64_t *iova_out)
{
	int	ok;

	mutex_lock(&iommu_domain_lock);
	ok = grant_locked(bdf, pa, size, read, write, limit, iova_out);
	domain_unlock();
	return ok;
}

/*
 * A scatter-gather grant in `s', as grant_into() is.  `pages' is room for `n'
 * frames, which an identity domain's grant keeps while it stands.
 */
static int grant_pages_into(struct device_domain *s, uint16_t bdf,
			    const uint64_t *pa, unsigned n, int read, int write,
			    uint64_t limit, uint64_t *pages, uint64_t *iova_out,
			    int *identity_out)
{
	struct iommu_granted g = { pa[0], pa[0], (uint64_t)n * 4096u, 0, bdf,
				   access_of(read, write), 0 };
	unsigned mapped;

	/* #610: as in grant_into(), and before any of it is mapped. */
	for (unsigned i = 0; i < n; i++)
		if (region_over(s, pa[i], pa[i] | 0xFFFULL, 1) != 0)
			return IOMMU_NOT_GRANTED;

	/*
	 * 🔴 AN IDENTITY DOMAIN CANNOT TAKE A CONTIGUOUS WINDOW, because its
	 * addresses are the frames' own and those are scattered.  Each page is
	 * mapped where it is, and the caller is told so through *identity_out:
	 * page i is then at pa[i], not at the answer + i * 4096.
	 *
	 * #599: this loop returned inside its first turn, so only pa[0] was
	 * ever mapped, and the grant was recorded as the contiguous range
	 * [pa[0], pa[0] + size).  Now every page is mapped, a failure part way
	 * unmaps what was mapped (an identity address needs no telling to be
	 * reached), and the record keeps the list for the revoke.
	 */
	if (s->identity) {
		uint64_t  top = domain_top(s, limit);
		unsigned  i;

		/*
		 * #417, #610: each frame is mapped where it is, so each is
		 * held to the device's reach and the table's depth, and to
		 * where none of its reserved memory is.
		 */
		for (i = 0; i < n; i++)
			if ((pa[i] & 0xFFFULL) != 0 || pa[i] > top
			    || top - pa[i] < 4095u
			    || past_regions(s, pa[i], 4096u) != pa[i])
				return IOMMU_NOT_GRANTED;

		for (i = 0; i < n; i++)
			pages[i] = pa[i];
		g.pages = pages;
		for (i = 0; i < n; i++)
			if (!identity_set(s, pa[i], g.access))
				break;

		if (i < n || !domain_flush(&s->domain))
			return grant_undo(s, &g);

		grant_record(s, &g);
		*iova_out = pa[0];
		*identity_out = 1;
		return IOMMU_GRANTED;
	}

	if (!iova_take(s, pa[0], g.size, limit, &g.iova))
		return IOMMU_NOT_GRANTED;

	for (mapped = 0; mapped < n; mapped++)
		if (!iommu_domain_map(&s->domain,
				      g.iova + (uint64_t)mapped * 4096u,
				      pa[mapped], 4096u, read, write))
			break;

	if (mapped < n || !domain_flush(&s->domain))
		return grant_undo(s, &g);

	grant_record(s, &g);
	*iova_out = g.iova;
	*identity_out = 0;
	return IOMMU_GRANTED;
}

static int grant_pages_locked(uint16_t bdf, const uint64_t *pa, unsigned n,
			      int read, int write, uint64_t limit,
			      uint64_t *iova_out, int *identity_out)
{
	struct device_domain *s = domain_for_grant(bdf);
	uint64_t *pages = 0;
	int answer;

	if (s == 0 || pa == 0 || n == 0 || iova_out == 0 || identity_out == 0)
		return IOMMU_NOT_GRANTED;

	if (s->identity) {
		pages = (uint64_t *)kalloc((vm_size_t)n * sizeof(uint64_t));
		if (pages == 0)
			return IOMMU_NOT_GRANTED;
	}
	answer = grant_pages_into(s, bdf, pa, n, read, write, limit, pages,
				  iova_out, identity_out);

	/* A grant that is recorded keeps the list, a standing one's too. */
	if (answer == IOMMU_NOT_GRANTED && pages != 0)
		kfree((vm_offset_t)pages, (vm_size_t)n * sizeof(uint64_t));
	return answer;
}

int iommu_grant_pages(uint16_t bdf, const uint64_t *pa, unsigned n,
		      int read, int write, uint64_t limit, uint64_t *iova_out,
		      int *identity_out)
{
	int	ok;

	mutex_lock(&iommu_domain_lock);
	ok = grant_pages_locked(bdf, pa, n, read, write, limit, iova_out,
				identity_out);
	domain_unlock();
	return ok;
}

int iommu_translates(uint16_t bdf)
{
	struct device_domain *s;
	int translates;

	if (!iommu_can_isolate())
		return 0;

	/* #1179: its group's, which its first grant will have it join. */
	mutex_lock(&iommu_domain_lock);
	s = group_slot(bdf);
	translates = s == 0 || s->nusers == 0 || !s->identity;
	domain_unlock();
	return translates;
}

/*
 * #417: the scratch domain iommu_iova_check() places on.  Placement is
 * arithmetic on a domain's records, so these are records only: no table is
 * built and no engine sees it.
 */
static struct device_domain	iova_scratch;

static void iova_scratch_reset(unsigned levels, int identity)
{
	iova_scratch.identity = identity;
	iova_scratch.ngrants = 0;
	iova_scratch.next_low = 0;
	iova_scratch.nwindows = 0;
	iova_scratch.domain.levels = levels;
	iova_scratch.domain.next_iova = IOMMU_IOVA_BASE;
}

/* Placed and recorded, as a grant is: the address, or ~0 when refused. */
static uint64_t iova_scratch_take(uint64_t size, uint64_t top,
				  uint64_t low_top)
{
	uint64_t iova;

	if (iova_scratch.ngrants >= IOMMU_MAX_GRANTS
	    || !iova_place(&iova_scratch, size, top, low_top, &iova))
		return ~0ULL;
	grant_record(&iova_scratch,
		     &(const struct iommu_granted){ .iova = iova, .size = size });
	return iova;
}

/* The record at `iova' forgotten, as a revoke does once it has flushed. */
static void iova_scratch_forget(uint64_t iova)
{
	for (unsigned i = 0; i < iova_scratch.ngrants; i++)
		if (iova_scratch.grants[i].iova == iova) {
			iova_scratch.ngrants--;
			iova_scratch.grants[i] =
				iova_scratch.grants[iova_scratch.ngrants];
			return;
		}
}

int iommu_iova_check(unsigned *ran, unsigned *wrong)
{
	const uint64_t	P = 4096u, LOW = IOMMU_IOVA_LOW_BASE;
	const uint64_t	RAM = 0x20000000ULL;	/* 512 MiB below 4 GiB */
	const uint64_t	W28 = (1ULL << 28) - 1;
	const uint64_t	TOP4 = IOMMU_IOVA_LOW_BASE + 4 * 4096u - 1;
	static const struct iommu_window ahead[] = {
		{ IOMMU_IOVA_BASE + 0x300000u, IOMMU_IOVA_BASE + 0x3FFFFFu },
		{ IOMMU_IOVA_BASE + 0x100000u, IOMMU_IOVA_BASE + 0x2FFFFFu },
	}, all_of_it[] = { { IOMMU_IOVA_BASE, (1ULL << 39) - 1 } };
	unsigned	r = 0, w = 0, i;
	uint64_t	a, b, got[4];
	int		in_order;

#define	IOVA_CASE(cond)	do { r++; if (!(cond)) w++; } while (0)

	/* A device that reaches the window above is given it, in order. */
	iova_scratch_reset(3, 0);
	a = iova_scratch_take(P, depth_top(3), RAM);
	b = iova_scratch_take(2 * P, depth_top(3), RAM);
	IOVA_CASE(a == IOMMU_IOVA_BASE && b == IOMMU_IOVA_BASE + P);

	/* One that reaches 28 bits is given the low window, from its base. */
	a = iova_scratch_take(P, W28, RAM);
	b = iova_scratch_take(P, W28, RAM);
	IOVA_CASE(a == LOW && b == LOW + P);

	/* Freed, the first is not handed out while the window has room above. */
	iova_scratch_forget(a);
	IOVA_CASE(iova_scratch_take(P, W28, RAM) == LOW + 2 * P);

	/* A window of four pages, filled in order; a fifth is refused... */
	iova_scratch_reset(3, 0);
	in_order = 1;
	for (i = 0; i < 4; i++) {
		got[i] = iova_scratch_take(P, TOP4, RAM);
		if (got[i] != LOW + i * P)
			in_order = 0;
	}
	IOVA_CASE(in_order && iova_scratch_take(P, TOP4, RAM) == ~0ULL);

	/* ...and the second, freed, is what comes back, the window gone round. */
	iova_scratch_forget(LOW + P);
	IOVA_CASE(iova_scratch_take(P, TOP4, RAM) == LOW + P);

	/* Two pages now fit nowhere: never over a live grant. */
	IOVA_CASE(iova_scratch_take(2 * P, TOP4, RAM) == ~0ULL);

	/* #610: the table's depth bounds the window above. */
	IOVA_CASE(depth_top(3) == (1ULL << 39) - 1
		  && depth_top(4) == (1ULL << 48) - 1
		  && depth_top(5) == (1ULL << 57) - 1);
	iova_scratch_reset(3, 0);
	iova_scratch.domain.next_iova = (1ULL << 39) - P;
	a = iova_scratch_take(2 * P, depth_top(3), 0);
	b = iova_scratch_take(P, depth_top(3), 0);
	IOVA_CASE(a == ~0ULL && b == (1ULL << 39) - P);

	/* No RAM below 4 GiB said: below the window above, nothing. */
	iova_scratch_reset(3, 0);
	IOVA_CASE(iova_scratch_take(P, W28, 0) == ~0ULL);

	/* The low window ends below the interrupt range, whatever RAM says. */
	iova_scratch_reset(3, 0);
	iova_scratch.next_low = IOMMU_INTERRUPT_RANGE_BASE - P;
	IOVA_CASE(iova_scratch_take(2 * P, 0xFFFFFFFFULL, 0xFFFFFFFFULL) == LOW);

	/* #1181: up to a bridge's window, then past it and the next, which
	 * begins where it ends; past both, what would only begin before them;
	 * and in the low window, with one that has all of this. */
	iova_scratch_reset(3, 0);
	iova_scratch.windows = ahead;
	iova_scratch.nwindows = 2;
	a = iova_scratch_take(0x100000u, depth_top(3), RAM);
	b = iova_scratch_take(P, depth_top(3), RAM);
	IOVA_CASE(a == IOMMU_IOVA_BASE && b == IOMMU_IOVA_BASE + 0x400000u);
	iova_scratch_reset(3, 0);
	iova_scratch.nwindows = 2;
	IOVA_CASE(iova_scratch_take(0x100000u + P, depth_top(3), RAM)
		  == IOMMU_IOVA_BASE + 0x400000u);
	iova_scratch_reset(3, 0);
	iova_scratch.windows = all_of_it;
	iova_scratch.nwindows = 1;
	IOVA_CASE(iova_scratch_take(P, depth_top(3), RAM) == LOW);

	/* An identity domain: the frame's own address, within the reach. */
	iova_scratch_reset(3, 1);
	IOVA_CASE(iova_take(&iova_scratch, 0x10000000ULL, P, W28, &a) == 0
		  && iova_take(&iova_scratch, 0x0FFFE000ULL, 2 * P, W28, &a) == 1
		  && a == 0x0FFFE000ULL);

#undef	IOVA_CASE

	*ran = r;
	*wrong = w;
	return w == 0;
}

/*
 * ⚠️ A revoke is a map with no permissions, and the two vendors do not agree
 * about what that IS -- entries_agree() asserts the difference: AMD's entry is
 * present and refuses, Intel's is simply absent.  They agree about what the
 * device can do, which is nothing, and that is the only agreement needed here.
 *
 * 🔑 The frames the table is built from are NOT given back.  A revoke that
 * tore down empty directories would have to know that nothing else in the
 * domain is still reached through them, and getting that wrong unmaps memory
 * a device is using at that moment.  What it costs is a table that only grows,
 * for a driver that maps and unmaps the same buffers.
 */
static int domain_identity_locked(uint16_t bdf)
{
	const struct device_domain *s;

	if (!iommu_can_isolate())
		return 0;

	/*
	 * ⚠️ Refused when the device already has a domain of translated
	 * addresses, rather than converted.  Buffers already granted are
	 * translated, and turning the domain identity under them would change
	 * the addresses a device is reading through while it is reading through
	 * them.  One that is an identity domain already is what was asked for
	 * (#1216).
	 */
	s = domain_slot(bdf);
	if (s != 0)
		return s->identity;

	return domain_open(bdf, 1) != 0;
}

int iommu_domain_identity(uint16_t bdf)
{
	int	ok;

	mutex_lock(&iommu_domain_lock);
	ok = domain_identity_locked(bdf);
	domain_unlock();
	return ok;
}

/* Of the group (#1179), one device to an engine: what is so of one is of all. */
int iommu_domain_is_identity(uint16_t bdf)
{
	const struct device_domain *s;
	int identity;

	mutex_lock(&iommu_domain_lock);
	s = group_slot(bdf);
	identity = s != 0 && s->nusers != 0 && s->identity;
	mutex_unlock(&iommu_domain_lock);
	return identity;
}

/* Forget what is `going' from `s', an identity grant's page list with it. */
static void grants_forget(struct device_domain *s)
{
	for (unsigned i = 0; i < s->ngrants; ) {
		const struct iommu_granted *g = &s->grants[i];

		if (!g->going) {
			i++;
			continue;
		}
		if (g->pages != 0 && s != &take_back_scratch)
			kfree((vm_offset_t)g->pages,
			      (vm_size_t)(g->size / 4096u) * sizeof(uint64_t));
		s->grants[i] = s->grants[--s->ngrants];
	}
}

/* #1179: what was granted to `bdf' goes, or with `all' whatever was. */
static void grants_going(struct device_domain *s, uint16_t bdf, int all,
			 uint8_t going)
{
	for (unsigned i = 0; i < s->ngrants; i++)
		if (all || s->grants[i].bdf == bdf)
			s->grants[i].going = going;
}

/*
 * Take that back, and flush once.  Zero, with every grant still recorded, where
 * one could not be, or the flush was refused.
 */
static int grants_take_back(struct device_domain *s, uint16_t bdf, int all)
{
	int ok = 1;

	grants_going(s, bdf, all, 1);
	for (unsigned i = 0; i < s->ngrants; i++)
		if (s->grants[i].going && !grant_take_back(s, &s->grants[i]))
			ok = 0;
	if (!domain_flush(&s->domain) || !ok) {
		grants_going(s, bdf, all, 0);
		return 0;
	}
	grants_forget(s);
	return 1;
}

/*
 * #610: leave in this domain the memory its device must go on reaching, and
 * nothing else.  Zero, with every grant still recorded, where that failed.
 */
static int domain_rest(struct device_domain *s)
{
	if (!grants_take_back(s, 0, 1))
		return 0;
	s->identity = 0;
	s->nusers = 0;
	return 1;
}

/*
 * #610: from here on this device reaches its reserved memory and what it is
 * granted, and nothing else (<cpu/iommu.h>).
 */
enum iommu_closed iommu_device_close(uint16_t bdf)
{
	enum iommu_closed ok = IOMMU_LEFT_OPEN;
	struct device_domain *s;
	const uint16_t *ids;
	unsigned which, n;

	if (!iommu_can_isolate())
		return ok;

	mutex_lock(&iommu_domain_lock);
	s = group_slot(bdf);
	n = policed(&bdf, &ids);
	if (s != 0) {
		ok = IOMMU_CLOSED;		/* it is in one already */
	} else if (n != 0
		   && regions_given(&region_scratch,
				    regions_of_all(reserved, nreserved, scopes,
						   ids, n), &which) == 0) {
		ok = IOMMU_CLOSE_FAILED;
		if (regions_reach(&region_scratch) != 0) {
			s = domain_open(bdf, 0);
			if (s != 0 && domain_rest(s))
				ok = IOMMU_CLOSED;
		} else if (engines_detach(ids, n)) {
			ok = IOMMU_CLOSED;
		}
	}
	domain_unlock();
	return ok;
}

/* In one hold: a grant that came between two would be taken for neither. */
enum iommu_reach iommu_device_reach(uint16_t bdf)
{
	enum iommu_reach reach = IOMMU_REACHES_ALL;
	const struct device_domain *s;
	const uint16_t *ids;
	unsigned n;

	if (!iommu_can_isolate())
		return reach;

	mutex_lock(&iommu_domain_lock);
	s = group_slot(bdf);
	n = policed(&bdf, &ids);
	if (s != 0)
		reach = s->nusers != 0 ? IOMMU_REACHES_GRANTS
				       : IOMMU_REACHES_NOTHING;	/* at rest */
	else if (n != 0)
		reach = IOMMU_REACHES_NOTHING;
	for (unsigned i = 0; s == 0 && i < n; i++)
		if (!id_blocked(ids[i]))
			reach = IOMMU_REACHES_ALL;
	mutex_unlock(&iommu_domain_lock);
	return reach;
}

static int domain_release_locked(uint16_t bdf)
{
	struct device_domain *s = domain_slot(bdf);
	const uint16_t *ids;
	unsigned i, n;

	if (s == 0)
		return 0;

	/*
	 * #1179: while a driver has another of its group, that one's domain is
	 * this device's still, and all that ends is what this one was granted.
	 */
	if (s->nusers > 1) {
		if (!grants_take_back(s, bdf, 0))
			return 0;
		for (i = 0; s->user[i] != bdf; i++)
			;
		s->user[i] = s->user[--s->nusers];
		return 1;
	}

	/*
	 * 🔴 #610: a device with reserved memory is not blocked.  The screen an
	 * integrated graphics shows is read out of it, and a USB controller's
	 * keyboard goes on working in it for firmware, whether or not a driver
	 * of ours lives.
	 */
	if (regions_reach(s) != 0 && domain_rest(s))
		return 1;

	n = policed(&bdf, &ids);
	if (n == 0 || !engines_detach(ids, n))
		return 0;

	if (regions_reach(s) != 0)
		printf("iommu: %02x:%02x.%u: what its driver was granted could "
		       "not be taken back by itself, so the device is blocked, "
		       "and its reserved memory is out of its reach (#610)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7));

	/* An identity grant's page list goes with the slot (#599). */
	grants_going(s, 0, 1, 1);
	grants_forget(s);

	/*
	 * ⚠️ The slot goes even though the tables stay.  What the slot records
	 * is that a device is IN a domain, and after the detach it is not --
	 * leaving it would make iommu_domain_confined() answer yes for a domain
	 * nothing points at, which is a lie that reads like bookkeeping.
	 */
	for (i = 0; i < ndevice_domains; i++)
		if (&device_domains[i] == s) {
			device_domains[i] = device_domains[ndevice_domains - 1];
			ndevice_domains--;
			break;
		}

	return 1;
}

int iommu_domain_release(uint16_t bdf)
{
	int	ok;

	mutex_lock(&iommu_domain_lock);
	ok = domain_release_locked(bdf);
	domain_unlock();
	return ok;
}

/*
 * Take the grant of [pa, pa + size) to `bdf' back from `s'.  An identity
 * grant's list of frames is the caller's to free, in *pages, once it is gone.
 */
static int revoke_from(struct device_domain *s, uint16_t bdf, uint64_t pa,
		       uint64_t size, uint64_t **pages)
{
	unsigned i;

	for (i = 0; i < s->ngrants; i++)
		if (s->grants[i].bdf == bdf && s->grants[i].pa == pa
		    && s->grants[i].size == size)
			break;

	/*
	 * ⚠️ A range nobody granted is answered NO rather than unmapped
	 * anyway.  Unmapping an address this device was never given is either
	 * a no-op or somebody else's window, and the second is a device losing
	 * a buffer it is using -- which would appear as the disk failing, at a
	 * moment decided by an unrelated free.
	 */
	if (i == s->ngrants)
		return IOMMU_NOT_GRANTED;

	/*
	 * 🔴 #610: and a grant that could not be taken back is not "no", it is
	 * "still mapped": the device may go on reaching these pages, and the
	 * caller must not give them to anybody else.  The record stays, so that
	 * a later revoke tries again.
	 */
	s->grants[i].going = 1;
	if (!grant_take_back(s, &s->grants[i]) || !domain_flush(&s->domain)) {
		s->grants[i].going = 0;
		return IOMMU_STILL_MAPPED;
	}

	*pages = s->grants[i].pages;

	/*
	 * The record goes.  An address of the window above does not come
	 * back (next_iova); one of the low window does, now that the domain
	 * is flushed, once that window has gone round (#417).
	 */
	s->grants[i] = s->grants[s->ngrants - 1];
	s->ngrants--;
	return IOMMU_REVOKED;
}

static int revoke_locked(uint16_t bdf, uint64_t pa, uint64_t size)
{
	struct device_domain *s = domain_slot(bdf);
	uint64_t *pages = 0;
	int answer;

	if (s == 0)
		return IOMMU_NOT_GRANTED;

	answer = revoke_from(s, bdf, pa, size, &pages);
	if (pages != 0)
		kfree((vm_offset_t)pages,
		      (vm_size_t)(size / 4096u) * sizeof(uint64_t));
	return answer;
}

int iommu_revoke(uint16_t bdf, uint64_t pa, uint64_t size)
{
	int	ok;

	mutex_lock(&iommu_domain_lock);
	ok = revoke_locked(bdf, pa, size);
	domain_unlock();
	return ok;
}

/*
 * #610: whether any device's grant of [pa, pa + size) still stands -- the
 * record a revoke looks up, in every domain.  A free path asks it of memory it
 * is about to give back: a grant still standing is a device that may still
 * reach the memory, which then reaches whoever is given it next.
 */
int iommu_grant_stands(uint64_t pa, uint64_t size)
{
	int stands = 0;

	mutex_lock(&iommu_domain_lock);
	for (unsigned d = 0; d < ndevice_domains && !stands; d++)
		for (unsigned i = 0; i < device_domains[d].ngrants; i++)
			if (device_domains[d].grants[i].pa == pa
			    && device_domains[d].grants[i].size == size) {
				stands = 1;
				break;
			}
	domain_unlock();
	return stands;
}

/*
 * #610: what a revoke takes back, asked at every boot and on every board of a
 * scratch domain in each table format -- the grant_take_back() a revoke runs,
 * on grants recorded as a grant records them.  The tables are real and no
 * engine sees them, so nothing is flushed: the flush is the revoke's other
 * half, which the invalidation-queue cases ask.
 *
 * Four grants in each, every page of each out of the device's reach, and the
 * page beside each still within it, for the take-back is the grant's and no
 * more:
 *  - a scatter-gather grant whose first frame lies just below the interrupt
 *    range, its others above 4 GiB: the revoke refused it whole, and its pages
 *    were freed with every one of them still mapped;
 *  - a scatter-gather grant whose first frame lies anywhere else;
 *  - a contiguous grant, from its IOVA;
 *  - an identity grant, each frame where it is.
 */
#define	TAKE_BACK_BESIDE	0x0000000000700000ULL	/* a neighbour's frame */

/*
 * A grant of `n' pages, mapped and recorded as a grant maps and records it,
 * with the page after it mapped too; then taken back.  `pa' is the grant's
 * frames, or for a contiguous grant its first; `identity' its frames when it
 * is an identity grant, each mapped where it is.  Wrong unless the take-back
 * said yes, no page of the grant is within the device's reach, and the
 * neighbour still is.
 */
static unsigned take_back_one(uint64_t iova, const uint64_t *pa, unsigned n,
			      int contiguous, uint64_t *identity)
{
	struct device_domain *s = &take_back_scratch;
	uint64_t beside = identity != 0 ? identity[n - 1] + 4096u
					: iova + (uint64_t)n * 4096u;
	unsigned k;
	int ok;

	if (s->ngrants >= IOMMU_MAX_GRANTS)
		return 1;

	for (k = 0; k < n; k++) {
		uint64_t at = identity != 0 ? identity[k]
					    : iova + (uint64_t)k * 4096u;
		uint64_t frame = identity != 0 ? at
			       : contiguous ? pa[0] + (uint64_t)k * 4096u
			       : pa[k];

		if (!iommu_domain_map(&s->domain, at, frame, 4096u, 1, 1))
			return 1;
	}
	if (!iommu_domain_map(&s->domain, beside,
			      identity != 0 ? beside : TAKE_BACK_BESIDE, 4096u,
			      1, 1))
		return 1;

	grant_record(s, &(const struct iommu_granted){
			.pa = pa[0], .iova = identity != 0 ? pa[0] : iova,
			.size = (uint64_t)n * 4096u, .pages = identity });
	ok = grant_take_back(s, &s->grants[s->ngrants - 1]);
	s->ngrants--;

	for (k = 0; k < n; k++)
		if (take_back_reachable(identity != 0 ? identity[k]
						      : iova + (uint64_t)k * 4096u))
			ok = 0;
	if (!take_back_reachable(beside))
		ok = 0;

	return ok ? 0 : 1;
}

int iommu_grant_take_back_check(unsigned *ran, unsigned *wrong)
{
	static const uint64_t below_ir[4] = {
		0x00000000FEDFF000ULL,	/* one page below 0xFEE00000 */
		0x0000000100000000ULL, 0x0000000100001000ULL,
		0x0000000100003000ULL
	};
	static const uint64_t plain[3] = {
		0x0000000000200000ULL, 0x0000000000340000ULL,
		0x0000000000201000ULL
	};
	static const uint64_t contiguous[1] = { 0x0000000000800000ULL };
	static uint64_t identity[2] = {
		0x0000000000500000ULL, 0x0000000000601000ULL
	};
	static const enum iommu_vendor vendors[2] = { IOMMU_INTEL, IOMMU_AMD };
	unsigned n = 0, bad = 0;

	for (unsigned v = 0; v < 2; v++) {
		struct device_domain *s = &take_back_scratch;

		s->identity = 0;
		s->ngrants = 0;
		s->next_low = 0;
		n += 4;
		if (!iommu_domain_create(&s->domain, vendors[v],
					 IOMMU_DOMAIN_PASSTHROUGH + 1u, 4)) {
			bad += 4;
			continue;
		}
		bad += take_back_one(IOMMU_IOVA_BASE, below_ir, 4, 0, 0);
		bad += take_back_one(IOMMU_IOVA_BASE + 0x10000ULL, plain, 3,
				     0, 0);
		bad += take_back_one(IOMMU_IOVA_BASE + 0x20000ULL, contiguous,
				     3, 1, 0);
		bad += take_back_one(0, identity, 2, 0, identity);
	}

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;
	return bad == 0;
}

/*
 * #610: a grant that fails once it has mapped, asked at every boot and on every
 * board of a scratch domain in each table format, through the grant_into() and
 * the grant_pages_into() a device's own grant runs.  In a boot that goes well
 * no grant fails there, so nothing had ever run what takes one back.
 *
 * Three pages each, after a grant of one page that must stay within reach.
 * What fails is the flush, which this domain's is told to (scratch_flush), or
 * the third frame, in the interrupt range where no frame may be mapped.  Then
 * every page is out of the device's reach by the last flush asked -- cleared
 * first, and flushed after -- and nothing is recorded.  Two of the cases have
 * the undo's own flush refused as well: those stand, recorded, the low window
 * hands their range to nothing else, and a revoke takes them back.
 */
static const struct {
	uint8_t		identity;	/* the domain is an identity one     */
	uint8_t		scattered;	/* by frames, or one contiguous range */
	uint8_t		stopped;	/* its third frame cannot be mapped  */
	uint8_t		narrow;		/* for a device that reaches 28 bits */
	uint8_t		refuse;		/* flushes refused, from the first   */
	int8_t		answer;
	uint8_t		asked;		/* flushes asked by the answer       */
	uint8_t		reached;	/* pages in reach at the last        */
} failed_grants[] = {
	{ 0, 0, 0, 0, 0, IOMMU_GRANTED,      1, 3 },	/* none refused */
	{ 1, 1, 0, 0, 0, IOMMU_GRANTED,      1, 3 },
	{ 0, 0, 0, 0, 1, IOMMU_NOT_GRANTED,  2, 0 },
	{ 0, 1, 0, 0, 1, IOMMU_NOT_GRANTED,  2, 0 },
	{ 0, 1, 1, 0, 0, IOMMU_NOT_GRANTED,  1, 0 },
	{ 1, 0, 0, 0, 1, IOMMU_NOT_GRANTED,  2, 0 },
	{ 1, 1, 0, 0, 1, IOMMU_NOT_GRANTED,  2, 0 },
	{ 1, 1, 1, 0, 0, IOMMU_NOT_GRANTED,  1, 0 },
	{ 0, 1, 0, 1, 2, IOMMU_STILL_MAPPED, 2, 0 },
	{ 1, 1, 0, 0, 2, IOMMU_STILL_MAPPED, 2, 0 },
};

#define	FAILED_PAGES	3u

static int failed_grant_one(unsigned which)
{
	static uint64_t pages[FAILED_PAGES];
	const uint64_t frames[FAILED_PAGES] = {
		0x0000000000200000ULL, 0x0000000000340000ULL,
		failed_grants[which].stopped ? IOMMU_INTERRUPT_RANGE_BASE
					     : 0x0000000000201000ULL
	};
	const uint64_t range = 0x0000000000800000ULL;
	const uint64_t size = FAILED_PAGES * 4096u;
	const uint64_t limit = failed_grants[which].narrow ? (1ULL << 28) - 1
							   : ~0ULL;
	const int scattered = failed_grants[which].scattered;
	struct device_domain *s = &take_back_scratch;
	uint64_t beside = 0, iova = 0, *kept = 0;
	int identity = failed_grants[which].identity, answer, ok;
	unsigned live;

	s->identity = identity;
	scratch_flush.n = 0;
	scratch_flush.refuse = 0;
	if (grant_into(s, 0, TAKE_BACK_BESIDE, 4096u, 1, 1, limit, &beside)
	    != IOMMU_GRANTED)
		return 0;
	live = s->ngrants;

	/* Where its pages will be: next in the window, or at their frames. */
	for (unsigned k = 0; k < FAILED_PAGES; k++)
		scratch_flush.at[k] = !identity
			? beside + (uint64_t)(k + 1u) * 4096u
			: scattered ? frames[k] : range + (uint64_t)k * 4096u;
	scratch_flush.n = FAILED_PAGES;
	scratch_flush.refuse = failed_grants[which].refuse;
	scratch_flush.asked = 0;

	answer = scattered
	       ? grant_pages_into(s, 0, frames, FAILED_PAGES, 1, 1, limit, pages,
				  &iova, &identity)
	       : grant_into(s, 0, range, size, 1, 1, limit, &iova);
	ok = answer == failed_grants[which].answer
	     && scratch_flush.asked == failed_grants[which].asked
	     && scratch_flush.reached == failed_grants[which].reached
	     && s->ngrants == live + (answer != IOMMU_NOT_GRANTED);

	/*
	 * One that stands keeps its range: the low window, searched from its
	 * base again, goes past it.  And a revoke takes it, or the one made.
	 */
	if (failed_grants[which].narrow) {
		uint64_t next = 0;

		s->next_low = 0;
		ok = ok && iova_take(s, 0, 4096u, limit, &next)
		     && next == scratch_flush.at[FAILED_PAGES - 1u] + 4096u;
	}
	if (answer != IOMMU_NOT_GRANTED)
		ok = ok && revoke_from(s, 0, scattered ? frames[0] : range,
				       size, &kept) == IOMMU_REVOKED
		     && scratch_flush.reached == 0;

	ok = ok && s->ngrants == live && take_back_reachable(beside);
	(void) revoke_from(s, 0, TAKE_BACK_BESIDE, 4096u, &kept);
	return ok;
}

/*
 * #1179: two devices of a group, one lent a buffer that the other has, in one
 * domain: which of the three pages is within reach once `a', `b' or neither has
 * let go, by the walk that the boot trusts over the records.
 */
#define	SHARED_A	0x0608u			/* 06:01.0 and 06:02.0 */
#define	SHARED_B	0x0610u

static unsigned shared_translated(struct device_domain *s)
{
	const uint64_t mine = 0x0000000000200000ULL, its = 0x0000000000340000ULL;
	uint64_t a = 0, b = 0, lent = 0, *kept = 0;
	unsigned bad = 0;

	/* Each its own address, the same page twice among them. */
	if (grant_into(s, SHARED_A, mine, 4096u, 1, 1, ~0ULL, &a) != IOMMU_GRANTED
	    || grant_into(s, SHARED_B, its, 4096u, 1, 1, ~0ULL, &b)
	       != IOMMU_GRANTED
	    || grant_into(s, SHARED_B, mine, 4096u, 1, 0, ~0ULL, &lent)
	       != IOMMU_GRANTED
	    || a == b || a == lent || b == lent)
		return 4;

	/* A flush refused, and nothing of the first's is gone. */
	scratch_flush.refuse = 1;
	if (grants_take_back(s, SHARED_A, 0) || s->ngrants != 3)
		bad++;

	/* What it was granted goes, and neither page of the other's does. */
	if (!grants_take_back(s, SHARED_A, 0) || s->ngrants != 2
	    || take_back_reachable(a) || !take_back_reachable(b)
	    || !take_back_reachable(lent))
		bad++;

	/* It has none to revoke, though the other has one of that page. */
	if (revoke_from(s, SHARED_A, mine, 4096u, &kept) != IOMMU_NOT_GRANTED
	    || !take_back_reachable(lent))
		bad++;
	if (revoke_from(s, SHARED_B, mine, 4096u, &kept) != IOMMU_REVOKED
	    || take_back_reachable(lent) || !take_back_reachable(b)
	    || !grants_take_back(s, SHARED_B, 0) || s->ngrants != 0
	    || take_back_reachable(b))
		bad++;
	return bad;
}

/* What the scratch domain lets a device do with the page at `at'. */
static unsigned scratch_access(uint64_t at)
{
	uint64_t pa = 0;
	int read = 0, write = 0;

	if (!iommu_domain_walk(&take_back_scratch.domain, at, &pa, &read, &write)
	    || pa != at)
		return 0;
	return access_of(read, write);
}

static unsigned shared_identity(struct device_domain *s)
{
	static const uint64_t frames[3] = {
		0x0000000000500000ULL, 0x0000000000601000ULL,
		0x0000000000702000ULL
	};
	static uint64_t pages[3];
	const unsigned rd = IOMMU_RESERVED_READ, wr = IOMMU_RESERVED_WRITE;
	uint64_t at = 0, *kept = 0;
	unsigned bad = 0;
	int identity = 0;

	/* Three pages the first reads, and one of them the second writes. */
	if (grant_pages_into(s, SHARED_A, frames, 3, 1, 0, ~0ULL, pages, &at,
			     &identity) != IOMMU_GRANTED || !identity
	    || grant_into(s, SHARED_B, frames[1], 4096u, 0, 1, ~0ULL, &at)
	       != IOMMU_GRANTED
	    || scratch_access(frames[0]) != rd
	    || scratch_access(frames[1]) != (rd | wr))
		return 3;

	/* A second page of the second's that cannot be: it takes none away. */
	scratch_flush.refuse = 1;
	if (grant_into(s, SHARED_B, frames[2], 4096u, 0, 1, ~0ULL, &at)
	    != IOMMU_NOT_GRANTED || scratch_access(frames[2]) != rd)
		bad++;
	if (revoke_from(s, SHARED_B, frames[1], 4096u, &kept) != IOMMU_REVOKED
	    || scratch_access(frames[1]) != rd)
		bad++;

	/* And the first gone, the second still writes what it writes. */
	if (grant_into(s, SHARED_B, frames[1], 4096u, 0, 1, ~0ULL, &at)
	    != IOMMU_GRANTED
	    || !grants_take_back(s, SHARED_A, 0)
	    || scratch_access(frames[0]) != 0 || scratch_access(frames[1]) != wr
	    || !grants_take_back(s, SHARED_B, 0)
	    || scratch_access(frames[1]) != 0)
		bad++;
	return bad;
}

int iommu_shared_domain_check(unsigned *ran, unsigned *wrong)
{
	static const enum iommu_vendor vendors[2] = { IOMMU_INTEL, IOMMU_AMD };
	struct device_domain *s = &take_back_scratch;
	unsigned n = 0, bad = 0;

	for (unsigned v = 0; v < 2; v++) {
		s->ngrants = 0;
		s->next_low = 0;
		s->nusers = 2;
		scratch_flush.n = 0;
		scratch_flush.refuse = 0;
		n += 7;
		if (!iommu_domain_create(&s->domain, vendors[v],
					 IOMMU_DOMAIN_PASSTHROUGH + 1u, 4)) {
			bad += 7;
			continue;
		}
		s->domain.next_iova = IOMMU_IOVA_BASE;
		s->identity = 0;
		bad += shared_translated(s);
		s->ngrants = 0;
		s->identity = 1;
		bad += shared_identity(s);
	}
	s->nusers = 0;
	s->ngrants = 0;
	s->identity = 0;

	*ran = n;
	*wrong = bad;
	return bad == 0;
}

int iommu_failed_grant_check(unsigned *ran, unsigned *wrong)
{
	static const enum iommu_vendor vendors[2] = { IOMMU_INTEL, IOMMU_AMD };
	const unsigned cases = sizeof(failed_grants) / sizeof(failed_grants[0]);
	unsigned n = 0, bad = 0;

	for (unsigned v = 0; v < 2; v++) {
		struct device_domain *s = &take_back_scratch;

		s->ngrants = 0;
		s->next_low = 0;
		n += cases;
		if (!iommu_domain_create(&s->domain, vendors[v],
					 IOMMU_DOMAIN_PASSTHROUGH + 1u, 4)) {
			bad += cases;
			continue;
		}
		s->domain.next_iova = IOMMU_IOVA_BASE;
		for (unsigned i = 0; i < cases; i++)
			if (!failed_grant_one(i))
				bad++;
	}

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;
	return bad == 0;
}

/*
 * #610: a device's reserved memory, asked at every boot and on every board, of
 * literal tables and of a scratch domain in each table format: no board booted
 * here but omen has a region, and its devices with one have no driver.
 *
 * The regions, and whose: 0 and 1 are 00:14.0's, omen's USB controller's and
 * one of two pages in the window addresses are handed out from; 2 is for no
 * device to reach, and for every one; 3 and 4 are in the low window, 3 read by
 * bus 1 and by what is behind 00:1c.0, 4 written by bus 1 and beginning in the
 * middle of 3's page; 5 is another segment's, and of a route that ends nowhere.
 * The others are each what a domain cannot hold.
 */
#define	REGION_SCOPE(k, seg, b, d, f, ld, lf, loc, b1, b2) \
	{ .kind = (k), .segment = (seg), .bus = (b), .dev = (d), .func = (f), \
	  .last_bus = (b), .last_dev = (ld), .last_func = (lf), .depth = 1, \
	  .located = (loc), .below_first = (b1), .below_last = (b2) }

static const struct iommu_scope region_scopes[] = {
	REGION_SCOPE(IOMMU_SCOPE_ENDPOINT, 0, 0, 0x14, 0, 0x14, 0, 1, 0, 0),
	REGION_SCOPE(IOMMU_SCOPE_ENDPOINT, 0, 1, 0x00, 0, 0x1f, 7, 1, 0, 0),
	REGION_SCOPE(IOMMU_SCOPE_BRIDGE, 0, 0, 0x1c, 0, 0x1c, 0, 1, 2, 3),
	REGION_SCOPE(IOMMU_SCOPE_ENDPOINT, 1, 0, 0x02, 0, 0x02, 0, 1, 0, 0),
	REGION_SCOPE(IOMMU_SCOPE_ENDPOINT, 0, 0, 0x02, 0, 0x02, 0, 0, 0, 0),
};

#undef	REGION_SCOPE

#define	REGION_RW	(IOMMU_RESERVED_READ | IOMMU_RESERVED_WRITE)
#define	REGION_LOW	IOMMU_IOVA_LOW_BASE
#define	REGION_NEVER	0x00000000000F0000ULL

static const struct iommu_reserved region_table[] = {
	{ 0, REGION_RW, 0, 0, 0x79DCF000ULL, 0x79DEEFFFULL, 0, 1 },
	{ 0, REGION_RW, 0, 0, IOMMU_IOVA_BASE + 0x1000u,
	  IOMMU_IOVA_BASE + 0x2FFFu, 0, 1 },
	{ 0, 0, 1, 0, REGION_NEVER, REGION_NEVER + 0xFFFu, 0, 0 },
	{ 0, IOMMU_RESERVED_READ, 0, 0, REGION_LOW + 0x2000u,
	  REGION_LOW + 0x2FFFu, 1, 2 },
	{ 0, IOMMU_RESERVED_WRITE, 0, 0, REGION_LOW + 0x2800u,
	  REGION_LOW + 0x37FFu, 1, 1 },
	{ 1, REGION_RW, 0, 0, 0x00200000ULL, 0x00200FFFULL, 3, 2 },
	{ 0, REGION_RW, 0, 0, 0x00300000ULL, 0x002FFFFFULL, 0, 0 },
	{ 0, 0, 0, 0, 0x00300000ULL, 0x002FFFFFULL, 0, 0 },
	{ 0, REGION_RW, 0, 1, 0x00300000ULL, 0x00300FFFULL, 0, 0 },
	{ 0, REGION_RW, 0, 0, 0xFEDFF000ULL, 0xFEE00FFFULL, 0, 0 },
	{ 0, REGION_RW, 0, 0, 0x7FFFFFF000ULL, 0x8000000FFFULL, 0, 0 },
	{ 0, REGION_RW, 0, 0, REGION_NEVER + 0x800u, REGION_NEVER + 0x17FFu,
	  0, 0 },
	{ 0, REGION_RW, 0, 0, 0x100000000ULL, 0x200000FFFULL, 0, 0 },
};

enum {	/* the last seven, by what is in the way */
	REGION_BACKWARDS = 6, REGION_NEVER_BACKWARDS, REGION_IN_RAM,
	REGION_INTERRUPTS, REGION_DEEP, REGION_FORBIDDEN, REGION_VAST
};

/* Whether a domain that ends at `top' refuses these regions, and by which. */
static int region_refused(uint32_t regions, uint64_t top, unsigned by)
{
	unsigned which = ~0u;

	take_back_scratch.reserve = region_table;
	take_back_scratch.regions = regions;
	return regions_refused(&take_back_scratch, top, &which) != 0
	       && which == by;
}

/* The scratch domain made a device's, `bdf''s regions mapped in it. */
static int region_domain(enum iommu_vendor vendor, uint16_t bdf)
{
	struct device_domain *s = &take_back_scratch;

	s->identity = 0;
	s->nusers = 0;
	s->ngrants = 0;
	s->next_low = 0;
	scratch_flush.n = 0;
	scratch_flush.refuse = 0;
	s->reserve = region_table;
	s->regions = regions_of(region_table, 6, region_scopes, bdf);
	if (!iommu_domain_create(&s->domain, vendor,
				 IOMMU_DOMAIN_PASSTHROUGH + 1u, 3))
		return 0;
	s->domain.next_iova = IOMMU_IOVA_BASE;
	return regions_map(s);
}

/* What the device may do at `at' in the scratch domain, one to one. */
static unsigned region_access(uint64_t at)
{
	uint64_t pa;
	int read = 0, write = 0;

	if (!iommu_domain_walk(&take_back_scratch.domain, at, &pa, &read, &write)
	    || (!read && !write))
		return 0;
	return (read ? IOMMU_RESERVED_READ : 0u)
	     | (write ? IOMMU_RESERVED_WRITE : 0u) | (pa == at ? 0u : 0x80u);
}

int iommu_region_check(unsigned *ran, unsigned *wrong)
{
	static const enum iommu_vendor vendors[2] = { IOMMU_INTEL, IOMMU_AMD };
	static const uint16_t both[2] = { 0x00A0, 0x0128 };
	static uint64_t pages[3];
	const uint64_t usb = region_table[0].base;
	const uint64_t scattered[3] = { 0x00200000ULL, 0x00340000ULL,
					REGION_NEVER };
	const uint64_t frame = 0x00500000ULL, narrow = (1ULL << 28) - 1;
	struct device_domain *s = &take_back_scratch;
	unsigned r = 0, w = 0, held;

#define	REGION_CASE(cond)	do { r++; if (!(cond)) w++; } while (0)

	/* Whose they are: named, in a range, behind a bridge, everybody's. */
	REGION_CASE(regions_of(region_table, 6, region_scopes, 0x00A0) == 0x07u);
	REGION_CASE(regions_of(region_table, 6, region_scopes, 0x0128) == 0x1Cu);
	REGION_CASE(regions_of(region_table, 6, region_scopes, 0x0310) == 0x0Cu);
	REGION_CASE(regions_of(region_table, 6, region_scopes, 0x0010) == 0x04u);

	/* #1179: a domain for 00:14.0 and for 01:05.0 holds the two's. */
	REGION_CASE(regions_of_all(region_table, 6, region_scopes, both, 2)
		    == 0x1Fu);

	/* The depth is the shallowest that holds them, where there is one. */
	REGION_CASE(levels_for(0x18u, 0) == 3
		    && levels_for(0x18u, depth_top(3)) == 3
		    && levels_for(0x18u, depth_top(3) + 1) == 4
		    && levels_for(0x08u, depth_top(3) + 1) == 0);

	/* What a domain cannot hold, by what is in the way. */
	REGION_CASE(!region_refused(0x07u, depth_top(3), 0)
		    && !region_refused(0x1Cu, depth_top(3), 3));
	REGION_CASE(region_refused(1u << REGION_BACKWARDS, depth_top(3),
				   REGION_BACKWARDS));
	REGION_CASE(region_refused(1u << REGION_NEVER_BACKWARDS, depth_top(3),
				   REGION_NEVER_BACKWARDS));
	REGION_CASE(region_refused(1u << REGION_IN_RAM, depth_top(3),
				   REGION_IN_RAM));
	REGION_CASE(region_refused(1u << REGION_INTERRUPTS, depth_top(3),
				   REGION_INTERRUPTS));
	REGION_CASE(region_refused(1u << REGION_DEEP, depth_top(3), REGION_DEEP)
		    && !region_refused(1u << REGION_DEEP, depth_top(4),
				       REGION_DEEP));
	REGION_CASE(region_refused(1u << REGION_FORBIDDEN | 0x04u, depth_top(3),
				   REGION_FORBIDDEN)
		    && !region_refused(1u << REGION_FORBIDDEN, depth_top(3),
				       REGION_FORBIDDEN));
	REGION_CASE(region_refused(1u << REGION_VAST, depth_top(4),
				   REGION_VAST));

	/* AMD's special addresses are in no domain, however deep. */
	s->domain.vendor = IOMMU_AMD;
	s->domain.levels = 4;
	REGION_CASE(domain_top(s, ~0ULL) < IOMMU_AMD_SPECIAL_BASE);

	for (unsigned v = 0; v < 2; v++) {
		uint64_t a = 0, b = 0, c = 0, *kept = 0;
		int identity = 0;

		/* 00:14.0's 34 pages, one to one, and none beside them. */
		REGION_CASE(region_domain(vendors[v], 0x00A0)
			    && regions_pages(s, &held) == 34 && held == 34
			    && region_access(usb) == REGION_RW
			    && region_access(usb - 4096u) == 0
			    && region_access(region_table[0].limit + 1) == 0
			    && region_access(IOMMU_IOVA_BASE) == 0
			    && region_access(IOMMU_IOVA_BASE + 0x3000u) == 0
			    && region_access(REGION_NEVER) == 0);

		/* Two pages do not fit before region 1, and go past it. */
		REGION_CASE(grant_into(s, 0, frame, 2 * 4096u, 1, 1, ~0ULL, &a)
			    == IOMMU_GRANTED && a == IOMMU_IOVA_BASE + 0x3000u);

		/* No page of region 2, by itself or among others. */
		REGION_CASE(grant_into(s, 0, REGION_NEVER, 4096u, 1, 1, ~0ULL,
				       &b) == IOMMU_NOT_GRANTED
			    && grant_pages_into(s, 0, scattered, 3, 1, 1, ~0ULL,
						pages, &b, &identity)
			       == IOMMU_NOT_GRANTED
			    && s->ngrants == 1);

		/*
		 * Released with the flush refused, the grant is still there;
		 * then, the grant's first page out of reach when the flush is
		 * asked, and the region's in it, nothing is but the regions.
		 */
		scratch_flush.at[0] = a;
		scratch_flush.at[1] = usb;
		scratch_flush.n = 2;
		scratch_flush.refuse = 1;
		REGION_CASE(!domain_rest(s) && s->ngrants == 1);
		scratch_flush.asked = 0;
		REGION_CASE(domain_rest(s) && scratch_flush.asked == 1
			    && scratch_flush.reached == 1 && s->ngrants == 0
			    && region_access(a) == 0
			    && regions_pages(s, &held) == 34 && held == 34);

		/*
		 * Bus 1's two regions: the page they share is read and written,
		 * the next only written; and a device of 28 bits is given the
		 * two pages below them, then the one above.
		 */
		REGION_CASE(region_domain(vendors[v], 0x0128)
			    && regions_pages(s, &held) == 3 && held == 3
			    && region_access(REGION_LOW + 0x2000u) == REGION_RW
			    && region_access(REGION_LOW + 0x3000u)
			       == IOMMU_RESERVED_WRITE);
		REGION_CASE(iova_place(s, 2 * 4096u, narrow, 0x20000000ULL, &a)
			    && a == REGION_LOW
			    && iova_place(s, 4096u, narrow, 0x20000000ULL, &b)
			    && b == REGION_LOW + 0x4000u);

		/* An identity domain: beside a region, and not over one. */
		s->identity = 1;
		REGION_CASE(grant_into(s, 0, REGION_LOW + 0x3000u, 4096u, 1, 1,
				       ~0ULL, &c) == IOMMU_NOT_GRANTED
			    && grant_into(s, 0, REGION_LOW + 0x4000u, 4096u, 1,
					  1, ~0ULL, &c) == IOMMU_GRANTED
			    && c == REGION_LOW + 0x4000u
			    && revoke_from(s, 0, REGION_LOW + 0x4000u, 4096u,
					   &kept) == IOMMU_REVOKED
			    && region_access(REGION_LOW + 0x3000u)
			       == IOMMU_RESERVED_WRITE);
	}
	take_back_scratch.regions = 0;

#undef	REGION_CASE

	*ran = r;
	*wrong = w;
	return w == 0;
}

/*
 * #610: and this machine's own.  Scope `n' of the reserved regions, counted
 * over all of them: one, and which function, where it names by itself one that
 * must reach the region, zero where it does not, and less past the last.
 */
static int region_names(unsigned n, uint16_t *bdf)
{
	for (unsigned i = 0; i < nreserved; n -= reserved[i++].scope_count) {
		const struct iommu_scope *s;

		if (n >= reserved[i].scope_count)
			continue;
		s = &scopes[reserved[i].scope_first + n];
		*bdf = (uint16_t)((s->bus << 8) | (s->dev << 3) | s->func);
		return reserved[i].access != 0 && s->segment == 0 && s->located
		       && s->kind == IOMMU_SCOPE_ENDPOINT
		       && s->last_bus == s->bus && s->last_dev == s->dev
		       && s->last_func == s->func;
	}
	return -1;
}

enum iommu_region_device iommu_region_device(unsigned *at, uint16_t *bdf)
{
	int names;

	/* A device asked keeps its slot, and half of them are for drivers. */
	if (!iommu_can_isolate()
	    || ndevice_domains >= IOMMU_MAX_DEVICE_DOMAINS / 2)
		return IOMMU_REGION_NO_MORE;

	while ((names = region_names(*at, bdf)) >= 0) {
		unsigned n = (*at)++, which;
		uint16_t before;

		for (unsigned i = 0; names && i < n; i++)
			if (region_names(i, &before) > 0 && before == *bdf)
				names = 0;	/* asked already */

		const uint16_t *ids;
		unsigned many = policed(bdf, &ids);

		if (names && many != 0
		    && pci_cfg_read(0, (uint8_t)(*bdf >> 8),
				    (uint8_t)((*bdf >> 3) & 0x1F),
				    (uint8_t)(*bdf & 7), PCI_VENDOR_ID)
		       != 0xFFFFFFFFu)
			return regions_given(&region_scratch,
					     regions_of_all(reserved, nreserved,
							    scopes, ids, many),
					     &which)
			       == 0 ? IOMMU_REGION_HELD : IOMMU_REGION_REFUSED;
	}
	return IOMMU_REGION_NO_MORE;
}

unsigned iommu_region_pages(uint16_t bdf, unsigned *held)
{
	const struct device_domain *s;
	unsigned n = 0;

	*held = 0;
	mutex_lock(&iommu_domain_lock);
	s = group_slot(bdf);
	if (s != 0)
		n = regions_pages(s, held);
	domain_unlock();
	return n;
}

/*
 * #610: the ids that pass through, on a literal configuration space and
 * literal scopes: two functions on bus 0 and a bridge of each kind, a device
 * behind each, and what the tables name.
 */
static uint32_t ids_literal(uint8_t bus, uint8_t dev, uint8_t func,
			    uint16_t reg, void *arg)
{
	/* 00:00.0, 00:1c.0 (to bus 1), 00:1d.3 (to bus 2), 01:03.0, 02:04.1 */
	static const uint16_t there[] = { 0x0000, 0x00E0, 0x00EB, 0x0118, 0x0221 };
	uint16_t bdf = (uint16_t)((bus << 8) | (dev << 3) | func);

	(void)reg;
	(void)arg;
	for (unsigned i = 0; i < sizeof(there) / sizeof(there[0]); i++)
		if (there[i] == bdf)
			return 0x11E81234u;
	return 0xFFFFFFFFu;
}

int iommu_ids_check(unsigned *ran, unsigned *wrong)
{
	static struct pci_above above[PCI_TREE_BUSES];
	static struct iommu_groups g;
	static uint8_t ids[65536 / 8];
	static const struct iommu_scope named[] = {
		{ .kind = IOMMU_SCOPE_IOAPIC, .bus = 0xF0, .dev = 0x1F,
		  .last_bus = 0xF0, .last_dev = 0x1F, .depth = 1, .located = 1 },
		{ .kind = IOMMU_SCOPE_ENDPOINT, .bus = 0xFF,
		  .last_bus = 0xFF, .last_dev = 0x1F, .last_func = 7,
		  .depth = 1, .located = 1, .aliased = 1, .alias = 0x00A5 },
		{ .kind = IOMMU_SCOPE_ENDPOINT, .func = 2, .last_bus = 0xFF,
		  .last_dev = 0x1F, .last_func = 6, .depth = 1, .located = 1 },
		{ .kind = IOMMU_SCOPE_ENDPOINT, .segment = 1, .dev = 9,
		  .last_dev = 9, .depth = 1, .located = 1 },
		{ .kind = IOMMU_SCOPE_ENDPOINT, .dev = 10, .last_dev = 10,
		  .depth = 2, .located = 0 },
	};
	static const struct { uint16_t id; uint8_t passes; } ask[] = {
		{ 0x0000, 1 }, { 0x00E0, 1 },	/* a function that answers     */
		{ 0x00EB, 1 },			/* and one with no function 0  */
		{ 0x0118, 1 }, { 0x0221, 1 },	/* behind a bridge of each kind */
		{ 0x0200, 1 },			/* what 02:04.1 may send as    */
		{ 0x0100, 0 },			/* bus 1's send as 00:1c.0     */
		{ 0x0001, 0 }, { 0x0222, 0 },	/* nobody, beside somebody     */
		{ 0x0300, 0 },			/* nor on a bus nobody has     */
		{ 0xF0F8, 1 },			/* an I/O APIC's               */
		{ 0x00A5, 1 }, { 0xFF28, 0 },	/* an alias, not its range     */
		{ 0x0010, 0 },			/* in a range, and no function */
		{ 0x0048, 0 }, { 0x0050, 0 },	/* another segment's, nobody's */
	};
	unsigned r = 0, w = 0, marked;

	above[1].kind = PCI_ABOVE_BRIDGE;
	above[1].bridge = 0x00E0;
	above[2].kind = PCI_ABOVE_PCIE_TO_PCI;
	above[2].bridge = 0x00EB;

	iommu_groups_build(&g, ids_literal, 0, above, named,
			   sizeof(named) / sizeof(named[0]));
	marked = ids_fill(ids, ids_literal, 0, above, &g, named,
			  sizeof(named) / sizeof(named[0]));
	for (unsigned i = 0; i < sizeof(ask) / sizeof(ask[0]); i++) {
		r++;
		if (((ids[ask[i].id >> 3] >> (ask[i].id & 7)) & 1u)
		    != ask[i].passes)
			w++;
	}
	r++;
	if (marked != 8)
		w++;

	*ran = r;
	*wrong = w;
	return w == 0;
}

/*
 * #610: the domain ids, asked of literal tables at every boot: the ids an
 * Intel engine holds by its CAP.ND, and the id domain_id_pick() gives a new
 * domain beside live ones -- the same function domain_open() asks of
 * device_domains[].  The tables are records only: no domain is built.
 */
static struct device_domain	id_scratch[IOMMU_MAX_DEVICE_DOMAINS];

/* The id given beside the live ids `ids', `n' of them, under `limit'. */
static uint16_t id_scratch_pick(const uint16_t *ids, unsigned n, unsigned limit)
{
	for (unsigned i = 0; i < n; i++)
		id_scratch[i].domain.id = ids[i];
	return domain_id_pick(id_scratch, n, 0, 0, limit);
}

int iommu_domain_id_check(unsigned *ran, unsigned *wrong)
{
	static const struct {
		uint64_t	cap;
		unsigned	ids;
	} nd[] = {
		{ 0x0000000000000000ULL, 16 },		/* ND 000b: 4-bit ids */
		{ 0x00d2008c40660462ULL, 256 },		/* omen's engine 1, 010b */
		{ 0x80d2008c222f0606ULL, 65536 },	/* QEMU's, 110b */
		{ 0x0000000000000007ULL, 16 },		/* 111b, reserved: the fewest */
	};
	static const uint16_t two_three[2] = { 2, 3 };
	static const uint16_t after_release[2] = { 4, 3 };	/* 2 released */
	static const uint16_t gap[2] = { 2, 4 };
	static const uint16_t sixteen[16] = {
		3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14, 17, 16
	};
	static const uint16_t retired_three[1] = { 3 };
	unsigned r = 0, w = 0;

#define	ID_CASE(cond)	do { r++; if (!(cond)) w++; } while (0)

	for (unsigned i = 0; i < sizeof(nd) / sizeof(nd[0]); i++)
		ID_CASE(iommu_vtd_domain_ids(nd[i].cap) == nd[i].ids);

	/* The first device domain: not 0, not pass-through's 1. */
	ID_CASE(id_scratch_pick(0, 0, 65536) == 2);
	/* Beside two live ones, the next. */
	ID_CASE(id_scratch_pick(two_three, 2, 65536) == 4);
	/* After a release moved the last slot into the freed one: not 3. */
	ID_CASE(id_scratch_pick(after_release, 2, 65536) == 2);
	/* A freed id comes back, below the live ones. */
	ID_CASE(id_scratch_pick(gap, 2, 65536) == 3);
	/* An engine of 4-bit ids holding 2 to 15: none left, and none given. */
	ID_CASE(id_scratch_pick(sixteen, 14, 16) == 0);
	/* The same fourteen on an engine of 64: the next above them. */
	ID_CASE(id_scratch_pick(sixteen, 14, 64) == 16);
	/* Every slot taken, the ids out of order: above them all. */
	ID_CASE(id_scratch_pick(sixteen, 16, 256) == 18);
	/* A limit with no room above pass-through: nothing. */
	ID_CASE(id_scratch_pick(0, 0, 2) == 0);
	/* Beside a live 2, a retired 3 is not given either (#610, an attach
	 * that could not be undone for certain). */
	id_scratch[0].domain.id = 2;
	ID_CASE(domain_id_pick(id_scratch, 1, retired_three, 1, 65536) == 4);

#undef	ID_CASE

	if (ran)
		*ran = r;
	if (wrong)
		*wrong = w;
	return w == 0;
}

/*
 * #610: which engine covers a function, asked of literal tables at every boot
 * through unit_for_in(), which iommu_unit_for() asks of this machine's.  Unit
 * 0 names a function, an I/O APIC, an HPET, a namespace, a route whose first
 * bridge is not there, a range as AMD's tables give one, a bridge of another
 * segment, a device two hops away and a bridge with buses 4 to 6 behind it;
 * the second table adds unit 1, which claims the rest of segment 0.
 */
#define	COVER_SCOPE(k, b, d, f, lb, ld, lf, dep, seg, loc, b1, b2) \
	{ .kind = (k), .segment = (seg), .bus = (b), .dev = (d), .func = (f), \
	  .last_bus = (lb), .last_dev = (ld), .last_func = (lf), \
	  .depth = (dep), .located = (loc), .below_first = (b1), \
	  .below_last = (b2) }

static const struct iommu_scope cover_scopes[] = {
	COVER_SCOPE(IOMMU_SCOPE_ENDPOINT, 0x00, 0x1f, 0, 0x00, 0x1f, 0, 1, 0,
		    1, 0, 0),
	COVER_SCOPE(IOMMU_SCOPE_IOAPIC, 0xf0, 0x1f, 0, 0xf0, 0x1f, 0, 1, 0,
		    1, 0, 0),
	COVER_SCOPE(IOMMU_SCOPE_HPET, 0x00, 0x1e, 6, 0x00, 0x1e, 6, 1, 0,
		    1, 0, 0),
	COVER_SCOPE(IOMMU_SCOPE_NAMESPACE, 0x00, 0x15, 0, 0x00, 0x15, 0, 1, 0,
		    1, 0, 0),
	COVER_SCOPE(IOMMU_SCOPE_ENDPOINT, 0x00, 0x1c, 0, 0x00, 0x1c, 0, 2, 0,
		    0, 0, 0),
	COVER_SCOPE(IOMMU_SCOPE_ENDPOINT, 0x01, 0x00, 0, 0x01, 0x1f, 7, 1, 0,
		    1, 0, 0),
	COVER_SCOPE(IOMMU_SCOPE_BRIDGE, 0x00, 0x01, 0, 0x00, 0x01, 0, 1, 1,
		    1, 8, 9),
	COVER_SCOPE(IOMMU_SCOPE_ENDPOINT, 0x03, 0x02, 1, 0x03, 0x02, 1, 2, 0,
		    1, 0, 0),
	COVER_SCOPE(IOMMU_SCOPE_BRIDGE, 0x00, 0x1b, 0, 0x00, 0x1b, 0, 1, 0,
		    1, 4, 6),
};

#undef	COVER_SCOPE

static struct iommu_unit	cover_units[2];

int iommu_coverage_check(unsigned *ran, unsigned *wrong)
{
	static const struct {
		unsigned	nunits;
		uint16_t	segment;
		uint8_t		bus, dev, func;
		int		unit;
	} cases[] = {
		{ 1, 0, 0x00, 0x1f, 0,  0 },	/* the function it names */
		{ 1, 0, 0x00, 0x02, 0, -1 },	/* one it does not */
		{ 1, 0, 0xf0, 0x1f, 0, -1 },	/* the I/O APIC's numbers */
		{ 1, 0, 0x00, 0x1e, 6, -1 },	/* the HPET's */
		{ 1, 0, 0x00, 0x15, 0, -1 },	/* the namespace's */
		{ 1, 0, 0x00, 0x1c, 0, -1 },	/* a route that ends nowhere */
		{ 1, 0, 0x01, 0x10, 3,  0 },	/* inside the range */
		{ 1, 0, 0x00, 0x01, 0, -1 },	/* the bridge is segment 1's */
		{ 1, 0, 0x08, 0x00, 0, -1 },	/* and so are its buses */
		{ 1, 0, 0x03, 0x02, 1,  0 },	/* a device two hops away */
		{ 1, 0, 0x03, 0x02, 0, -1 },	/* and not its neighbour */
		{ 1, 0, 0x00, 0x1b, 0,  0 },	/* the bridge of a hierarchy */
		{ 1, 0, 0x04, 0x00, 0,  0 },	/* the first bus behind it */
		{ 1, 0, 0x06, 0x1f, 7,  0 },	/* and the last */
		{ 1, 0, 0x07, 0x00, 0, -1 },	/* and the one after */
		{ 2, 0, 0x00, 0x02, 0,  1 },	/* the rest: the catch-all */
		{ 2, 0, 0x00, 0x1f, 0,  0 },	/* named beats the rest */
		{ 2, 0, 0xf0, 0x1f, 0,  1 },	/* not named: the rest */
	};
	unsigned r = 0, w = 0;

	cover_units[0].segment = 0;
	cover_units[0].covers_rest = 0;
	cover_units[0].scope_first = 0;
	cover_units[0].scope_count = sizeof(cover_scopes) / sizeof(cover_scopes[0]);
	cover_units[1].segment = 0;
	cover_units[1].covers_rest = 1;
	cover_units[1].scope_first = 0;
	cover_units[1].scope_count = 0;

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		r++;
		if (unit_for_in(cover_units, cases[i].nunits, cover_scopes,
				cases[i].segment, cases[i].bus, cases[i].dev,
				cases[i].func) != cases[i].unit)
			w++;
	}

	if (ran)
		*ran = r;
	if (wrong)
		*wrong = w;
	return w == 0;
}

/*
 * #610: whose id a function's requests carry, on literal tables -- the IVRS's
 * alias entries, a range that sends as its first, a function that sends as
 * another and one that sends as itself, and a bus behind a PCI Express to PCI
 * bridge, whose tree pci_tree_check() asks of a configuration space.
 */
#define	ALIAS_SCOPE(b, d, f, lb, ld, lf, a) \
	{ .kind = IOMMU_SCOPE_ENDPOINT, .bus = (b), .dev = (d), .func = (f), \
	  .last_bus = (lb), .last_dev = (ld), .last_func = (lf), .depth = 1, \
	  .located = 1, .aliased = 1, .alias = (a) }

static const struct iommu_scope alias_scopes[] = {
	ALIAS_SCOPE(0x01, 0x00, 0, 0x01, 0x1f, 7, 0x0100),
	ALIAS_SCOPE(0x03, 0x02, 0, 0x03, 0x02, 0, 0x0300),
	ALIAS_SCOPE(0x04, 0x00, 0, 0x04, 0x00, 0, 0x0400),
};

#undef	ALIAS_SCOPE

int iommu_alias_check(unsigned *ran, unsigned *wrong)
{
	static const struct {
		uint16_t	bdf;
		int		shares;
		uint16_t	as;
	} cases[] = {
		{ 0x0128, 1, 0x0100 },	/* in a range that sends as its first */
		{ 0x0100, 1, 0x0100 },	/* and that first, others' id too     */
		{ 0x0310, 1, 0x0300 },	/* one that sends as another          */
		{ 0x0300, 1, 0x0300 },	/* and that other                     */
		{ 0x0308, 0, 0x0308 },	/* its neighbour, that does neither   */
		{ 0x0400, 0, 0x0400 },	/* one that sends as itself           */
		{ 0x0218, 1, 0x0200 },	/* behind the bridge, in no entry     */
		{ 0x00e0, 0, 0x00e0 },	/* and that bridge                    */
	};
	static struct pci_above	above[PCI_TREE_BUSES];
	unsigned r = 0, w = 0;

	above[2].kind = PCI_ABOVE_PCIE_TO_PCI;
	above[2].last = 2;
	above[2].bridge = 0x00e0;

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint16_t as = 0xFFFFu;

		r++;
		if (shares_id_in(alias_scopes,
				 sizeof(alias_scopes) / sizeof(alias_scopes[0]),
				 above, cases[i].bdf, &as) != cases[i].shares
		    || as != cases[i].as)
			w++;
	}

	*ran = r;
	*wrong = w;
	return w == 0;
}

/*
 * #1179: a function that a task may claim: there, no bridge, and not function 0
 * once more under another number, which a device of one function may answer to.
 */
static int claimable(uint16_t id)
{
	uint8_t bus = (uint8_t)(id >> 8), dev = (uint8_t)((id >> 3) & 0x1F);
	uint32_t head = pci_cfg_read(0, bus, dev, (uint8_t)(id & 7),
				     PCI_HDR_DWORD);

	return head != 0xFFFFFFFFu
	    && (PCI_HEADER_TYPE_OF(head) & PCI_HEADER_TYPE_MASK)
	       == PCI_HEADER_TYPE_NORMAL
	    && ((id & 7) == 0
		|| (PCI_HEADER_TYPE_OF(pci_cfg_read(0, bus, dev, 0,
						    PCI_HDR_DWORD))
		    & PCI_HEADER_MULTIFUNC) != 0);
}

/* Whether the engines read, for each id that `bdf' is one device with, a domain
 * in which the page at `iova' is the one at `pa'. */
static int group_reaches(uint16_t bdf, uint64_t iova, uint64_t pa)
{
	const struct device_domain *s;
	const uint16_t *ids;
	uint64_t at = 0;
	int read = 0, write = 0, ok;
	unsigned n;

	mutex_lock(&iommu_domain_lock);
	s = group_slot(bdf);
	n = policed(&bdf, &ids);
	ok = s != 0 && n != 0
	     && iommu_domain_walk(&s->domain, iova, &at, &read, &write)
	     && at == pa && read && write;
	for (unsigned i = 0; ok && i < n; i++)
		ok = found_vendor == IOMMU_INTEL
		     ? iommu_vtd_walks(ids[i], &s->domain)
		     : iommu_amd_walks(ids[i], &s->domain);
	domain_unlock();
	return ok;
}

/*
 * #1179: a group of this machine's, asked of one of its functions, `a', and of
 * another, `b', where it has two, as their claims and their drivers ask: what is
 * wrong, or zero.  Each is granted a page of `pa'.
 */
static const char *group_tried(uint16_t a, uint16_t b, unsigned slot,
			       const uint64_t pa[2])
{
	uint64_t ia = 0, ib = 0, address = 0;
	uint32_t data = 0;

	if (iommu_device_close(a) != IOMMU_CLOSED
	    || iommu_device_reach(a) != IOMMU_REACHES_NOTHING
	    || iommu_device_reach(b) != IOMMU_REACHES_NOTHING)
		return "a claim of one did not close them all";
	if (iommu_grant(a, pa[0], 4096u, 1, 1, ~0ULL, &ia) != IOMMU_GRANTED
	    || !group_reaches(a, ia, pa[0]) || !iommu_domain_confined(a))
		return "a page granted to one is not in the domain of every id";
	if (b != a) {
		if (iommu_domain_confined(b)
		    || iommu_grant(b, pa[1], 4096u, 1, 1, ~0ULL, &ib)
		       != IOMMU_GRANTED
		    || !group_reaches(b, ib, pa[1])
		    || !group_reaches(a, ia, pa[0]))
			return "the second does not share the domain of the first";
		if (!iommu_domain_release(a) || iommu_domain_confined(a)
		    || group_reaches(b, ia, pa[0]))
			return "the first let go, and its page is still theirs";
		if (!group_reaches(b, ib, pa[1]))
			return "the first let go, and the page of the second went"
			       " with it";
		/* Last, since it needs all of the above to mean anything. */
		if (iommu_domain_identity(a) || iommu_domain_confined(a))
			return "one was let have physical addresses where another"
			       " is given others";
	}
	if (!iommu_domain_release(b)
	    || iommu_device_reach(a) != IOMMU_REACHES_NOTHING
	    || iommu_device_reach(b) != IOMMU_REACHES_NOTHING)
		return "none has a driver, and they are not closed";
	if (iommu_interrupts_remapped()
	    && (!iommu_remap_msi(slot, a, 0x40, 0, &address, &data)
		|| !iommu_msi_entry_live(slot, a, 0x40)
		|| !iommu_forget_msi(slot, a, 0x40)
		|| iommu_msi_entry_live(slot, a, 0x40)))
		return "one was not given a message, or it was not taken back";
	return 0;
}

const char *iommu_groups_tried(unsigned slot, const uint64_t pa[2],
			       unsigned *tried, unsigned *functions,
			       uint16_t *first)
{
	const char *wrong = 0;

	*tried = 0;
	*functions = 0;
	if (!iommu_can_isolate())
		return 0;

	for (unsigned i = 0, n; i < groups.n && wrong == 0; i += n) {
		uint16_t a = 0, b = 0;
		unsigned many = 0;

		for (n = 0; i + n < groups.n
			    && groups.group[i + n] == groups.group[i]; n++) {
			if (!claimable(groups.id[i + n]))
				continue;
			if (many == 0)
				a = groups.id[i + n];
			b = groups.id[i + n];
			many++;
		}
		if (many == 0)
			continue;
		if ((*tried)++ == 0)
			*first = groups.group[i];
		*functions += many;
		wrong = group_tried(a, b, slot, pa);
		if (wrong != 0)
			*first = groups.group[i];
		(void) iommu_domain_release(a);
		(void) iommu_domain_release(b);
	}
	return wrong;
}

/*
 * #610: an attach whose invalidation fails, asked of each format's install on
 * entries of the boot's own, with an invalidation that fails as many times as
 * it is told: none, the attach is made; once, the entry that was there is back
 * and forgotten; twice, it is back and the attach says it could not be sure.
 * No engine reads these entries.
 *
 * #1179: a device of three ids, whose entries end alike each time -- but for an
 * AMD one's interrupt half, which stays as it was -- with one invalidation asked
 * for all.  And three that are not alike before it, of which none is written.
 */
static int	undo_fails;		/* how many asks to fail, from now */
static unsigned	undo_asks;		/* how many were made */

static int undo_forget(const void *arg)
{
	(void)arg;
	undo_asks++;
	if (undo_fails > 0) {
		undo_fails--;
		return 0;
	}
	return 1;
}

#define	UNDO_IDS	3u
#define	UNDO_IR(i)	(0x2000000000500001ULL + (uint64_t)(i) * 0x400u)

static const uint16_t	 undo_id[UNDO_IDS] = { 0, 2, 3 };
static volatile uint64_t undo_ctx[4 * 2] __attribute__((aligned(16)));
static volatile uint64_t undo_dte[4 * 4] __attribute__((aligned(32)));

static volatile uint64_t *undo_ctx_of(uint16_t id)
{
	return &undo_ctx[id * 2u];
}

/* Entries 0 to 3 of each table, alike; or the last of the device's three not. */
static void undo_reset(const uint64_t ctx[2], const uint64_t dte[4], int odd)
{
	for (unsigned i = 0; i < 4; i++) {
		undo_ctx[i * 2 + 0] = ctx[0];
		undo_ctx[i * 2 + 1] = ctx[1];
		undo_dte[i * 4 + 0] = dte[0];
		undo_dte[i * 4 + 1] = dte[1];
		undo_dte[i * 4 + 2] = UNDO_IR(i);
		undo_dte[i * 4 + 3] = dte[3];
	}
	if (odd) {
		undo_ctx[undo_id[UNDO_IDS - 1] * 2 + 0] ^= 0x1000u;
		undo_dte[undo_id[UNDO_IDS - 1] * 4 + 1] ^= 1u;
	}
}

/* Whether the device's entries are all `ctx', and entry 1, nobody's, `was'. */
static int undo_ctx_is(const uint64_t ctx[2], const uint64_t was[2])
{
	int ok = undo_ctx[2] == was[0] && undo_ctx[3] == was[1];

	for (unsigned i = 0; i < UNDO_IDS; i++)
		ok &= undo_ctx[undo_id[i] * 2 + 0] == ctx[0]
		   && undo_ctx[undo_id[i] * 2 + 1] == ctx[1];
	return ok;
}

static int undo_dte_is(const uint64_t dte[4], const uint64_t was[4])
{
	int ok = undo_dte[4] == was[0] && undo_dte[5] == was[1]
	      && undo_dte[6] == UNDO_IR(1);

	for (unsigned i = 0; i < UNDO_IDS; i++) {
		const volatile uint64_t *e = &undo_dte[undo_id[i] * 4];

		ok &= e[0] == dte[0] && e[1] == dte[1]
		   && e[2] == UNDO_IR(undo_id[i]) && e[3] == dte[3];
	}
	return ok;
}

int iommu_attach_undo_check(unsigned *ran, unsigned *wrong)
{
	static const uint64_t ctx_was[2] = {
		0x0000000000300001ULL, 0x0000000000000101ULL
	};
	static const uint64_t ctx_want[2] = {
		0x0000000000412001ULL, 0x0000000000020302ULL
	};
	static const uint64_t dte_was[4] = {
		0x0000000000000003ULL, 0x0000000000000001ULL, 0, 0
	};
	static const uint64_t dte_want[4] = {
		0x6000000000412603ULL, 0x0000000000000002ULL, 0, 0
	};
	static const struct {
		int	fails;
		int	answer;
		int	back;		/* the entry that was there is back */
		unsigned asks;
	} cases[] = {
		{ 0, IOMMU_ATTACHED, 0, 1 },
		{ 1, IOMMU_ATTACH_UNDONE, 1, 2 },
		{ 2, IOMMU_ATTACH_STUCK, 1, 2 },
	};
	unsigned r = 0, w = 0;

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const uint64_t *ctx_end = cases[i].back ? ctx_was : ctx_want;
		const uint64_t *dte_end = cases[i].back ? dte_was : dte_want;
		int got;

		undo_reset(ctx_was, dte_was, 0);

		/* VT-d's, where the processor can store sixteen bytes at once. */
		if (cpu_has_cmpxchg16b()) {
			undo_fails = cases[i].fails;
			undo_asks = 0;
			got = iommu_vtd_entries_install(undo_ctx_of, undo_id,
							UNDO_IDS, ctx_want,
							undo_forget, 0);
			r++;
			if (got != cases[i].answer || undo_asks != cases[i].asks
			    || !undo_ctx_is(ctx_end, ctx_was))
				w++;
		}

		undo_fails = cases[i].fails;
		undo_asks = 0;
		got = iommu_amd_entries_install(undo_dte, undo_id, UNDO_IDS,
						dte_want, undo_forget, 0);
		r++;
		if (got != cases[i].answer || undo_asks != cases[i].asks
		    || !undo_dte_is(dte_end, dte_was))
			w++;
	}

	/* Not one device's: the last is another's, and the first stays. */
	undo_reset(ctx_was, dte_was, 1);
	undo_fails = 0;
	undo_asks = 0;
	r += 2;
	if (iommu_vtd_entries_install(undo_ctx_of, undo_id, UNDO_IDS, ctx_want,
				      undo_forget, 0) != IOMMU_ATTACH_UNDONE
	    || undo_ctx[0] != ctx_was[0] || undo_asks != 0)
		w++;
	if (iommu_amd_entries_install(undo_dte, undo_id, UNDO_IDS, dte_want,
				      undo_forget, 0) != IOMMU_ATTACH_UNDONE
	    || undo_dte[0] != dte_was[0] || undo_asks != 0)
		w++;

	if (ran)
		*ran = r;
	if (wrong)
		*wrong = w;
	return w == 0;
}

int iommu_fault_decode_check(unsigned *ran, unsigned *wrong,
			     const char **which)
{
	unsigned n = 0, bad = 0;

	if (which)
		*which = 0;

	for (unsigned i = 0;
	     i < sizeof(fault_cases) / sizeof(fault_cases[0]); i++) {
		const struct fault_case *c = &fault_cases[i];
		struct iommu_fault f;
		int got;
		unsigned before = bad;

		/*
		 * ⚠️ Filled with something that is not the answer first, so
		 * that a decoder which leaves a field untouched fails here
		 * rather than agreeing with a zero the caller supplied.
		 */
		f.address = ~0ULL;
		f.source = 0xFFFF;
		f.domain = 0;
		f.reason = 0xFF;
		f.kind = 0xFF;
		f.write = 0xFF;
		f.vendor = 0xFF;
		f.index = 0;

		got = c->amd ? iommu_amd_fault_decode(c->lo, c->hi, &f)
			     : iommu_vtd_fault_decode(c->lo, c->hi, &f);

		n++;

		if (got != c->decodes)
			bad++;
		else if (got
			 && (f.address != c->address || f.source != c->source
			     || f.domain != c->domain || f.reason != c->reason
			     || f.kind != c->kind || f.write != c->write
			     || f.index != c->index
			     || f.vendor != (c->amd ? IOMMU_AMD : IOMMU_INTEL)))
			bad++;

		if (bad != before && which && *which == 0)
			*which = c->what;
	}

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;

	return bad == 0;
}

/*
 * ── The words interrupt remapping is made of, against the figures (#598) ──
 *
 * Written by hand from Rev 5.20 Figure 9-9 and Rev 3.11 Figure 15.  Each case
 * is a word and what it means; where `encodes' is set, the encoder must also
 * produce exactly that word from those fields, or refuse them.
 *
 * 🔴 SEVERAL ARE WORDS NO ENCODER HERE PRODUCES, and they are the ones that
 * keep the decoder honest: a posted entry, an entry that accepts any source,
 * reserved bits set.  A decoder checked only on what its own encoder writes
 * would agree with it about every bit, including a wrong one.
 *
 * ⚠️ And one Intel word appears twice, in xAPIC and in x2APIC mode, with two
 * answers.  Bits 39:32 are reserved in one mode and part of the destination in
 * the other, so the mode is part of the question, not a detail of it.
 */
struct irte_case {
	const char	*what;
	int		 amd;		/* 1 the basic entry, 2 the 128-bit one */
	int		 x2apic;	/* Intel's EIME; AMD's XTEn             */
	uint64_t	 lo;		/* Intel's low word; AMD's entry        */
	uint64_t	 hi;		/* Intel's high word; AMD 128-bit's     */
	int		 decodes;	/* 1 remaps, 0 refuses, -1 not ours     */
	struct iommu_irte e;		/* the fields, when it remaps   */
	int		 encodes;	/* 1 must produce, -1 must refuse, 0 not */
};

static const struct irte_case irte_cases[] = {
	/*
	 * Vector 0x41 to APIC id 1, edge, accepting 00:04.0 and nobody else:
	 * P, V in 23:16, the id in 47:40, SVT 01b in 83:82, SID 0x0020.
	 */
	{ "intel, edge from 00:04.0", 0, 0,
	  0x0000010000410001ULL, 0x0000000000040020ULL,
	  1, { 0x41, 1, 0, 0x0020 }, 1 },

	/*
	 * Level-triggered, to the highest id an xAPIC destination names one
	 * processor by (LAPIC_XAPIC_ID_MAX), accepting the source id an I/O
	 * APIC would be given in a DMAR scope: TM set, the id 0xFE.
	 */
	{ "intel, level from an i/o apic", 0, 0,
	  0x0000FE0000FE0011ULL, 0x000000000004F0F8ULL,
	  1, { 0xFE, 0xFE, 1, 0xF0F8 }, 1 },

	/* x2APIC mode: the destination is all of 63:32. */
	{ "intel, x2apic id 0x12345", 0, 1,
	  0x0001234500410001ULL, 0x0000000000040020ULL,
	  1, { 0x41, 0x12345, 0, 0x0020 }, 1 },

	/* An id that does not fit xAPIC mode is refused, not truncated. */
	{ "intel, id 0x100 in xapic mode", 0, 0,
	  0, 0, 0, { 0x41, 0x100, 0, 0x0020 }, -1 },

	/*
	 * #659: and 0xFF, which fits and is every processor in physical
	 * mode (SDM 13.6.2.1) -- refused in xAPIC mode, a processor like any
	 * other in x2APIC mode.
	 */
	{ "intel, id 0xff in xapic mode, the broadcast", 0, 0,
	  0, 0, 0, { 0x41, 0xFF, 0, 0x0020 }, -1 },
	{ "intel, x2apic id 0xff, a processor", 0, 1,
	  0x000000FF00410001ULL, 0x0000000000040020ULL,
	  1, { 0x41, 0xFF, 0, 0x0020 }, 1 },

	/*
	 * #1179: anything on buses 6 and 7, for what is behind a PCI Express to
	 * PCI bridge: SVT 10b, the first bus in SID's high byte and the last in
	 * its low one (Rev 5.20 §9.9).  And one bus; but never from the last.
	 */
	{ "intel, edge from buses 6 to 7", 0, 0,
	  0x0000010000410001ULL, 0x0000000000080607ULL,
	  1, { 0x41, 1, 0, 0x0607, 1 }, 1 },
	{ "intel, edge from bus 6", 0, 0,
	  0x0000010000410001ULL, 0x0000000000080606ULL,
	  1, { 0x41, 1, 0, 0x0606, 1 }, 1 },
	{ "intel, edge from buses 7 to 6", 0, 0,
	  0, 0, 0, { 0x41, 1, 0, 0x0706, 1 }, -1 },
	{ "intel, the same written (synthetic)", 0, 0,
	  0x0000010000410001ULL, 0x0000000000080706ULL,
	  -1, { 0, 0, 0, 0 }, 0 },

	/* SVT 11b, reserved. */
	{ "intel, a reserved validation (synthetic)", 0, 0,
	  0x0000010000410001ULL, 0x00000000000C0020ULL,
	  -1, { 0, 0, 0, 0 }, 0 },

	/* P clear refuses, whatever else the entry holds. */
	{ "intel, not present", 0, 0,
	  0x0000010000410000ULL, 0x0000000000040020ULL,
	  0, { 0, 0, 0, 0 }, 0 },

	/* IM set: a posted entry (§9.10), which this kernel never writes. */
	{ "intel, posted (synthetic)", 0, 0,
	  0x0000010000418001ULL, 0x0000000000040020ULL,
	  -1, { 0, 0, 0, 0 }, 0 },

	/*
	 * 🔴 SVT 00b: the entry accepts ANY requester.  Legal, and exactly the
	 * entry #598 point 2 is about -- so it must not read as one of ours.
	 */
	{ "intel, no source validation (synthetic)", 0, 0,
	  0x0000010000410001ULL, 0x0000000000000020ULL,
	  -1, { 0, 0, 0, 0 }, 0 },

	/* Bit 84, the first of the high reserved bits. */
	{ "intel, reserved bit set (synthetic)", 0, 0,
	  0x0000010000410001ULL, 0x0000000000140020ULL,
	  -1, { 0, 0, 0, 0 }, 0 },

	/* Bit 32: reserved in xAPIC mode ... */
	{ "intel, destination low byte in xapic mode", 0, 0,
	  0x0000010100410001ULL, 0x0000000000040020ULL,
	  -1, { 0, 0, 0, 0 }, 0 },

	/* ... and part of id 0x101 in x2APIC mode. */
	{ "intel, the same word in x2apic mode", 0, 1,
	  0x0000010100410001ULL, 0x0000000000040020ULL,
	  1, { 0x41, 0x101, 0, 0x0020 }, 1 },

	/* AMD: RemapEn, the id in 15:8, the vector in 23:16. */
	{ "amd, vector 0x41 to id 1", 1, 0,
	  0x00410101ULL, 0, 1, { 0x41, 1, 0, 0 }, 1 },
	{ "amd, vector 0xfe to id 0xfe", 1, 0,
	  0x00FEFE01ULL, 0, 1, { 0xFE, 0xFE, 0, 0 }, 1 },

	/*
	 * Eight bits of destination and no more in the basic format -- and
	 * not 0xFF, the broadcast (#659).
	 */
	{ "amd, id 0x100", 1, 0,
	  0, 0, 0, { 0x41, 0x100, 0, 0 }, -1 },
	{ "amd, id 0xff, the broadcast", 1, 0,
	  0, 0, 0, { 0x41, 0xFF, 0, 0 }, -1 },

	/* RemapEn clear: target aborted, whatever else the entry holds. */
	{ "amd, remapping off", 1, 0,
	  0x00410100ULL, 0, 0, { 0, 0, 0, 0 }, 0 },

	/* GuestMode, the other format's entry (synthetic). */
	{ "amd, guest mode (synthetic)", 1, 0,
	  0x00410181ULL, 0, -1, { 0, 0, 0, 0 }, 0 },

	/* IntType 001b, arbitrated, which this kernel never asks for. */
	{ "amd, arbitrated (synthetic)", 1, 0,
	  0x00410105ULL, 0, -1, { 0, 0, 0, 0 }, 0 },

	/* Bits 31:24 are reserved. */
	{ "amd, reserved bits set (synthetic)", 1, 0,
	  0x01410101ULL, 0, -1, { 0, 0, 0, 0 }, 0 },

	/*
	 * #659: AMD's 128-bit entry (Figure 19), the low word first.  The
	 * destination's low 24 bits in 31:8, its high eight in the high
	 * word's 63:56, the vector in its 7:0; with XTEn clear everything past
	 * the destination's eighth bit must be zero, so the same two words
	 * have two answers here too.
	 */
	{ "amd 128-bit, vector 0x41 to id 1", 2, 0,
	  0x0000000000000101ULL, 0x0000000000000041ULL,
	  1, { 0x41, 1, 0, 0 }, 1 },
	{ "amd 128-bit, vector 0xfe to id 0x12345678, xten", 2, 1,
	  0x0000000034567801ULL, 0x12000000000000FEULL,
	  1, { 0xFE, 0x12345678, 0, 0 }, 1 },
	{ "amd 128-bit, the same words without xten", 2, 0,
	  0x0000000034567801ULL, 0x12000000000000FEULL,
	  -1, { 0, 0, 0, 0 }, 0 },
	{ "amd 128-bit, id 0x100 without xten", 2, 0,
	  0, 0, 0, { 0x41, 0x100, 0, 0 }, -1 },
	{ "amd 128-bit, id 0xff without xten, the broadcast", 2, 0,
	  0, 0, 0, { 0x41, 0xFF, 0, 0 }, -1 },
	{ "amd 128-bit, id 0xff with xten, a processor", 2, 1,
	  0x000000000000FF01ULL, 0x0000000000000041ULL,
	  1, { 0x41, 0xFF, 0, 0 }, 1 },
	{ "amd 128-bit, remapping off", 2, 1,
	  0x0000000000000100ULL, 0x0000000000000041ULL,
	  0, { 0, 0, 0, 0 }, 0 },
	{ "amd 128-bit, guest mode (synthetic)", 2, 1,
	  0x0000000000000181ULL, 0x0000000000000041ULL,
	  -1, { 0, 0, 0, 0 }, 0 },
	{ "amd 128-bit, reserved bit 32 (synthetic)", 2, 1,
	  0x0000000100000101ULL, 0x0000000000000041ULL,
	  -1, { 0, 0, 0, 0 }, 0 },
	{ "amd 128-bit, reserved bit 72 (synthetic)", 2, 1,
	  0x0000000000000101ULL, 0x0000000000000141ULL,
	  -1, { 0, 0, 0, 0 }, 0 },

	/*
	 * Destination[31:24] alone, in the high word's 63:56: refused without
	 * XTEn, where "Destination[31:8] are reserved and MSZ", and id
	 * 0x01000001 with it.  The low word's 31:16 are clear, so only the
	 * high word's check can decide the first.
	 */
	{ "amd 128-bit, destination 31:24 without xten (synthetic)", 2, 0,
	  0x0000000000000101ULL, 0x0100000000000041ULL,
	  -1, { 0, 0, 0, 0 }, 0 },
	{ "amd 128-bit, destination 31:24 with xten", 2, 1,
	  0x0000000000000101ULL, 0x0100000000000041ULL,
	  1, { 0x41, 0x01000001, 0, 0 }, 1 },

	/*
	 * And the low word's other fields, each alone, none of which this
	 * kernel writes: SupIOPF, IntType 001b, RqEoi, DM logical.
	 */
	{ "amd 128-bit, supiopf (synthetic)", 2, 1,
	  0x0000000000000103ULL, 0x0000000000000041ULL,
	  -1, { 0, 0, 0, 0 }, 0 },
	{ "amd 128-bit, arbitrated (synthetic)", 2, 1,
	  0x0000000000000105ULL, 0x0000000000000041ULL,
	  -1, { 0, 0, 0, 0 }, 0 },
	{ "amd 128-bit, rqeoi (synthetic)", 2, 1,
	  0x0000000000000121ULL, 0x0000000000000041ULL,
	  -1, { 0, 0, 0, 0 }, 0 },
	{ "amd 128-bit, logical (synthetic)", 2, 1,
	  0x0000000000000141ULL, 0x0000000000000041ULL,
	  -1, { 0, 0, 0, 0 }, 0 },
};

/*
 * And the messages a source writes to reach its entry, Intel's only -- see
 * <cpu/iommu_backend.h> for why AMD's do not change.  From Rev 5.20 Figures
 * 5-2 to 5-4 by hand.
 *
 * 🔴 Two indices need the sixteenth bit, which lives apart from the other
 * fifteen: bit 2 of an address, bit 11 of a redirection entry.
 */
struct msg_case {
	const char	*what;
	int		 rte;		/* an I/O APIC entry, not an MSI      */
	uint32_t	 index;
	uint8_t		 vector;	/* the RTE's; must be its entry's     */
	int		 level;
	int		 active_low;
	int		 masked;
	uint32_t	 a;		/* MSI address, or RTE bits 31:0      */
	uint32_t	 b;		/* MSI data, or RTE bits 63:32        */
	int		 decodes;	/* 1 remappable, 0 compatibility, -1 refused */
	int		 encodes;	/* 1 must produce, -1 must refuse, 0 not */
};

static const struct msg_case msg_cases[] = {
	/* 0xFEE, index 5 in 19:5, format and SHV, data zero. */
	{ "intel msi, entry 5", 0, 5, 0, 0, 0, 0,
	  0xFEE000B8u, 0, 1, 1 },
	/* Index 0x8001: bit 15 is address bit 2. */
	{ "intel msi, entry 0x8001", 0, 0x8001, 0, 0, 0, 0,
	  0xFEE0003Cu, 0, 1, 1 },
	/* The top of the fifteen-bit field: 19:5 all set. */
	{ "intel msi, entry 0x7fff", 0, 0x7FFF, 0, 0, 0, 0,
	  0xFEEFFFF8u, 0, 1, 1 },
	/* A handle has sixteen bits and no more. */
	{ "intel msi, entry 0x10000", 0, 0x10000, 0, 0, 0, 0,
	  0, 0, 0, -1 },
	/* Today's message to APIC id 1: compatibility format, bit 4 clear. */
	{ "intel msi, compatibility format", 0, 0, 0, 0, 0, 0,
	  0xFEE01000u, 0x41, 0, 0 },
	/* SHV set and a subhandle of 3: the engine selects 5 + 3 (§5.1.3). */
	{ "intel msi, a subhandle added (synthetic)", 0, 8, 0, 0, 0, 0,
	  0xFEE000B8u, 3, 1, 0 },
	/* With SHV set, data bits 31:16 are reserved (Table 14). */
	{ "intel msi, reserved data bits (synthetic)", 0, 0, 0, 0, 0, 0,
	  0xFEE000B8u, 0x10000, -1, 0 },
	/* Not in the interrupt range at all. */
	{ "intel msi, not an interrupt address (synthetic)", 0, 0, 0, 0, 0, 0,
	  0xFED00018u, 0, -1, 0 },
	/* SHV clear: the data is ignored and the handle is the index. */
	{ "intel msi, no subhandle (synthetic)", 0, 5, 0, 0, 0, 0,
	  0xFEE000B0u, 0x1234, 1, 0 },

	/* Index 5 in 63:49, the format bit 48, vector 0x41, edge, high. */
	{ "intel rte, entry 5", 1, 5, 0x41, 0, 0, 0,
	  0x00000041u, 0x000B0000u, 1, 1 },
	/*
	 * Index 0x8002: bit 15 is RTE bit 11.  Level, active low, masked,
	 * which are the RTE's own and untouched by remapping.
	 */
	{ "intel rte, entry 0x8002, level", 1, 0x8002, 0x42, 1, 1, 1,
	  0x0001A842u, 0x00050000u, 1, 1 },
	/* Today's entry to APIC id 1: compatibility format, bit 48 clear. */
	{ "intel rte, compatibility format", 1, 0, 0, 0, 0, 0,
	  0x00000041u, 0x01000000u, 0, 0 },
	/* Lowest priority would set SHV and shift the index. */
	{ "intel rte, lowest priority (synthetic)", 1, 0, 0, 0, 0, 0,
	  0x00000141u, 0x000B0000u, -1, 0 },
};

static unsigned msg_check(unsigned *ran)
{
	unsigned bad = 0;

	for (unsigned i = 0; i < sizeof(msg_cases) / sizeof(msg_cases[0]);
	     i++) {
		const struct msg_case *c = &msg_cases[i];
		uint32_t a = 0xA5A5A5A5u, b = 0xA5A5A5A5u;
		uint32_t index = 0xA5A5A5A5u;
		int got;

		(*ran)++;

		if (c->encodes != 0) {
			got = c->rte
			    ? iommu_vtd_ioapic_rte(c->index, c->vector,
						   c->level, c->active_low,
						   c->masked, &a, &b)
			    : iommu_vtd_msi(c->index, &a, &b);

			if (c->encodes < 0) {
				if (got != 0)
					bad++;
				continue;
			}
			if (got != 1 || a != c->a || b != c->b) {
				bad++;
				continue;
			}
		}

		got = c->rte ? iommu_vtd_ioapic_rte_decode(c->a, c->b, &index)
			     : iommu_vtd_msi_decode(c->a, c->b, &index);

		if (got != c->decodes || (got == 1 && index != c->index))
			bad++;
	}

	return bad;
}

/*
 * And AMD's device table entry, its interrupt half, from Rev 3.11 Table 7 by
 * hand.  The encoder writes one word of four into an entry the page-table
 * encoders already made, so the check also requires the other three to come
 * back exactly as they went in.
 */
struct dte_case {
	const char	*what;
	uint64_t	 table;		/* what the encoder is given / decoder finds */
	unsigned	 log2;
	uint64_t	 word;		/* the third word of the entry          */
	int		 decodes;	/* 1 remapped, 0 unmapped, -1 not ours  */
	int		 encodes;	/* 1 must produce, -1 must refuse, 0 not */
};

static const struct dte_case dte_cases[] = {
	/*
	 * 256 entries at 0x12345680: IV, IntTabLen 1000b in 4:1, the root in
	 * 51:6, IntCtl 10b in 61:60, every pass bit and IG clear.
	 */
	{ "amd dte, 256 entries remapped", 0x12345680ULL, 8,
	  0x2000000012345691ULL, 1, 1 },
	/* Aligned to 64 and not to 128: refused, not rounded. */
	{ "amd dte, table not 128-byte aligned", 0x12345640ULL, 8,
	  0, 0, -1 },
	/* 2^12 entries does not exist; 1011b, 2048, is the largest. */
	{ "amd dte, 4096 entries", 0x12345680ULL, 12, 0, 0, -1 },
	/* IV clear: everything passes unmapped, today's word. */
	{ "amd dte, iv clear", 0, 0, 0, 0, 0 },
	/* IV set and IntCtl 01b: forwarded unmapped all the same. */
	{ "amd dte, forwarded unmapped", 0, 0,
	  0x1000000000000001ULL, 0, 0 },
	/* IntCtl 11b is reported as an event (synthetic). */
	{ "amd dte, intctl reserved (synthetic)", 0, 0,
	  0x3000000012345691ULL, -1, 0 },
	/* IntTabLen 1100b, the reserved 11xxb (synthetic). */
	{ "amd dte, table length reserved (synthetic)", 0, 0,
	  0x2000000012345699ULL, -1, 0 },
	/* NMIPass: a device allowed to send NMIs (synthetic). */
	/*
	 * NMIPass set, as an IVRS setting with bit 2 asks (#684): remapped
	 * through its table all the same -- the pass bits say nothing of it.
	 * This was -1, "not ours", while the prepare wrote every pass bit clear.
	 */
	{ "amd dte, nmi passed as an ivrs setting asks", 0x12345680ULL, 8,
	  0x2400000012345691ULL, 1, 0 },
	/*
	 * Bit 6 of the root set: a word the field can hold, for a table
	 * that would start on a 64-byte boundary (synthetic).  The encoder
	 * refusing the address above is half of the rule; this is the other.
	 */
	{ "amd dte, root aligned to 64 only (synthetic)", 0, 0,
	  0x20000000123456D1ULL, -1, 0 },
};

static unsigned dte_check(unsigned *ran)
{
	unsigned bad = 0;

	for (unsigned i = 0; i < sizeof(dte_cases) / sizeof(dte_cases[0]);
	     i++) {
		const struct dte_case *c = &dte_cases[i];
		uint64_t dte[4];
		uint64_t table = 0xA5A5A5A5A5A5A5A5ULL;
		unsigned log2 = 99;
		int got;

		(*ran)++;

		if (c->encodes != 0) {
			/* The page-table half, which must come back untouched. */
			iommu_amd_dte_passthrough(IOMMU_DOMAIN_PASSTHROUGH, dte);
			dte[2] = 0xA5A5A5A5A5A5A5A5ULL;
			dte[3] = 0x5A5A5A5A5A5A5A5AULL;

			got = iommu_amd_dte_interrupts(c->table, c->log2, dte);

			if (c->encodes < 0) {
				if (got != 0
				    || dte[2] != 0xA5A5A5A5A5A5A5A5ULL)
					bad++;
				continue;
			}
			{
				uint64_t pt[4];

				iommu_amd_dte_passthrough(
					IOMMU_DOMAIN_PASSTHROUGH, pt);
				if (got != 1 || dte[2] != c->word
				    || dte[0] != pt[0] || dte[1] != pt[1]
				    || dte[3] != 0x5A5A5A5A5A5A5A5AULL) {
					bad++;
					continue;
				}
			}
		} else {
			dte[0] = dte[1] = dte[3] = 0;
			dte[2] = c->word;
		}

		got = iommu_amd_dte_interrupts_decode(dte, &table, &log2);
		if (got != c->decodes
		    || (got == 1 && (table != c->table || log2 != c->log2)))
			bad++;
	}

	return bad;
}

/*
 * And the invalidation queue's descriptors, Intel's, from Rev 5.20 Figures
 * 6-1, 6-3, 6-8 and 6-9 by hand.  Words only: nothing reads them but the
 * engine, so the encoders are checked as entries_agree() checks the context
 * and device table entries.
 */
enum { QI_CONTEXT, QI_IOTLB, QI_IEC_ALL, QI_IEC, QI_WAIT };

struct qi_case {
	const char	*what;
	int		 kind;
	uint64_t	 arg;		/* the index, the status address, or
					   the IOTLB's drains (#682)         */
	uint32_t	 arg2;		/* the mask, or the status data      */
	int		 encodes;	/* 1 must produce lo/hi, -1 must refuse */
	uint64_t	 lo;
	uint64_t	 hi;
};

static const struct qi_case qi_cases[] = {
	{ "intel qi, context cache, global", QI_CONTEXT, 0, 0, 1,
	  0x0000000000000011ULL, 0 },
	{ "intel qi, iotlb, global", QI_IOTLB, 0, 0, 1,
	  0x0000000000000012ULL, 0 },
	/* #682: DR in bit 7, DW in bit 6. */
	{ "intel qi, iotlb, global, reads and writes drained", QI_IOTLB,
	  IOMMU_VTD_DRAIN_READS | IOMMU_VTD_DRAIN_WRITES, 0, 1,
	  0x00000000000000D2ULL, 0 },
	{ "intel qi, interrupt cache, global", QI_IEC_ALL, 0, 0, 1,
	  0x0000000000000004ULL, 0 },
	/* Entry 5 alone: G set, IM 0, IIDX 5 in 47:32. */
	{ "intel qi, interrupt cache, entry 5", QI_IEC, 5, 0, 1,
	  0x0000000500000014ULL, 0 },
	/* Eight entries from 0x40: IM 3 in 31:27. */
	{ "intel qi, interrupt cache, 8 from 0x40", QI_IEC, 0x40, 3, 1,
	  0x0000004018000014ULL, 0 },
	/* 0x41 with a mask of eight: the block would start at 0x40. */
	{ "intel qi, interrupt cache, unaligned", QI_IEC, 0x41, 3, -1, 0, 0 },
	{ "intel qi, interrupt cache, past 16 bits", QI_IEC, 0x10000, 0, -1,
	  0, 0 },
	/* SW, data 1 in 63:32, the address in the high word. */
	{ "intel qi, wait, status write", QI_WAIT, 0x1000, 1, 1,
	  0x0000000100000025ULL, 0x1000ULL },
	{ "intel qi, wait, every data bit", QI_WAIT, 0x7FFFFFFCULL,
	  0xFFFFFFFFu, 1, 0xFFFFFFFF00000025ULL, 0x7FFFFFFCULL },
	/* Bits 1:0 of the address are not part of the field. */
	{ "intel qi, wait, unaligned", QI_WAIT, 0x1002, 1, -1, 0, 0 },
};

static unsigned qi_check(unsigned *ran)
{
	unsigned bad = 0;

	for (unsigned i = 0; i < sizeof(qi_cases) / sizeof(qi_cases[0]); i++) {
		const struct qi_case *c = &qi_cases[i];
		uint64_t w[2] = { ~0ULL, ~0ULL };
		int got = 1;

		(*ran)++;

		switch (c->kind) {
		case QI_CONTEXT:
			iommu_vtd_qi_context_global(w);
			break;
		case QI_IOTLB:
			iommu_vtd_qi_iotlb_global((unsigned)c->arg, w);
			break;
		case QI_IEC_ALL:
			iommu_vtd_qi_iec_global(w);
			break;
		case QI_IEC:
			got = iommu_vtd_qi_iec((uint32_t)c->arg, c->arg2, w);
			break;
		default:
			got = iommu_vtd_qi_wait(c->arg, c->arg2, w);
			break;
		}

		if (c->encodes < 0) {
			if (got != 0)
				bad++;
		} else if (got != 1 || w[0] != c->lo || w[1] != c->hi) {
			bad++;
		}
	}

	return bad;
}

/*
 * And the word IRTA_REG is given, from Rev 5.20 Figure 11-30 by hand.
 *
 * 🔴 S is one less than the logarithm, and the three cases that encode are the
 * three places where taking it for the logarithm shows: 256 entries say 7 and
 * not 8, two say 0 and not 1, and 65536 say 15 -- a 16 would not even fit.
 */
struct irta_case {
	const char	*what;
	uint64_t	 table;
	unsigned	 entries;
	int		 x2apic;
	int		 encodes;	/* 1 must produce `word', -1 must refuse */
	uint64_t	 word;
};

static const struct irta_case irta_cases[] = {
	/* One frame of sixteen-byte entries: S 7. */
	{ "intel irta, 256 entries", 0x12345000ULL, 256, 0, 1,
	  0x0000000012345007ULL },
	/* The fewest a table can have: S 0. */
	{ "intel irta, 2 entries", 0x1000ULL, 2, 0, 1, 0x1000ULL },
	/* The most, in x2APIC mode: S 15 and EIME in bit 11. */
	{ "intel irta, 65536 entries, x2apic", 0x123456789000ULL, 65536, 1, 1,
	  0x000012345678980FULL },
	{ "intel irta, 300 entries", 0x12345000ULL, 300, 0, -1, 0 },
	{ "intel irta, 1 entry", 0x12345000ULL, 1, 0, -1, 0 },
	{ "intel irta, 131072 entries", 0x12345000ULL, 131072, 0, -1, 0 },
	/* Bits 11:0 are not the address's: refused, not rounded. */
	{ "intel irta, on a 2K boundary", 0x12345800ULL, 256, 0, -1, 0 },
};

/*
 * And which entry is whose: the two ends of each range and the first past it.
 * A map whose ranges touched would give a pin's entry to an MSI slot -- an
 * interrupt delivered where the other source's vector says.
 */
struct irt_index_case {
	const char	*what;
	enum iommu_vtd_irt_source kind;
	unsigned	 n;
	int		 maps;		/* 1 to `index', 0 refused */
	uint32_t	 index;
};

static const struct irt_index_case irt_index_cases[] = {
	{ "intel irt, pin 0", IOMMU_VTD_IRT_PIN, 0, 1, 0 },
	{ "intel irt, pin 23", IOMMU_VTD_IRT_PIN, 23, 1, 23 },
	{ "intel irt, pin 127", IOMMU_VTD_IRT_PIN, 127, 1, 127 },
	{ "intel irt, pin 128", IOMMU_VTD_IRT_PIN, 128, 0, 0 },
	{ "intel irt, msi slot 0", IOMMU_VTD_IRT_MSI, 0, 1, 128 },
	{ "intel irt, msi slot 15", IOMMU_VTD_IRT_MSI, 15, 1, 143 },
	{ "intel irt, msi slot 111", IOMMU_VTD_IRT_MSI, 111, 1, 239 },
	{ "intel irt, msi slot 112", IOMMU_VTD_IRT_MSI, 112, 0, 0 },
	/* #598: the HPET's comparators, past the MSI slots. */
	{ "intel irt, hpet comparator 0", IOMMU_VTD_IRT_HPET, 0, 1, 240 },
	{ "intel irt, hpet comparator 15", IOMMU_VTD_IRT_HPET, 15, 1, 255 },
	{ "intel irt, hpet comparator 16", IOMMU_VTD_IRT_HPET, 16, 0, 0 },
};

static unsigned irt_index_check(unsigned *ran)
{
	unsigned bad = 0;

	for (unsigned i = 0;
	     i < sizeof(irt_index_cases) / sizeof(irt_index_cases[0]); i++) {
		const struct irt_index_case *c = &irt_index_cases[i];
		uint32_t index = 0xA5A5A5A5u;
		int got;

		(*ran)++;

		got = iommu_vtd_irt_index(c->kind, c->n, &index);
		if (got != c->maps || (got == 1 && index != c->index))
			bad++;
	}

	return bad;
}

static unsigned irta_check(unsigned *ran)
{
	unsigned bad = 0;

	for (unsigned i = 0; i < sizeof(irta_cases) / sizeof(irta_cases[0]);
	     i++) {
		const struct irta_case *c = &irta_cases[i];
		uint64_t w = ~0ULL;
		int got;

		(*ran)++;

		got = iommu_vtd_irta(c->table, c->entries, c->x2apic, &w);

		if (c->encodes < 0) {
			if (got != 0)
				bad++;
		} else if (got != 1 || w != c->word) {
			bad++;
		}
	}

	return bad;
}

/*
 * #598: the HPET's entry and FSB message as iommu_vtd_remap_hpet() composes
 * them, for an invented source, read back with the decoders the cases above
 * trust.  QEMU's tables name no HPET, so no boot under it writes this entry,
 * and a slip in the composition -- a field in another's place, a handle that
 * is not the comparator's entry -- would reach only the bare metal.  AMD's
 * HPET entry is iommu_amd_remap_entry()'s, the same as every MSI-X slot's,
 * and its message is the old format's base with the vector as the data, the
 * entry naming the processor (fsb_compose(), #659): both are what every
 * MSI-X slot's runs under QEMU.  The HPET's own entry is not: it is written
 * only where the IVRS names an HPET, and QEMU's names only the I/O APIC
 * (hw/i386/acpi-build.c in 11.1.1).  Pavillion's names one, and #598's box 8
 * ran it there (10/10/2026) in the 32-bit format; in the 128-bit one no HPET
 * entry has been written anywhere yet.
 *
 * #659: and in x2APIC mode, EIME set, where an id past eight bits fits the
 * destination and the same id with EIME clear is refused, not cut; and 0xFF,
 * refused with EIME clear, where it is every processor (LAPIC_XAPIC_ID_MAX).
 */
static unsigned hpet_check(unsigned *ran)
{
	static const struct {
		unsigned	comparator;
		uint8_t		vector;
		uint32_t	apic_id;
		int		x2apic;
		int		maps;
	} cases[] = {
		{  0, 0xF0, 0x000, 0, 1 },
		{ 15, 0x31, 0x0FE, 0, 1 },
		{ 16, 0xF0, 0x000, 0, 0 },  /* one past the comparators' entries */
		{  1, 0x41, 0x100, 1, 1 },  /* #659: past eight bits, EIME set */
		{  2, 0x41, 0x100, 0, 0 },  /* ... and with EIME clear */
		{  3, 0x41, 0x0FF, 0, 0 },  /* #659: the broadcast, EIME clear */
		{  4, 0x41, 0x0FF, 1, 1 },  /* ... a processor, EIME set */
	};
	const uint16_t source = 0xF0F9;		/* f0:1f.1, nobody's */
	unsigned bad = 0;

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint32_t index = 0xA5A5A5A5u, address = 0xA5A5A5A5u;
		uint32_t data = 0xA5A5A5A5u, back = 0xA5A5A5A5u;
		uint64_t w[2] = { ~0ULL, ~0ULL };
		struct iommu_irte d = { 0x5A, 0xA5A5A5A5u, -1, 0xA5A5 };
		int got;

		(*ran)++;

		got = iommu_vtd_hpet_words(cases[i].comparator, source,
					   cases[i].vector, cases[i].apic_id,
					   cases[i].x2apic, &index, w, &address,
					   &data);
		if (got != cases[i].maps) {
			bad++;
			continue;
		}
		if (got == 0)
			continue;

		/* The decoder takes only SVT 01b with SQ 00b: one source. */
		if (index != 240u + cases[i].comparator
		    || iommu_vtd_irte_decode(w, cases[i].x2apic, &d) != 1
		    || d.vector != cases[i].vector
		    || d.destination != cases[i].apic_id
		    || d.level != 0 || d.source != source || d.buses != 0
		    || iommu_vtd_msi_decode(address, data, &back) != 1
		    || back != index)
			bad++;
	}

	return bad;
}

/*
 * #1179: whose messages the entry of a function takes, on the literal tree: a
 * function's own; those of a conventional bridge that it is behind; and those of
 * two buses for what is behind a PCI Express to PCI bridge, or behind a
 * conventional one that is.
 */
static unsigned source_check(unsigned *ran)
{
	static const struct {
		uint16_t	bdf, source;
		int		buses;
	} cases[] = {
		{ 0x0400, 0x0400, 0 },		/* 04:00.0, behind ports */
		{ 0x0843, 0x00F0, 0 },		/* 08:08.3, behind 00:1e.0 */
		{ 0x0610, 0x0607, 1 },		/* 06:02.0, behind 05:00.0 */
		{ 0x0708, 0x0607, 1 },		/* 07:01.0, and 06:01.0 */
	};
	static struct pci_above above[PCI_TREE_BUSES];
	unsigned bad = 0;

	(void) pci_tree_literal(above);
	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int buses = -1;

		(*ran)++;
		if (message_source(above, cases[i].bdf, &buses)
		    != cases[i].source || buses != cases[i].buses)
			bad++;
	}
	return bad;
}

int iommu_interrupt_check(unsigned *ran, unsigned *wrong)
{
	unsigned n = 0, bad = 0;

	for (unsigned i = 0;
	     i < sizeof(irte_cases) / sizeof(irte_cases[0]); i++) {
		const struct irte_case *c = &irte_cases[i];
		uint64_t in[2] = { c->lo, c->hi };
		struct iommu_irte d;
		int got;

		n++;

		if (c->encodes != 0) {
			uint64_t w[2] = { ~0ULL, ~0ULL };
			uint32_t a = 0xFFFFFFFFu;

			got = c->amd == 2 ? iommu_amd_irte_ga(&c->e, c->x2apic, w)
			    : c->amd ? iommu_amd_irte(&c->e, &a)
			    : iommu_vtd_irte(&c->e, c->x2apic, w);

			if (c->encodes < 0) {
				if (got != 0)
					bad++;
				continue;
			}

			if (got != 1
			    || (c->amd == 1 ? a != (uint32_t)c->lo
					    : w[0] != c->lo || w[1] != c->hi)) {
				bad++;
				continue;
			}
		}

		/*
		 * ⚠️ Filled with something that is not the answer first, so a
		 * decoder that leaves a field alone fails here instead of
		 * agreeing with whatever was on the stack.
		 */
		d.vector = 0x5A;
		d.destination = 0xA5A5A5A5u;
		d.level = -1;
		d.source = 0xA5A5;
		d.buses = -1;

		got = c->amd == 2 ? iommu_amd_irte_ga_decode(in, c->x2apic, &d)
		    : c->amd ? iommu_amd_irte_decode((uint32_t)c->lo, &d)
		    : iommu_vtd_irte_decode(in, c->x2apic, &d);

		if (got != c->decodes)
			bad++;
		else if (got == 1
			 && (d.vector != c->e.vector
			     || d.destination != c->e.destination
			     || d.level != c->e.level
			     || d.source != c->e.source
			     || d.buses != c->e.buses))
			bad++;
	}

	bad += source_check(&n);
	bad += msg_check(&n);
	bad += dte_check(&n);
	bad += qi_check(&n);
	bad += irta_check(&n);
	bad += irt_index_check(&n);
	bad += hpet_check(&n);

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;

	return bad == 0;
}

/*
 * ── #598: Intel's invalidation queue, on a fabricated engine ─────────
 *
 * At every boot and on every board: the slots are a static page, the head and
 * tail registers two words, the fault status one, the cell one.  The check
 * plays the engine by moving the head and writing the cell by hand, so what it
 * asks is the arithmetic -- where descriptors land, when the ring counts as
 * full, what the wait carries, what answers it.  Whether a real engine agrees
 * is entry 16's question.
 */
#define	FAKE_IQ_IQE		(1u << 4)	/* FSTS */
#define	FAKE_IQ_ICE		(1u << 5)
#define	FAKE_IQ_ITE		(1u << 6)
#define	FAKE_IQ_STATUS_PA	0x12340ULL	/* never written: the engine is fake */
#define	FAKE_IQ_UNWRITTEN	0xDEADULL	/* no descriptor is this word */

static uint64_t		fake_iq_ring[2 * IOMMU_VTD_QUEUE_SLOTS];

struct fake_iq {
	uint64_t		iqh, iqt;
	uint32_t		fsts, status;
	struct iommu_vtd_queue	q;
};

static void fake_iq_reset(struct fake_iq *f, unsigned head, unsigned tail)
{
	f->iqh = (uint64_t)head << 4;
	f->iqt = (uint64_t)tail << 4;
	f->fsts = 0;
	f->status = 0;
	f->q.iqh = &f->iqh;
	f->q.iqt = &f->iqt;
	f->q.fsts = &f->fsts;
	f->q.ring = fake_iq_ring;
	f->q.status = &f->status;
	f->q.status_pa = FAKE_IQ_STATUS_PA;
	f->q.tail = tail;
	f->q.seq = 0;

	for (unsigned i = 0; i < 2 * IOMMU_VTD_QUEUE_SLOTS; i++)
		fake_iq_ring[i] = FAKE_IQ_UNWRITTEN;
}

static int fake_iq_holds(unsigned slot, const uint64_t d[2])
{
	return fake_iq_ring[2 * slot] == d[0]
	       && fake_iq_ring[2 * slot + 1] == d[1];
}

int iommu_queue_check(unsigned *ran, unsigned *wrong)
{
	struct fake_iq f;
	uint64_t a[2], b[2], w[2];
	unsigned n = 0, bad = 0;
	uint32_t seq;

	iommu_vtd_qi_context_global(a);
	iommu_vtd_qi_iotlb_global(0, b);
	(void) iommu_vtd_qi_wait(FAKE_IQ_STATUS_PA, 1, w);

	const uint64_t two[2][2] = { { a[0], a[1] }, { b[0], b[1] } };

	/* An empty ring at zero: two descriptors, the wait, then the tail. */
	fake_iq_reset(&f, 0, 0);
	seq = iommu_vtd_queue_place(&f.q, two, 2);
	n++;
	if (seq != 1 || !fake_iq_holds(0, a) || !fake_iq_holds(1, b)
	    || !fake_iq_holds(2, w) || f.q.tail != 3)
		bad++;

	/* Ringing puts the tail where the engine reads it, bits 18:4. */
	iommu_vtd_queue_ring(&f.q);
	n++;
	if (f.iqt != (3ULL << 4))
		bad++;

	/* Round the end: the last two slots, and the wait in slot zero. */
	fake_iq_reset(&f, 254, 254);
	seq = iommu_vtd_queue_place(&f.q, two, 2);
	n++;
	if (seq != 1 || !fake_iq_holds(254, a) || !fake_iq_holds(255, b)
	    || !fake_iq_holds(0, w) || f.q.tail != 1)
		bad++;

	/*
	 * One free slot, and a descriptor needs two with its wait: refused,
	 * with nothing written and nothing counted.
	 */
	fake_iq_reset(&f, 5, 3);
	seq = iommu_vtd_queue_place(&f.q, two, 1);
	n++;
	if (seq != 0 || f.q.tail != 3 || f.q.seq != 0
	    || fake_iq_ring[2 * 3] != FAKE_IQ_UNWRITTEN)
		bad++;

	/* ... while a wait alone fits in that slot. */
	seq = iommu_vtd_queue_place(&f.q, 0, 0);
	n++;
	if (seq != 1 || !fake_iq_holds(3, w) || f.q.tail != 4)
		bad++;

	/* A head outside the ring is not a place to count room from. */
	fake_iq_reset(&f, 0, 0);
	f.iqh = 300ULL << 4;
	n++;
	if (iommu_vtd_queue_place(&f.q, 0, 0) != 0 || f.q.tail != 0)
		bad++;

	/* The wait's number goes round without passing through zero. */
	fake_iq_reset(&f, 0, 0);
	f.q.seq = 0xFFFFFFFFu;
	n++;
	if (iommu_vtd_queue_place(&f.q, 0, 0) != 1)
		bad++;

	/* What answers a wait is its own number in the cell... */
	fake_iq_reset(&f, 0, 0);
	f.status = 7;
	n++;
	if (iommu_vtd_queue_wait(&f.q, 7, 4) != 1)
		bad++;

	/* ... and not the number the wait before it left there. */
	f.status = 6;
	n++;
	if (iommu_vtd_queue_wait(&f.q, 7, 4) != 0)
		bad++;

	/* A refused descriptor and a lost answer each stop the queue... */
	f.fsts = FAKE_IQ_IQE;
	n++;
	if (iommu_vtd_queue_wait(&f.q, 7, 4) != -1)
		bad++;
	f.fsts = FAKE_IQ_ITE;
	n++;
	if (iommu_vtd_queue_wait(&f.q, 7, 4) != -1)
		bad++;

	/* ... and a bad device-TLB answer does not (§6.5.2.11). */
	f.fsts = FAKE_IQ_ICE;
	n++;
	if (iommu_vtd_queue_wait(&f.q, 7, 4) != 0)
		bad++;

	/*
	 * #682: what an IOTLB invalidation asks of a fabricated engine's VER and
	 * CAP, queued and through IOTLB_REG -- DR in the descriptor's bit 7 and
	 * the register's 49, DW in 6 and 48 (Rev 5.20 §6.5.2.3, IOTLB_REG).
	 *	D1: omen's engine 1, version 1.0 with CAP.DRD and CAP.DWD: both.
	 *	D2: version 1.0 with CAP.DRD alone: reads alone.
	 *	D3: version 1.0 with neither: nothing it could do.
	 *	D4: version 2.0, both reported for older software: nothing, as it
	 *	    drains without being asked.
	 */
	{
		static const struct {
			uint32_t	version;
			uint64_t	cap, lo, reg;
		} d[] = {
			{ 0x10, 0x00d2008c40660462ULL, 0x00000000000000D2ULL,
			  0x9003000000000000ULL },
			{ 0x10, 1ULL << 55, 0x0000000000000092ULL,
			  0x9002000000000000ULL },
			{ 0x10, 0, 0x0000000000000012ULL,
			  0x9000000000000000ULL },
			{ 0x20, (1ULL << 55) | (1ULL << 54),
			  0x0000000000000012ULL, 0x9000000000000000ULL },
		};

		for (unsigned i = 0; i < sizeof(d) / sizeof(d[0]); i++) {
			unsigned drains = iommu_vtd_drains(d[i].version,
							   d[i].cap);
			uint64_t x[2] = { ~0ULL, ~0ULL };

			iommu_vtd_qi_iotlb_global(drains, x);
			n++;
			if (x[0] != d[i].lo || x[1] != 0
			    || iommu_vtd_iotlb_global_register(drains)
			       != d[i].reg)
				bad++;
		}
	}

	if (ran)
		*ran = n;
	if (wrong)
		*wrong = bad;

	return bad == 0;
}
