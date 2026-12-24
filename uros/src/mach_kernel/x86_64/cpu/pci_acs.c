/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	pci_acs.c — Access Control Services: turned on, and what they do not
 *	keep apart (#1181).  See <cpu/pci_acs.h>.
 */

#include <stdint.h>

#include <cpu/pci_acs.h>
#include <cpu/pci_cfg.h>
#include <cpu/pci_tree.h>
#include <device/pci.h>

/*
 * The four that are turned on.  A request for something beside the sender goes
 * up (R), and a completion with it, for the order the two keep (C); what was
 * turned up further down is passed on (U); and a port refuses an id that is
 * not from below it (V), which an engine would look up in another's domain.
 */
#define	ACS_APART	(PCI_ACS_SOURCE | PCI_ACS_REDIRECT | \
			 PCI_ACS_COMPLETION | PCI_ACS_FORWARD)

/*
 * 🔴 AND THE TWO TURNED OFF.  With an egress vector in use a request for a peer
 * whose bit is clear goes straight across, redirect or no redirect (the ECN,
 * Table 7-xx), and with the last one, any that says its address is translated
 * already does: that is two bits of the request, and the device writes them.
 *
 * Translation blocking is left as it is.  It has the port refuse such a
 * request, which an engine refuses as well, and an engine says so.
 */
#define	ACS_ACROSS	(PCI_ACS_EGRESS | PCI_ACS_DIRECT)

/* A capability is two dwords at least, and their space 3840 bytes. */
#define	ACS_CAP_HOPS	480u

/*
 * 🔴 SOME OF INTEL'S ROOT PORTS HAVE THE CONTROL REGISTER A DWORD FURTHER ON,
 * where others keep the egress vector, and what is written where the ECN puts
 * it stays zero: "ACS aware software must account for and access ACSCTLR at
 * Offset 0x148 as documented in the Datasheet" (332692-015, erratum 23, the 100
 * and C230 series; 335194-006, erratum 22, the 200, X299 and Z370).  No one
 * document has all of those it is so of, and the port is asked instead: the
 * register is the one that takes what is written to it.
 */
#define	ACS_LATE_CONTROL	0x08	/* from the capability */

#define	ACS_BUS(bdf)	((uint8_t)((bdf) >> 8))
#define	ACS_DEV(bdf)	((uint8_t)(((bdf) >> 3) & 0x1F))
#define	ACS_FUNC(bdf)	((uint8_t)((bdf) & 7))

static uint32_t
rd(pci_tree_read_fn read, void *arg, uint16_t bdf, uint16_t reg)
{
	return read(ACS_BUS(bdf), ACS_DEV(bdf), ACS_FUNC(bdf), reg, arg);
}

static int
is_there(pci_tree_read_fn read, void *arg, uint16_t bdf)
{
	return (rd(read, arg, bdf, PCI_VENDOR_ID) & 0xFFFFu) != 0xFFFFu;
}

static unsigned
type_of(pci_tree_read_fn read, void *arg, uint16_t bdf)
{
	return pci_tree_express_type(read, arg, ACS_BUS(bdf), ACS_DEV(bdf),
				     ACS_FUNC(bdf));
}

/* Whether a function is one whose control may be further on: the egress vector
 * is not there, and it is one of Intel's root ports. */
static int
may_be_late(pci_tree_read_fn read, void *arg, uint16_t bdf, uint16_t offers)
{
	return !(offers & PCI_ACS_EGRESS)
	    && (rd(read, arg, bdf, PCI_VENDOR_ID) & 0xFFFFu) == 0x8086u
	    && type_of(read, arg, bdf) == PCI_EXP_TYPE_ROOT_PORT;
}

/*
 * Where a function's capability is, or zero.
 *
 * ⚠️ A list that does not end is one this cannot read, and the function is
 * taken for one without the capability: what it is beside is then not said to
 * be kept apart.  And only a PCI Express function is asked, since on some
 * others the registers from 0x100 up are the first 256 once more.
 */
static uint16_t
find(pci_tree_read_fn read, void *arg, uint16_t bdf)
{
	uint16_t at = PCI_EXT_CAP_FIRST;

	if (type_of(read, arg, bdf) == PCI_TREE_NOT_EXPRESS)
		return 0;
	for (unsigned i = 0; i < ACS_CAP_HOPS && at >= PCI_EXT_CAP_FIRST; i++) {
		uint32_t head = rd(read, arg, bdf, at);

		if (head == 0 || head == 0xFFFFFFFFu)
			return 0;
		if (PCI_EXT_CAP_ID_OF(head) == PCI_EXT_CAP_ID_ACS)
			return at;
		at = (uint16_t)PCI_EXT_CAP_NEXT_OF(head);
	}
	return 0;
}

struct pci_acs
pci_acs_of(pci_tree_read_fn read, void *arg, uint16_t bdf)
{
	struct pci_acs a = { 0, 0, 0 };
	uint32_t regs;

	a.at = find(read, arg, bdf);
	if (a.at == 0)
		return a;

	regs = rd(read, arg, bdf, a.at + PCI_ACS_REGS);
	a.offers = regs & PCI_ACS_MASK;
	a.on = (regs >> 16) & PCI_ACS_MASK;
	if (a.on == 0 && may_be_late(read, arg, bdf, a.offers)) {
		regs = rd(read, arg, bdf, a.at + ACS_LATE_CONTROL);
		if ((regs & ~PCI_ACS_MASK) == 0)
			a.on = (uint16_t)regs;
	}
	return a;
}

static int
takes(pci_tree_read_fn read, pci_acs_write_fn write, void *arg, uint16_t bdf,
      uint16_t reg, uint32_t value)
{
	write(ACS_BUS(bdf), ACS_DEV(bdf), ACS_FUNC(bdf), reg, value, arg);
	return rd(read, arg, bdf, reg) == value;
}

/*
 * One function set as this file wants it.  Zero when it does not stay so.
 *
 * ⚠️ Further on, a register that reads as asked is not yet the control: it is
 * when it takes zero, and then what is asked.  One that is something else is
 * left as it was found.
 */
static int
turn_on(pci_tree_read_fn read, pci_acs_write_fn write, void *arg, uint16_t bdf,
	const struct pci_acs *a)
{
	uint16_t want = a->offers & ACS_APART, late = a->at + ACS_LATE_CONTROL;
	uint32_t regs = rd(read, arg, bdf, a->at + PCI_ACS_REGS), was;
	uint32_t control = ((regs >> 16) & ~ACS_ACROSS) | want;

	write(ACS_BUS(bdf), ACS_DEV(bdf), ACS_FUNC(bdf), a->at + PCI_ACS_REGS,
	      (control << 16) | (regs & 0xFFFFu), arg);
	control = rd(read, arg, bdf, a->at + PCI_ACS_REGS) >> 16;
	if ((control & want) == want)
		return (control & ACS_ACROSS) == 0;
	if ((control & PCI_ACS_MASK) != 0 || !may_be_late(read, arg, bdf, a->offers))
		return 0;

	was = rd(read, arg, bdf, late);
	if ((was & ~PCI_ACS_MASK) == 0
	    && takes(read, write, arg, bdf, late, 0)
	    && takes(read, write, arg, bdf, late,
		     (was & PCI_ACS_TRANSLATED) | want))
		return 1;
	write(ACS_BUS(bdf), ACS_DEV(bdf), ACS_FUNC(bdf), late, was, arg);
	return 0;
}

/* A root port, or one of a switch's away from the root. */
static int
is_downstream(pci_tree_read_fn read, void *arg, uint16_t bdf)
{
	unsigned type = type_of(read, arg, bdf);

	return type == PCI_EXP_TYPE_ROOT_PORT
	    || type == PCI_EXP_TYPE_DOWNSTREAM;
}

/*
 * Whether every port above `bus' passes on what was turned up below it.  Of
 * one that does not, "the handling of the TLP is undefined" (the ECN,
 * §6.11.1.1): it may send it back down to the very device it was for.
 */
static int
goes_up(pci_tree_read_fn read, void *arg, const struct pci_above *above,
	uint8_t bus)
{
	while (above[bus].kind != PCI_ABOVE_NONE) {
		uint16_t port = above[bus].bridge;

		if (is_downstream(read, arg, port)
		    && !(pci_acs_of(read, arg, port).on & PCI_ACS_FORWARD))
			return 0;
		bus = ACS_BUS(port);
	}
	return 1;
}

static int
redirects(const struct pci_acs *a)
{
	return (a->on & (PCI_ACS_REDIRECT | ACS_ACROSS)) == PCI_ACS_REDIRECT;
}

/*
 * One device, whose functions are the `many' from `first' on: whether each is
 * kept from the others.  The one a port's link ends at has all the numbers of
 * its bus, and one of the root complex's eight.  One alone has nothing beside
 * it.  Of several, one with the capability and no redirect in it reaches no
 * other -- those that do "must" have it (the ECN, §6.11.1.2) -- and one without
 * it does not say.
 */
static int
functions_apart(pci_tree_read_fn read, void *arg, const struct pci_above *above,
		uint16_t first, unsigned many)
{
	unsigned there = 0, loose = 0;

	for (unsigned f = 0; f < many; f++) {
		uint16_t bdf = (uint16_t)(first + f);
		struct pci_acs a;

		if (!is_there(read, arg, bdf))
			continue;
		there++;
		a = pci_acs_of(read, arg, bdf);
		if (a.at == 0
		    || ((a.offers & PCI_ACS_REDIRECT)
			&& !(redirects(&a)
			     && goes_up(read, arg, above, ACS_BUS(bdf)))))
			loose++;
	}
	return there < 2 || loose == 0;
}

/*
 * The root complex's own devices on `bus', a bit for each that has functions
 * nothing keeps apart.
 *
 * ⚠️ A device of one function may answer to all eight numbers (PCI Local Bus
 * Specification 3.0, 3.2.2.3.4), and is one: function 0 says whether there are
 * others.
 */
static uint32_t
root_devices(pci_tree_read_fn read, void *arg, const struct pci_above *above,
	     uint8_t bus)
{
	uint32_t one = 0;

	for (unsigned d = 0; d < 32; d++) {
		uint16_t first = (uint16_t)((bus << 8) | (d << 3));

		if (is_there(read, arg, first)
		    && (PCI_HEADER_TYPE_OF(rd(read, arg, first, PCI_HDR_DWORD))
			& PCI_HEADER_MULTIFUNC)
		    && !functions_apart(read, arg, above, first, 8))
			one |= 1u << d;
	}
	return one;
}

/*
 * The bus inside a switch: whether each port on it sends up what is for another.
 * Nothing else has a place there.  A function that is no such port says nothing
 * of what it reaches, or its bus is not the inside of a switch, and the port
 * above it says so wrongly.
 */
static int
switch_apart(pci_tree_read_fn read, void *arg, const struct pci_above *above,
	     uint8_t bus)
{
	for (unsigned f = 0; f < 256; f++) {
		uint16_t bdf = (uint16_t)((bus << 8) | f);
		struct pci_acs a;

		if (!is_there(read, arg, bdf))
			continue;
		a = pci_acs_of(read, arg, bdf);
		if (type_of(read, arg, bdf) != PCI_EXP_TYPE_DOWNSTREAM
		    || !redirects(&a) || !goes_up(read, arg, above, bus))
			return 0;
	}
	return 1;
}

static void
join(const struct pci_above *above, struct pci_acs_sets *sets, unsigned bus,
     uint8_t name)
{
	for (unsigned b = bus; b <= above[bus].last; b++)
		sets->bus[b] = name;
}

/*
 * The root ports.  What they pass on is in the root complex, where an engine
 * translates before it looks at whose address it is; but some pass a request
 * to one another first, as the ports of a chipset do.
 *
 * One that offers the redirect says that it does ("must be implemented by Root
 * Ports that support peer-to-peer traffic with other Root Ports", the ECN,
 * §6.11.1.1): where one did not stay as asked (`loose'), nothing says which
 * others it reaches, and what is below each is one set.  One that has it and
 * no redirect in it reaches none.  One without the capability is taken at its
 * word for the root complex, unless it is a function of a device with other
 * ports: those may reach each other inside it, and it does not say.
 */
static void
root_ports(pci_tree_read_fn read, void *arg, const struct pci_above *above,
	   struct pci_acs_sets *sets, int loose)
{
	uint8_t first = 0;

	for (unsigned b = 1; b < PCI_TREE_BUSES; b++) {
		uint8_t name = 0;
		unsigned beside = 0, silent = 0;

		if (above[b].kind != PCI_ABOVE_PORT
		    || type_of(read, arg, above[b].bridge)
		       != PCI_EXP_TYPE_ROOT_PORT)
			continue;
		if (first == 0)
			first = (uint8_t)b;
		for (unsigned c = 1; c < PCI_TREE_BUSES; c++) {
			if (above[c].kind != PCI_ABOVE_PORT
			    || above[c].bridge >> 3 != above[b].bridge >> 3)
				continue;
			if (name == 0)
				name = (uint8_t)c;
			beside++;
			if (pci_acs_of(read, arg, above[c].bridge).at == 0)
				silent++;
		}
		if (loose)
			join(above, sets, b, first);
		else if (beside > 1 && silent != 0)
			join(above, sets, b, name);
	}
}

void
pci_acs_turn_on(pci_tree_read_fn read, pci_acs_write_fn write, void *arg,
		const struct pci_above above[PCI_TREE_BUSES], int root_apart,
		struct pci_acs_sets *sets, struct pci_acs_count *n)
{
	uint8_t used[PCI_TREE_BUSES] = { 0 };	/* a function was found there */
	int loose = 0;

	*n = (struct pci_acs_count){ 0 };

	for (unsigned f = 0; f < 0x10000u; f++) {
		struct pci_acs a;

		if (!is_there(read, arg, (uint16_t)f)) {
			/*
			 * No function 0, no device -- but on a port's link,
			 * where all 256 numbers are one device's.
			 */
			if ((f & 7u) == 0 && above[f >> 8].kind != PCI_ABOVE_PORT)
				f |= 7u;
			continue;
		}
		used[f >> 8] = 1;
		a = pci_acs_of(read, arg, (uint16_t)f);
		if (a.at == 0)
			continue;
		n->have++;
		if (turn_on(read, write, arg, (uint16_t)f, &a))
			continue;
		n->refused++;
		if ((a.offers & PCI_ACS_REDIRECT)
		    && type_of(read, arg, (uint16_t)f) == PCI_EXP_TYPE_ROOT_PORT)
			loose = 1;
	}

	/*
	 * From the last bus back: what is behind a bridge has the higher
	 * number, so a set is written over those inside it.
	 */
	for (unsigned b = 0; b < PCI_TREE_BUSES; b++) {
		sets->bus[b] = 0;
		sets->device[b] = !root_apart && used[b]
				  && above[b].kind == PCI_ABOVE_NONE
				  ? root_devices(read, arg, above, (uint8_t)b) : 0;
	}
	for (unsigned b = PCI_TREE_BUSES - 1; b > 0; b--) {
		uint16_t port = above[b].bridge;
		int apart = 1;

		if (above[b].kind == PCI_ABOVE_NONE)
			continue;
		if (above[b].kind != PCI_ABOVE_PORT)
			apart = 0;	/* a conventional bus: one wire for all */
		else if (is_downstream(read, arg, port))
			apart = functions_apart(read, arg, above,
						(uint16_t)(b << 8), 256);
		else
			apart = switch_apart(read, arg, above, (uint8_t)b);
		if (!apart)
			join(above, sets, b, (uint8_t)b);
	}
	root_ports(read, arg, above, sets, loose);

	for (unsigned b = 1; b < PCI_TREE_BUSES; b++) {
		if (sets->bus[b] != 0)
			n->joined++;
		if (above[b].kind != PCI_ABOVE_PORT
		    || !is_downstream(read, arg, above[b].bridge))
			continue;
		n->ports++;
		if (!(pci_acs_of(read, arg, above[b].bridge).on & PCI_ACS_SOURCE))
			n->unvalidated++;
	}
}

/* ── This machine's ───────────────────────────────────────────────── */

static struct pci_acs_sets	machine_sets;

static uint32_t
machine_read(uint8_t bus, uint8_t dev, uint8_t func, uint16_t reg, void *arg)
{
	(void)arg;
	return pci_cfg_read(0, bus, dev, func, reg);
}

static void
machine_write(uint8_t bus, uint8_t dev, uint8_t func, uint16_t reg,
	      uint32_t value, void *arg)
{
	(void)arg;
	pci_cfg_write(0, bus, dev, func, reg, value);
}

void
pci_acs_enable(int root_apart, struct pci_acs_count *n)
{
	pci_acs_turn_on(machine_read, machine_write, 0, pci_tree(), root_apart,
			&machine_sets, n);
}

static unsigned
set_in(const struct pci_acs_sets *sets, uint16_t bdf)
{
	if (sets->bus[ACS_BUS(bdf)] != 0)
		return sets->bus[ACS_BUS(bdf)];
	return (sets->device[ACS_BUS(bdf)] >> ACS_DEV(bdf)) & 1u
	       ? PCI_ACS_ONE_DEVICE + (bdf >> 3) : 0;
}

static int
apart_in(const struct pci_acs_sets *sets, uint16_t a, uint16_t b)
{
	unsigned set = set_in(sets, a);

	return set == 0 || set != set_in(sets, b);
}

int
pci_acs_apart(uint16_t a, uint16_t b)
{
	return apart_in(&machine_sets, a, b);
}

unsigned
pci_acs_set(uint16_t bdf)
{
	return set_in(&machine_sets, bdf);
}

int
pci_acs_passes_any_id(uint16_t bdf)
{
	return is_downstream(machine_read, 0, bdf)
	    && !(pci_acs_of(machine_read, 0, bdf).on & PCI_ACS_SOURCE);
}

/*
 * ── The check: two configuration spaces written down here ────────────
 *
 *	bus 0	01.0	a root port, to bus 1.  Error reporting first in its
 *			list; firmware left E, T and B on
 *		02.0	a root port without the capability, to bus 2
 *		03.0	one of Intel's, its control a dword further on, to bus 3
 *		04.0	the same, and one that no document names, to buses 4 to 7
 *		05.0	a root port, to buses 8 to 11
 *		06.0	a root port, to buses 12 to 15
 *		1c.0	two root ports of one device without the capability,
 *		1c.1	to buses 16 and 17
 *		1d.0	a root port, to buses 18 and 19
 *		1e.0	a root port whose list never ends, to bus 20
 *		1f.0	a root port, to buses 21 to 23
 *		10.0	two functions of the root complex, neither with the
 *		10.3	capability, on conventional PCI
 *		11.0	two that have the redirect
 *		11.1
 *		12.0	one that answers to the number of another as well
 *		12.5
 *	bus 1	00.0	two functions that have the redirect
 *		00.1
 *	bus 2	00.0	two functions, the second without the capability
 *		00.1
 *	bus 3	00.0	two functions that have it, and offer no redirect
 *		00.1
 *	bus 4	00.0	a switch, below a port that does not forward
 *	bus 5	00.0	  its two ports, to buses 6 and 7
 *		01.0
 *	bus 8	00.0	a switch, both its ports with the capability,
 *	bus 9	00.0	  to buses 10 and 11
 *		01.0
 *	bus 10	00.0	two functions, below ports that forward, the second
 *		00.1	without the capability
 *	bus 12	00.0	a switch, its second port without it,
 *	bus 13	00.0	  to buses 14 and 15
 *		01.0
 *	bus 18	00.0	a PCI Express to PCI bridge, to bus 19
 *	bus 21	00.0	a switch, whose one port has the capability,
 *	bus 22	00.0	  to bus 23, and beside it
 *		01.0	  an endpoint without it
 *	buses 6 7 11 14 15 16 17 20 23	00.0	an endpoint; bus 19, two
 *
 * And another, of three root ports that offer the redirect, to buses 1, 2 and
 * 3, and 02.0 alone takes it.  01.0 takes it a dword further on, and is not
 * Intel's: what is there nobody knows.  03.0 is, and what it has there reads as
 * asked and does not change.
 */
#define	SPACE_FN(b, d, f)	(uint16_t)(((b) << 8) | ((d) << 3) | (f))

struct space_dword {
	uint16_t	bdf;
	uint16_t	reg;
	uint32_t	value;
	uint32_t	takes;		/* the bits a write changes */
};

struct space {
	struct space_dword	*dwords;
	unsigned		n;
};

#define	SPACE_HEAD(fn, id, type, exp)					\
	{ fn, PCI_VENDOR_ID, (id), 0 },					\
	{ fn, PCI_HDR_DWORD, (uint32_t)(type) << 16, 0 },		\
	{ fn, PCI_COMMAND, (uint32_t)PCI_STATUS_CAP_LIST << 16, 0 },	\
	{ fn, PCI_CAP_POINTER, 0x40, 0 },				\
	{ fn, 0x40, ((uint32_t)(((exp) << 4) | 2u) << 16) | PCI_CAP_ID_EXP, 0 }
#define	SPACE_END(fn)	SPACE_HEAD(fn, 0x12341AF4u, 0, 0)
#define	SPACE_OF_MORE(fn)						\
	SPACE_HEAD(fn, 0x12341AF4u, PCI_HEADER_MULTIFUNC, 9)
/* On conventional PCI: no list, and `more' says that it is one of several. */
#define	SPACE_PLAIN(fn, more)						\
	{ fn, PCI_VENDOR_ID, 0x12341AF4u, 0 },				\
	{ fn, PCI_HDR_DWORD, (uint32_t)(more) << 16, 0 }
#define	SPACE_PORT(fn, id, exp, sec, sub)				\
	SPACE_HEAD(fn, id, PCI_HEADER_TYPE_BRIDGE, exp),		\
	{ fn, PCI_BUS_NUMBERS,						\
	  ((uint32_t)(sub) << 16) | ((uint32_t)(sec) << 8) | ((fn) >> 8), 0 }
#define	SPACE_CAP(fn, at, id, next)					\
	{ fn, at, ((uint32_t)(next) << 20) | (1u << 16) | (id), 0 }
/* The capability at `at': what it offers, what it was left at, what it takes. */
#define	SPACE_ACS(fn, at, offers, left, takes)				\
	SPACE_CAP(fn, at, PCI_EXT_CAP_ID_ACS, 0),			\
	{ fn, (at) + PCI_ACS_REGS, ((uint32_t)(left) << 16) | (offers),	\
	  (uint32_t)(takes) << 16 }
/* Its control a dword further on (332691 has it so at 140h), reading `is'. */
#define	SPACE_LATE(fn, is, takes)					\
	SPACE_CAP(fn, 0x100, PCI_EXT_CAP_ID_ACS, 0),			\
	{ fn, 0x104, 0x0F, 0 },						\
	{ fn, 0x108, is, takes }
#define	SPACE_ID	0x000C1B36u
#define	SPACE_FULL	(ACS_APART | PCI_ACS_TRANSLATED | PCI_ACS_DIRECT)

static struct space_dword space_one[] = {
	SPACE_PORT(SPACE_FN(0, 1, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 1, 1),
	SPACE_CAP(SPACE_FN(0, 1, 0), 0x100, 0x0001, 0x148),
	SPACE_ACS(SPACE_FN(0, 1, 0), 0x148, PCI_ACS_MASK,
		  ACS_ACROSS | PCI_ACS_TRANSLATED, PCI_ACS_MASK),
	SPACE_PORT(SPACE_FN(0, 2, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 2, 2),
	SPACE_PORT(SPACE_FN(0, 3, 0), 0xA1148086u, PCI_EXP_TYPE_ROOT_PORT, 3, 3),
	SPACE_LATE(SPACE_FN(0, 3, 0), 0, 0x0F),
	SPACE_PORT(SPACE_FN(0, 4, 0), 0x12348086u, PCI_EXP_TYPE_ROOT_PORT, 4, 7),
	SPACE_LATE(SPACE_FN(0, 4, 0), 0, 0x0F),
	SPACE_PORT(SPACE_FN(0, 5, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 8, 11),
	SPACE_ACS(SPACE_FN(0, 5, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PORT(SPACE_FN(0, 6, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 12, 15),
	SPACE_ACS(SPACE_FN(0, 6, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PORT(SPACE_FN(0, 28, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 16, 16),
	SPACE_PORT(SPACE_FN(0, 28, 1), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 17, 17),
	SPACE_PORT(SPACE_FN(0, 29, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 18, 19),
	SPACE_ACS(SPACE_FN(0, 29, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PORT(SPACE_FN(0, 30, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 20, 20),
	SPACE_CAP(SPACE_FN(0, 30, 0), 0x100, 0x0001, 0x100),
	SPACE_PORT(SPACE_FN(0, 31, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 21, 23),
	SPACE_ACS(SPACE_FN(0, 31, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PLAIN(SPACE_FN(0, 16, 0), PCI_HEADER_MULTIFUNC),
	SPACE_PLAIN(SPACE_FN(0, 16, 3), PCI_HEADER_MULTIFUNC),
	SPACE_OF_MORE(SPACE_FN(0, 17, 0)),
	SPACE_ACS(SPACE_FN(0, 17, 0), 0x100, 0x0C, 0, 0x0C),
	SPACE_OF_MORE(SPACE_FN(0, 17, 1)),
	SPACE_ACS(SPACE_FN(0, 17, 1), 0x100, 0x0C, 0, 0x0C),
	SPACE_PLAIN(SPACE_FN(0, 18, 0), 0),
	SPACE_PLAIN(SPACE_FN(0, 18, 5), 0),

	SPACE_END(SPACE_FN(1, 0, 0)),
	SPACE_ACS(SPACE_FN(1, 0, 0), 0x100, 0x0C, 0, 0x0C),
	SPACE_END(SPACE_FN(1, 0, 1)),
	SPACE_ACS(SPACE_FN(1, 0, 1), 0x100, 0x0C, 0, 0x0C),
	SPACE_END(SPACE_FN(2, 0, 0)),
	SPACE_ACS(SPACE_FN(2, 0, 0), 0x100, 0x0C, 0, 0x0C),
	SPACE_END(SPACE_FN(2, 0, 1)),
	SPACE_END(SPACE_FN(3, 0, 0)),
	SPACE_ACS(SPACE_FN(3, 0, 0), 0x100, 0, 0, 0),
	SPACE_END(SPACE_FN(3, 0, 1)),
	SPACE_ACS(SPACE_FN(3, 0, 1), 0x100, 0, 0, 0),

	SPACE_PORT(SPACE_FN(4, 0, 0), SPACE_ID, PCI_EXP_TYPE_UPSTREAM, 5, 7),
	SPACE_PORT(SPACE_FN(5, 0, 0), SPACE_ID, PCI_EXP_TYPE_DOWNSTREAM, 6, 6),
	SPACE_ACS(SPACE_FN(5, 0, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PORT(SPACE_FN(5, 1, 0), SPACE_ID, PCI_EXP_TYPE_DOWNSTREAM, 7, 7),
	SPACE_ACS(SPACE_FN(5, 1, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PORT(SPACE_FN(8, 0, 0), SPACE_ID, PCI_EXP_TYPE_UPSTREAM, 9, 11),
	SPACE_PORT(SPACE_FN(9, 0, 0), SPACE_ID, PCI_EXP_TYPE_DOWNSTREAM, 10, 10),
	SPACE_ACS(SPACE_FN(9, 0, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PORT(SPACE_FN(9, 1, 0), SPACE_ID, PCI_EXP_TYPE_DOWNSTREAM, 11, 11),
	SPACE_ACS(SPACE_FN(9, 1, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PORT(SPACE_FN(12, 0, 0), SPACE_ID, PCI_EXP_TYPE_UPSTREAM, 13, 15),
	SPACE_PORT(SPACE_FN(13, 0, 0), SPACE_ID, PCI_EXP_TYPE_DOWNSTREAM, 14, 14),
	SPACE_ACS(SPACE_FN(13, 0, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PORT(SPACE_FN(13, 1, 0), SPACE_ID, PCI_EXP_TYPE_DOWNSTREAM, 15, 15),

	SPACE_PORT(SPACE_FN(21, 0, 0), SPACE_ID, PCI_EXP_TYPE_UPSTREAM, 22, 23),
	SPACE_PORT(SPACE_FN(22, 0, 0), SPACE_ID, PCI_EXP_TYPE_DOWNSTREAM, 23, 23),
	SPACE_ACS(SPACE_FN(22, 0, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_END(SPACE_FN(22, 1, 0)), SPACE_END(SPACE_FN(23, 0, 0)),

	SPACE_PORT(SPACE_FN(18, 0, 0), SPACE_ID, PCI_EXP_TYPE_TO_PCI, 19, 19),
	{ SPACE_FN(19, 1, 0), PCI_VENDOR_ID, 0x12341AF4u, 0 },
	{ SPACE_FN(19, 2, 0), PCI_VENDOR_ID, 0x12341AF4u, 0 },
	SPACE_END(SPACE_FN(6, 0, 0)), SPACE_END(SPACE_FN(7, 0, 0)),
	SPACE_END(SPACE_FN(10, 0, 0)), SPACE_END(SPACE_FN(11, 0, 0)),
	SPACE_ACS(SPACE_FN(10, 0, 0), 0x100, 0x0C, 0, 0x0C),
	SPACE_END(SPACE_FN(10, 0, 1)),
	SPACE_END(SPACE_FN(14, 0, 0)), SPACE_END(SPACE_FN(15, 0, 0)),
	SPACE_END(SPACE_FN(16, 0, 0)), SPACE_END(SPACE_FN(17, 0, 0)),
	SPACE_END(SPACE_FN(20, 0, 0)),
};

static struct space_dword space_two[] = {
	SPACE_PORT(SPACE_FN(0, 1, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 1, 1),
	SPACE_LATE(SPACE_FN(0, 1, 0), 0, 0x0F),
	SPACE_PORT(SPACE_FN(0, 2, 0), SPACE_ID, PCI_EXP_TYPE_ROOT_PORT, 2, 2),
	SPACE_ACS(SPACE_FN(0, 2, 0), 0x100, SPACE_FULL, 0, SPACE_FULL),
	SPACE_PORT(SPACE_FN(0, 3, 0), 0x12348086u, PCI_EXP_TYPE_ROOT_PORT, 3, 3),
	SPACE_LATE(SPACE_FN(0, 3, 0), 0x0F, 0),
	SPACE_END(SPACE_FN(1, 0, 0)), SPACE_END(SPACE_FN(2, 0, 0)),
	SPACE_END(SPACE_FN(3, 0, 0)),
};

/* As the two readers of configuration space: a register nobody wrote down is
 * zero in a function that is there, and all ones in one that is not. */
static struct space_dword *
space_find(const struct space *sp, uint16_t bdf, uint16_t reg, int *there)
{
	*there = 0;
	for (unsigned i = 0; i < sp->n; i++) {
		if (sp->dwords[i].bdf != bdf)
			continue;
		*there = 1;
		if (sp->dwords[i].reg == reg)
			return &sp->dwords[i];
	}
	return 0;
}

static uint32_t
space_read(uint8_t bus, uint8_t dev, uint8_t func, uint16_t reg, void *arg)
{
	int there;
	const struct space_dword *d = space_find(arg, SPACE_FN(bus, dev, func),
						 reg, &there);

	return d != 0 ? d->value : there ? 0 : 0xFFFFFFFFu;
}

static void
space_write(uint8_t bus, uint8_t dev, uint8_t func, uint16_t reg,
	    uint32_t value, void *arg)
{
	int there;
	struct space_dword *d = space_find(arg, SPACE_FN(bus, dev, func), reg,
					   &there);

	if (d != 0)
		d->value = (d->value & ~d->takes) | (value & d->takes);
}

int
pci_acs_check(unsigned *ran, unsigned *wrong)
{
	static const struct {
		uint16_t	bdf;
		uint8_t		has;
		uint8_t		on;
	} set[] = {
		/* E and T off, and B, which firmware left on, still on */
		{ SPACE_FN(0, 1, 0), 1, ACS_APART | PCI_ACS_TRANSLATED },
		{ SPACE_FN(1, 0, 1), 1, PCI_ACS_REDIRECT | PCI_ACS_COMPLETION },
		{ SPACE_FN(0, 2, 0), 0, 0 },
		/* written a dword further on, and no forwarding to turn on */
		{ SPACE_FN(0, 3, 0), 1, ACS_APART & ~PCI_ACS_FORWARD },
		{ SPACE_FN(0, 4, 0), 1, ACS_APART & ~PCI_ACS_FORWARD },
		{ SPACE_FN(9, 1, 0), 1, ACS_APART },
		{ SPACE_FN(13, 1, 0), 0, 0 },
		{ SPACE_FN(0, 30, 0), 0, 0 },	/* its list never ends */
	};
	static const struct {
		uint16_t	a, b;
		int		apart;
	} pairs[] = {
		{ SPACE_FN(1, 0, 0), SPACE_FN(1, 0, 1), 1 },
		{ SPACE_FN(2, 0, 0), SPACE_FN(2, 0, 1), 0 },
		{ SPACE_FN(2, 0, 0), SPACE_FN(1, 0, 0), 1 },
		{ SPACE_FN(3, 0, 0), SPACE_FN(3, 0, 1), 1 },
		{ SPACE_FN(6, 0, 0), SPACE_FN(7, 0, 0), 0 },
		{ SPACE_FN(6, 0, 0), SPACE_FN(3, 0, 0), 1 },
		{ SPACE_FN(10, 0, 0), SPACE_FN(10, 0, 1), 0 },
		{ SPACE_FN(10, 0, 0), SPACE_FN(11, 0, 0), 1 },
		{ SPACE_FN(14, 0, 0), SPACE_FN(15, 0, 0), 0 },
		{ SPACE_FN(14, 0, 0), SPACE_FN(10, 0, 0), 1 },
		{ SPACE_FN(16, 0, 0), SPACE_FN(17, 0, 0), 0 },
		{ SPACE_FN(16, 0, 0), SPACE_FN(20, 0, 0), 1 },
		{ SPACE_FN(19, 1, 0), SPACE_FN(19, 2, 0), 0 },
		{ SPACE_FN(19, 1, 0), SPACE_FN(18, 0, 0), 1 },
		{ SPACE_FN(23, 0, 0), SPACE_FN(22, 1, 0), 0 },
		{ SPACE_FN(0, 1, 0), SPACE_FN(0, 2, 0), 1 },
	};
	struct space one = { space_one, sizeof(space_one) / sizeof(space_one[0]) };
	struct space two = { space_two, sizeof(space_two) / sizeof(space_two[0]) };
	static const struct {
		uint16_t	a, b;
		int		intel, other;	/* apart, by the engine */
	} inside[] = {
		{ SPACE_FN(0, 16, 0), SPACE_FN(0, 16, 3), 1, 0 },
		{ SPACE_FN(0, 16, 3), SPACE_FN(0, 16, 3), 1, 0 },
		{ SPACE_FN(0, 17, 0), SPACE_FN(0, 17, 1), 1, 1 },
		{ SPACE_FN(0, 18, 0), SPACE_FN(0, 18, 5), 1, 1 },
		{ SPACE_FN(0, 16, 0), SPACE_FN(0, 17, 0), 1, 1 },
		{ SPACE_FN(0, 16, 0), SPACE_FN(16, 0, 0), 1, 1 },
	};
	static struct pci_above above[PCI_TREE_BUSES];
	static struct pci_acs_sets sets;
	struct pci_acs_count n;
	unsigned asked = 0, bad = 0;

	pci_tree_walk(space_read, &one, above);
	pci_acs_turn_on(space_read, space_write, &one, above, 1, &sets, &n);

	for (unsigned i = 0; i < sizeof(set) / sizeof(set[0]); i++) {
		struct pci_acs a = pci_acs_of(space_read, &one, set[i].bdf);

		asked++;
		if ((a.at != 0) != set[i].has || a.on != set[i].on)
			bad++;
	}
	for (unsigned i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
		asked++;
		if (apart_in(&sets, pairs[i].a, pairs[i].b) != pairs[i].apart)
			bad++;
	}
	/*
	 * Twenty-one functions have it and each took it; of eighteen ports,
	 * 02.0, 1c.0, 1c.1, 1e.0 and 0d:01.0 check no id.
	 */
	asked += 3;
	bad += n.have != 21;
	bad += n.refused != 0;
	bad += n.ports != 18 || n.unvalidated != 5;

	/* The root complex's own, and again where the engine does not say. */
	for (unsigned i = 0; i < sizeof(inside) / sizeof(inside[0]); i++) {
		asked++;
		if (apart_in(&sets, inside[i].a, inside[i].b) != inside[i].intel)
			bad++;
	}
	pci_acs_turn_on(space_read, space_write, &one, above, 0, &sets, &n);
	for (unsigned i = 0; i < sizeof(inside) / sizeof(inside[0]); i++) {
		asked++;
		if (apart_in(&sets, inside[i].a, inside[i].b) != inside[i].other)
			bad++;
	}

	pci_tree_walk(space_read, &two, above);
	pci_acs_turn_on(space_read, space_write, &two, above, 1, &sets, &n);
	asked += 3;
	bad += n.have != 3 || n.refused != 2;
	bad += apart_in(&sets, SPACE_FN(1, 0, 0), SPACE_FN(2, 0, 0)) != 0;
	bad += apart_in(&sets, SPACE_FN(2, 0, 0), SPACE_FN(3, 0, 0)) != 0;

	*ran = asked;
	*wrong = bad;
	return bad == 0;
}
