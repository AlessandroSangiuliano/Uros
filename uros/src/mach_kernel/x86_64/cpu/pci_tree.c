/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	pci_tree.c — the bridges of configuration space, and the requester ids
 *	that cross them (#610).  See <cpu/pci_tree.h>.
 */

#include <stdint.h>

#include <cpu/pci_cfg.h>
#include <cpu/pci_tree.h>
#include <device/pci.h>

/* As pci_cfg_find_cap() bounds the same walk, for the same reason. */
#define	TREE_CAP_HOPS		48u

/*
 * A capability list that does not end is one this cannot read, and its bridge
 * is taken for a conventional one: the kind that shares an id, which costs a
 * device its domain and never confines one that is not.
 */
unsigned
pci_tree_express_type(pci_tree_read_fn read, void *arg, uint8_t bus,
		      uint8_t dev, uint8_t func)
{
	uint32_t status = read(bus, dev, func, PCI_COMMAND, arg) >> 16;
	unsigned at, hops;

	if (!(status & PCI_STATUS_CAP_LIST))
		return PCI_TREE_NOT_EXPRESS;

	at = read(bus, dev, func, PCI_CAP_POINTER, arg) & 0xFCu;
	for (hops = 0; hops < TREE_CAP_HOPS && at >= 0x40u; hops++) {
		uint32_t cap = read(bus, dev, func, (uint16_t)at, arg);

		if ((cap & 0xFFu) == PCI_CAP_ID_EXP)
			return PCI_EXP_TYPE_OF(cap);
		at = (cap >> 8) & 0xFCu;
	}
	return PCI_TREE_NOT_EXPRESS;
}

/* One function, written down above the bus behind it where it is a bridge. */
static void
note_bridge(pci_tree_read_fn read, void *arg, uint8_t bus, uint8_t dev,
	    uint8_t func, struct pci_above above[PCI_TREE_BUSES])
{
	uint32_t numbers;
	unsigned behind;

	if ((read(bus, dev, func, PCI_VENDOR_ID, arg) & 0xFFFFu) == 0xFFFFu
	    || (PCI_HEADER_TYPE_OF(read(bus, dev, func, PCI_HDR_DWORD, arg))
		& PCI_HEADER_TYPE_MASK) != PCI_HEADER_TYPE_BRIDGE)
		return;

	/*
	 * Zero is a bridge nobody numbered.  A secondary bus at or below the
	 * bridge's own is no tree, and refusing it here is what makes every
	 * climb end: the bus above is always the lower number.  The first to
	 * claim a bus keeps it, since a device that ignores the function number
	 * answers for all eight.
	 */
	numbers = read(bus, dev, func, PCI_BUS_NUMBERS, arg);
	behind = PCI_SECONDARY_OF(numbers);
	if (behind <= bus || above[behind].kind != PCI_ABOVE_NONE)
		return;

	switch (pci_tree_express_type(read, arg, bus, dev, func)) {
	case PCI_EXP_TYPE_ROOT_PORT:
	case PCI_EXP_TYPE_UPSTREAM:
	case PCI_EXP_TYPE_DOWNSTREAM:
		above[behind].kind = PCI_ABOVE_PORT;
		break;
	case PCI_EXP_TYPE_TO_PCI:
		above[behind].kind = PCI_ABOVE_PCIE_TO_PCI;
		break;
	default:
		above[behind].kind = PCI_ABOVE_BRIDGE;
		break;
	}
	above[behind].last = PCI_SUBORDINATE_OF(numbers);
	above[behind].bridge = (uint16_t)((bus << 8) | (dev << 3) | func);
}

void
pci_tree_walk(pci_tree_read_fn read, void *arg,
	      struct pci_above above[PCI_TREE_BUSES])
{
	for (unsigned b = 0; b < PCI_TREE_BUSES; b++) {
		above[b].kind = PCI_ABOVE_NONE;
		above[b].last = 0;
		above[b].bridge = 0;
	}

	for (unsigned bus = 0; bus < PCI_TREE_BUSES; bus++)
		for (unsigned dev = 0; dev < 32; dev++) {
			if ((read((uint8_t)bus, (uint8_t)dev, 0, PCI_VENDOR_ID,
				  arg) & 0xFFFFu) == 0xFFFFu)
				continue;
			for (unsigned func = 0; func < 8; func++)
				note_bridge(read, arg, (uint8_t)bus,
					    (uint8_t)dev, (uint8_t)func, above);
		}
}

static uint32_t
machine_read(uint8_t bus, uint8_t dev, uint8_t func, uint16_t reg, void *arg)
{
	(void)arg;
	return pci_cfg_read(0, bus, dev, func, reg);
}

const struct pci_above *
pci_tree(void)
{
	static struct pci_above	machine[PCI_TREE_BUSES];
	static int		walked;

	if (!walked) {
		pci_tree_walk(machine_read, 0, machine);
		walked = 1;
	}
	return machine;
}

int
pci_tree_answers(pci_tree_read_fn read, void *arg,
		 const struct pci_above above[PCI_TREE_BUSES], uint8_t bus)
{
	int here = above[bus].kind != PCI_ABOVE_NONE;

	for (unsigned dev = 0; dev < 32 && !here; dev++)
		here = (read(bus, (uint8_t)dev, 0, PCI_VENDOR_ID, arg) & 0xFFFFu)
		       != 0xFFFFu;
	return here;
}

int
pci_window(uint16_t bridge, int prefetched, uint64_t *first, uint64_t *last)
{
	return pci_tree_window(machine_read, 0, bridge, prefetched, first, last);
}

int
pci_tree_behind(const struct pci_above above[PCI_TREE_BUSES], uint16_t bdf,
		uint8_t *first, uint8_t *last)
{
	for (unsigned b = 1; b < PCI_TREE_BUSES; b++)
		if (above[b].kind != PCI_ABOVE_NONE && above[b].bridge == bdf) {
			*first = (uint8_t)b;
			*last = above[b].last;
			return 1;
		}
	return 0;
}

int
pci_tree_window(pci_tree_read_fn read, void *arg, uint16_t bridge,
		int prefetched, uint64_t *first, uint64_t *last)
{
	uint8_t bus = (uint8_t)(bridge >> 8);
	uint8_t dev = (uint8_t)((bridge >> 3) & 0x1F), func = (uint8_t)(bridge & 7);
	uint32_t w = read(bus, dev, func, prefetched ? PCI_BRIDGE_PREFETCHED
						     : PCI_BRIDGE_MEMORY, arg);

	*first = PCI_WINDOW_BASE_OF(w);
	*last = PCI_WINDOW_LIMIT_OF(w);
	if (prefetched && PCI_WINDOW_IS_64(w)) {
		*first |= (uint64_t)read(bus, dev, func,
					 PCI_BRIDGE_PREFETCHED_BASE_HI, arg) << 32;
		*last |= (uint64_t)read(bus, dev, func,
					PCI_BRIDGE_PREFETCHED_LIMIT_HI, arg) << 32;
	}
	return *first <= *last;
}

enum pci_above_kind
pci_tree_shares_id(const struct pci_above above[PCI_TREE_BUSES], uint16_t bdf,
		   uint16_t *as)
{
	enum pci_above_kind shares = PCI_ABOVE_NONE;
	unsigned bus = (unsigned)(bdf >> 8);

	*as = bdf;

	/*
	 * Up to the root, and the last bridge that does not pass ids on is the
	 * one whose word the root complex hears.
	 */
	while (above[bus].kind != PCI_ABOVE_NONE) {
		if (above[bus].kind == PCI_ABOVE_BRIDGE) {
			shares = PCI_ABOVE_BRIDGE;
			*as = above[bus].bridge;
		} else if (above[bus].kind == PCI_ABOVE_PCIE_TO_PCI) {
			shares = PCI_ABOVE_PCIE_TO_PCI;
			*as = (uint16_t)(bus << 8);
		}
		bus = (unsigned)(above[bus].bridge >> 8);
	}
	if (shares != PCI_ABOVE_NONE)
		return shares;

	/* And a conventional bridge, whose id everything behind it sends. */
	for (unsigned b = 1; b < PCI_TREE_BUSES; b++)
		if (above[b].kind == PCI_ABOVE_BRIDGE && above[b].bridge == bdf)
			return PCI_ABOVE_BRIDGE;
	return PCI_ABOVE_NONE;
}

/*
 * ── The check: a configuration space written down here ───────────────
 *
 *	bus 0	00.0	the host bridge
 *		01.0	a root port, to bus 1; its two windows, the second
 *			above 4 GiB
 *		02.0	a root port, to buses 2 to 7; its PCI Express
 *			capability is the second of its list; its windows
 *			closed, the second by its upper halves
 *		02.1	a bridge nobody numbered
 *		1e.0	a conventional bridge, to bus 8; a capability list, and
 *			no PCI Express in it; its second window has 32 bits,
 *			and what is past it is not the window's
 *		1f.0	a conventional bridge, to bus 9; its list never ends
 *	bus 1	00.0	an endpoint
 *	bus 2	00.0	a switch's upstream port, to buses 3 to 7
 *	bus 3	00.0	its first downstream port, to bus 4
 *		01.0	its second, to buses 5 to 7
 *	bus 4	00.0	an endpoint
 *	bus 5	00.0	a PCI Express to PCI bridge, to buses 6 and 7
 *	bus 6	01.0	a conventional bridge, to bus 7
 *		02.0	an endpoint
 *	bus 7	01.0	an endpoint
 *	bus 8	03.0	an endpoint
 */
#define	TREE_FN(b, d, f)	(uint16_t)(((b) << 8) | ((d) << 3) | (f))

struct tree_dword {
	uint16_t	bdf;
	uint16_t	reg;
	uint32_t	value;
};

#define	TREE_ID(b, d, f)	{ TREE_FN(b, d, f), PCI_VENDOR_ID, 0x12341AF4u }
#define	TREE_BRIDGE(b, d, f, sec, sub)					\
	TREE_ID(b, d, f),						\
	{ TREE_FN(b, d, f), PCI_HDR_DWORD, 0x00010000u },		\
	{ TREE_FN(b, d, f), PCI_BUS_NUMBERS,				\
	  ((uint32_t)(sub) << 16) | ((uint32_t)(sec) << 8) | (b) }
#define	TREE_LISTS(b, d, f, at)						\
	{ TREE_FN(b, d, f), PCI_COMMAND, (uint32_t)PCI_STATUS_CAP_LIST << 16 },\
	{ TREE_FN(b, d, f), PCI_CAP_POINTER, (at) }
#define	TREE_CAP(b, d, f, at, id, next, word)				\
	{ TREE_FN(b, d, f), (at),					\
	  ((uint32_t)(word) << 16) | ((uint32_t)(next) << 8) | (id) }
#define	TREE_EXPRESS(b, d, f, type)					\
	TREE_LISTS(b, d, f, 0x54),					\
	TREE_CAP(b, d, f, 0x54, PCI_CAP_ID_EXP, 0, ((type) << 4) | 2u)

#define	TREE_WINDOWS(b, d, f, mem, pref, base_hi, limit_hi)		\
	{ TREE_FN(b, d, f), PCI_BRIDGE_MEMORY, (mem) },			\
	{ TREE_FN(b, d, f), PCI_BRIDGE_PREFETCHED, (pref) },		\
	{ TREE_FN(b, d, f), PCI_BRIDGE_PREFETCHED_BASE_HI, (base_hi) },	\
	{ TREE_FN(b, d, f), PCI_BRIDGE_PREFETCHED_LIMIT_HI, (limit_hi) }

static const struct tree_dword tree_space[] = {
	TREE_ID(0, 0x00, 0),
	TREE_BRIDGE(0, 0x01, 0, 1, 1),
	TREE_EXPRESS(0, 0x01, 0, PCI_EXP_TYPE_ROOT_PORT),
	TREE_WINDOWS(0, 0x01, 0, 0xFE9FFE60u, 0xFFF10001u, 0x60u, 0x61u),
	TREE_BRIDGE(0, 0x02, 0, 2, 7),
	TREE_WINDOWS(0, 0x02, 0, 0x0000FFF0u, 0x20012001u, 0x61u, 0x60u),
	TREE_LISTS(0, 0x02, 0, 0x40),
	TREE_CAP(0, 0x02, 0, 0x40, PCI_CAP_ID_MSI, 0x60, 0),
	TREE_CAP(0, 0x02, 0, 0x60, PCI_CAP_ID_EXP, 0,
		 (PCI_EXP_TYPE_ROOT_PORT << 4) | 2u),
	TREE_BRIDGE(0, 0x02, 1, 0, 0),
	TREE_EXPRESS(0, 0x02, 1, PCI_EXP_TYPE_ROOT_PORT),
	TREE_BRIDGE(0, 0x1e, 0, 8, 8),
	TREE_LISTS(0, 0x1e, 0, 0x50),
	TREE_CAP(0, 0x1e, 0, 0x50, 0x0D, 0, 0),		/* a subsystem id */
	TREE_WINDOWS(0, 0x1e, 0, 0x0000FFF0u, 0xD1F0C000u, 0x60u, 0x61u),
	TREE_BRIDGE(0, 0x1f, 0, 9, 9),
	TREE_LISTS(0, 0x1f, 0, 0x50),
	TREE_CAP(0, 0x1f, 0, 0x50, 0x0D, 0x50, 0),	/* itself, for ever */
	TREE_ID(1, 0x00, 0),
	TREE_BRIDGE(2, 0x00, 0, 3, 7),
	TREE_EXPRESS(2, 0x00, 0, PCI_EXP_TYPE_UPSTREAM),
	TREE_BRIDGE(3, 0x00, 0, 4, 4),
	TREE_EXPRESS(3, 0x00, 0, PCI_EXP_TYPE_DOWNSTREAM),
	TREE_BRIDGE(3, 0x01, 0, 5, 7),
	TREE_EXPRESS(3, 0x01, 0, PCI_EXP_TYPE_DOWNSTREAM),
	TREE_ID(4, 0x00, 0),
	TREE_BRIDGE(5, 0x00, 0, 6, 7),
	TREE_EXPRESS(5, 0x00, 0, PCI_EXP_TYPE_TO_PCI),
	TREE_BRIDGE(6, 0x01, 0, 7, 7),
	TREE_ID(6, 0x02, 0),
	TREE_ID(7, 0x01, 0),
	TREE_ID(8, 0x03, 0),
};

/* Zero for a register of a function that is there, all ones for no function. */
static uint32_t
literal_read(uint8_t bus, uint8_t dev, uint8_t func, uint16_t reg, void *arg)
{
	uint32_t answer = 0xFFFFFFFFu;

	(void)arg;
	for (unsigned i = 0; i < sizeof(tree_space) / sizeof(tree_space[0]); i++) {
		if (tree_space[i].bdf != TREE_FN(bus, dev, func))
			continue;
		if (tree_space[i].reg == reg)
			return tree_space[i].value;
		answer = 0;
	}
	return answer;
}

pci_tree_read_fn
pci_tree_literal(struct pci_above above[PCI_TREE_BUSES])
{
	pci_tree_walk(literal_read, 0, above);
	return literal_read;
}

int
pci_tree_check(unsigned *ran, unsigned *wrong)
{
	static const struct {
		uint16_t	bdf;
		uint8_t		shares;		/* enum pci_above_kind */
		uint16_t	as;
	} ids[] = {
		{ TREE_FN(0, 0x02, 0), PCI_ABOVE_NONE, TREE_FN(0, 0x02, 0) },
		{ TREE_FN(1, 0x00, 0), PCI_ABOVE_NONE, TREE_FN(1, 0x00, 0) },
		{ TREE_FN(4, 0x00, 0), PCI_ABOVE_NONE, TREE_FN(4, 0x00, 0) },
		{ TREE_FN(5, 0x00, 0), PCI_ABOVE_NONE, TREE_FN(5, 0x00, 0) },
		{ TREE_FN(6, 0x02, 0), PCI_ABOVE_PCIE_TO_PCI, TREE_FN(6, 0, 0) },
		{ TREE_FN(7, 0x01, 0), PCI_ABOVE_PCIE_TO_PCI, TREE_FN(6, 0, 0) },
		{ TREE_FN(8, 0x03, 0), PCI_ABOVE_BRIDGE, TREE_FN(0, 0x1e, 0) },
		{ TREE_FN(9, 0x00, 0), PCI_ABOVE_BRIDGE, TREE_FN(0, 0x1f, 0) },
		{ TREE_FN(0, 0x1e, 0), PCI_ABOVE_BRIDGE, TREE_FN(0, 0x1e, 0) },
		{ TREE_FN(0, 0x00, 0), PCI_ABOVE_NONE, TREE_FN(0, 0x00, 0) },
	};
	static const struct {
		uint16_t	bdf;
		int		is;
		uint8_t		first, last;
	} spans[] = {
		{ TREE_FN(0, 0x02, 0), 1, 2, 7 },
		{ TREE_FN(3, 0x00, 0), 1, 4, 4 },
		{ TREE_FN(0, 0x02, 1), 0, 0, 0 },	/* nobody numbered it */
		{ TREE_FN(1, 0x00, 0), 0, 0, 0 },	/* no bridge */
	};
	static const struct {
		uint16_t	bridge;
		int		prefetched, open;
		uint64_t	first, last;
	} windows[] = {
		{ TREE_FN(0, 0x01, 0), 0, 1, 0xFE600000ULL, 0xFE9FFFFFULL },
		{ TREE_FN(0, 0x01, 0), 1, 1, 0x6000000000ULL, 0x61FFFFFFFFULL },
		{ TREE_FN(0, 0x02, 0), 0, 0, 0xFFF00000ULL, 0xFFFFFULL },
		{ TREE_FN(0, 0x02, 0), 1, 0, 0x6120000000ULL, 0x60200FFFFFULL },
		{ TREE_FN(0, 0x1e, 0), 1, 1, 0xC0000000ULL, 0xD1FFFFFFULL },
	};
	static struct pci_above	above[PCI_TREE_BUSES];
	unsigned n = 0, bad = 0;

	(void) pci_tree_literal(above);

	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		uint16_t as = 0xFFFFu;

		n++;
		if (pci_tree_shares_id(above, ids[i].bdf, &as) != ids[i].shares
		    || as != ids[i].as)
			bad++;
	}
	for (unsigned i = 0; i < sizeof(spans) / sizeof(spans[0]); i++) {
		uint8_t first = 0, last = 0;

		n++;
		if (pci_tree_behind(above, spans[i].bdf, &first, &last)
		    != spans[i].is
		    || first != spans[i].first || last != spans[i].last)
			bad++;
	}
	for (unsigned i = 0; i < sizeof(windows) / sizeof(windows[0]); i++) {
		uint64_t first = 0, last = 0;

		n++;
		if (pci_tree_window(literal_read, 0, windows[i].bridge,
				    windows[i].prefetched, &first, &last)
		    != windows[i].open
		    || first != windows[i].first || last != windows[i].last)
			bad++;
	}

	*ran = n;
	*wrong = bad;
	return bad == 0;
}
