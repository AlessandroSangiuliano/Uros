/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	iommu_group.c — which functions are one device to an IOMMU (#1179).  See
 *	<cpu/iommu_group.h>.
 */

#include <stdint.h>

#include <cpu/iommu_group.h>
#include <cpu/pci_tree.h>
#include <device/pci.h>

/* Where an id is in the table, or where the table ends. */
static unsigned
place_of(const struct iommu_groups *g, uint16_t id)
{
	unsigned i = 0;

	while (i < g->n && g->id[i] != id)
		i++;
	return i;
}

/* In the table, of a group of its own until it is linked.  Zero for no room. */
static int
put(struct iommu_groups *g, uint16_t id)
{
	if (place_of(g, id) < g->n)
		return 1;
	if (g->n == IOMMU_GROUPED_IDS) {
		g->more = 1;
		return 0;
	}
	g->id[g->n] = id;
	g->group[g->n] = id;
	g->n++;
	return 1;
}

/* One function may send both, so their groups are one, of the lower name. */
static void
link(struct iommu_groups *g, uint16_t a, uint16_t b)
{
	uint16_t one, other, name;

	if (a == b || !put(g, a) || !put(g, b))
		return;
	one = g->group[place_of(g, a)];
	other = g->group[place_of(g, b)];
	name = one < other ? one : other;
	for (unsigned i = 0; i < g->n; i++)
		if (g->group[i] == one || g->group[i] == other)
			g->group[i] = name;
}

/* Whether an alias entry says what `id' sends as.  Of segment 0, as all here:
 * the one this kernel's tables are for. */
static int
renames(const struct iommu_scope *s, uint16_t id)
{
	uint16_t first = (uint16_t)((s->bus << 8) | (s->dev << 3) | s->func);
	uint16_t last = (uint16_t)((s->last_bus << 8) | (s->last_dev << 3)
				   | s->last_func);

	return s->aliased && s->located && s->segment == 0
	    && id >= first && id <= last;
}

/*
 * What a request that carries `id' at its bus may carry at the root, each
 * linked to it.
 *
 * ⚠️ Every bridge on the way that puts an id in place, and not the last one
 * alone, whose word the root complex hears: a PCI Express to PCI bridge only
 * may ("in some instances", VT-d Rev 5.20 §3.12.1), and passes on what a
 * bridge further down put there.
 */
static void
link_what_it_sends(struct iommu_groups *g, const struct pci_above *above,
		   const struct iommu_scope *sc, unsigned n, uint16_t id)
{
	for (unsigned bus = id >> 8; above[bus].kind != PCI_ABOVE_NONE;
	     bus = above[bus].bridge >> 8)
		if (above[bus].kind == PCI_ABOVE_BRIDGE)
			link(g, id, above[bus].bridge);
		else if (above[bus].kind == PCI_ABOVE_PCIE_TO_PCI)
			link(g, id, (uint16_t)(bus << 8));

	for (unsigned i = 0; i < n; i++)
		if (renames(&sc[i], id))
			link(g, id, sc[i].alias);
}

/* Whether what is on this bus may send an id that is not its own. */
static int
bus_shares(const struct pci_above *above, const struct iommu_scope *sc,
	   unsigned n, unsigned bus)
{
	for (unsigned b = bus; above[b].kind != PCI_ABOVE_NONE;
	     b = above[b].bridge >> 8)
		if (above[b].kind != PCI_ABOVE_PORT)
			return 1;
	for (unsigned i = 0; i < n; i++)
		if (sc[i].aliased && sc[i].segment == 0
		    && bus >= sc[i].bus && bus <= sc[i].last_bus)
			return 1;
	return 0;
}

/* Each group's ids together, and rising: the order they are given out in. */
static void
sort(struct iommu_groups *g)
{
	for (unsigned i = 1; i < g->n; i++) {
		uint16_t id = g->id[i], group = g->group[i];
		unsigned at = i;

		while (at > 0 && (g->group[at - 1] > group
				  || (g->group[at - 1] == group
				      && g->id[at - 1] > id))) {
			g->id[at] = g->id[at - 1];
			g->group[at] = g->group[at - 1];
			at--;
		}
		g->id[at] = id;
		g->group[at] = group;
	}
}

void
iommu_groups_build(struct iommu_groups *g, pci_tree_read_fn read, void *arg,
		   const struct pci_above above[PCI_TREE_BUSES],
		   const struct iommu_scope *sc, unsigned n)
{
	g->n = 0;
	g->more = 0;

	for (unsigned bus = 0; bus < PCI_TREE_BUSES; bus++) {
		if (!bus_shares(above, sc, n, bus)
		    || !pci_tree_answers(read, arg, above, (uint8_t)bus))
			continue;
		for (unsigned fn = 0; fn < 256; fn++)
			if ((read((uint8_t)bus, (uint8_t)(fn >> 3),
				  (uint8_t)(fn & 7), PCI_VENDOR_ID, arg)
			     & 0xFFFFu) != 0xFFFFu)
				link_what_it_sends(g, above, sc, n,
						   (uint16_t)((bus << 8) | fn));
	}

	/*
	 * And what the ids put in place are given in their turn, that no
	 * function here has: the table grows while it is read, to its end.
	 */
	for (unsigned i = 0; i < g->n; i++)
		link_what_it_sends(g, above, sc, n, g->id[i]);
	sort(g);
}

uint16_t
iommu_groups_name(const struct iommu_groups *g, uint16_t id)
{
	unsigned at = place_of(g, id);

	return at < g->n ? g->group[at] : id;
}

unsigned
iommu_groups_ids(const struct iommu_groups *g, const uint16_t *id,
		 const uint16_t **ids)
{
	unsigned at = place_of(g, *id), first = 0, n = 0;

	*ids = id;
	if (at == g->n)
		return 1;
	while (g->group[first] != g->group[at])
		first++;
	while (first + n < g->n && g->group[first + n] == g->group[at])
		n++;
	*ids = &g->id[first];
	return g->more ? 0 : n;
}

/*
 * ── The check: the tree's own literal space, and alias entries ───────
 *
 * pci_tree.c has the space written down: behind a PCI Express to PCI bridge,
 * which puts 06:00.0 in place, 06:01.0, a conventional bridge itself, 06:02.0
 * and, behind that one, 07:01.0; behind 00:1e.0, a conventional bridge, 08:03.0;
 * and 00:1f.0, one with nothing behind it.
 *
 * Then the same with a table that says more: a bus that sends as an id of its
 * own, a device that sends as itself, one whose entry does not say what the
 * tree does, an id no function has sent as another, and an entry of another
 * segment.  Then a PCI Express to PCI bridge behind a conventional one, whose
 * id is one more that what is behind both may send.  And a machine with more
 * of them than there is room for.
 */
#define	GROUP_FN(b, d, f)	(uint16_t)(((b) << 8) | ((d) << 3) | (f))
#define	GROUP_ALIAS(seg, b, d, f, lb, ld, lf, as)			\
	{ .kind = IOMMU_SCOPE_ENDPOINT, .segment = (seg),		\
	  .bus = (b), .dev = (d), .func = (f),				\
	  .last_bus = (lb), .last_dev = (ld), .last_func = (lf),	\
	  .depth = 1, .located = 1, .aliased = 1, .alias = (as) }

/* 00:01.0, a conventional bridge to bus 1; 01:00.0, the other, to bus 2. */
static uint32_t
two_bridges_down(uint8_t bus, uint8_t dev, uint8_t func, uint16_t reg,
		 void *arg)
{
	uint16_t fn = GROUP_FN(bus, dev, func);

	(void)reg;
	(void)arg;
	return fn == GROUP_FN(0, 1, 0) || fn == GROUP_FN(1, 0, 0)
	    || fn == GROUP_FN(2, 5, 0) ? 0x12341AF4u : 0xFFFFFFFFu;
}

static uint32_t
everything_answers(uint8_t bus, uint8_t dev, uint8_t func, uint16_t reg,
		   void *arg)
{
	(void)bus;
	(void)dev;
	(void)func;
	(void)reg;
	(void)arg;
	return 0x12341AF4u;
}

/* Whether `id' is of the group `name', of `n' ids: each named so, rising, and
 * it among them. */
static int
group_is(const struct iommu_groups *g, uint16_t id, uint16_t name, unsigned n)
{
	const uint16_t *ids;
	int among = 0;

	if (iommu_groups_ids(g, &id, &ids) != n || ids[0] != name)
		return 0;
	for (unsigned i = 0; i < n; i++) {
		if (iommu_groups_name(g, ids[i]) != name
		    || (i > 0 && ids[i] <= ids[i - 1]))
			return 0;
		among |= ids[i] == id;
	}
	return among;
}

int
iommu_groups_check(unsigned *ran, unsigned *wrong)
{
	static const struct iommu_scope said[] = {
		GROUP_ALIAS(0, 3, 0x00, 0, 3, 0x1F, 7, GROUP_FN(10, 0x00, 0)),
		GROUP_ALIAS(0, 4, 0x00, 0, 4, 0x00, 0, GROUP_FN(4, 0x00, 0)),
		GROUP_ALIAS(0, 8, 0x03, 0, 8, 0x03, 0, GROUP_FN(8, 0x00, 0)),
		GROUP_ALIAS(0, 6, 0x00, 0, 6, 0x00, 0, GROUP_FN(5, 0x00, 0)),
		GROUP_ALIAS(1, 8, 0x03, 0, 8, 0x03, 0, GROUP_FN(0, 0x00, 0)),
	};
	static const struct {
		uint16_t	id;
		uint8_t		by_table;	/* asked with the entries too */
		uint16_t	name;
		uint8_t		n;
	} cases[] = {
		{ GROUP_FN(6, 0x02, 0), 0, GROUP_FN(6, 0x00, 0), 4 },
		{ GROUP_FN(7, 0x01, 0), 0, GROUP_FN(6, 0x00, 0), 4 },
		{ GROUP_FN(6, 0x00, 0), 0, GROUP_FN(6, 0x00, 0), 4 },
		{ GROUP_FN(8, 0x03, 0), 0, GROUP_FN(0, 0x1e, 0), 2 },
		{ GROUP_FN(0, 0x1e, 0), 0, GROUP_FN(0, 0x1e, 0), 2 },
		{ GROUP_FN(5, 0x00, 0), 0, GROUP_FN(5, 0x00, 0), 1 },
		{ GROUP_FN(0, 0x1f, 0), 0, GROUP_FN(0, 0x1f, 0), 1 },
		{ GROUP_FN(4, 0x00, 0), 0, GROUP_FN(4, 0x00, 0), 1 },
		{ GROUP_FN(3, 0x01, 0), 1, GROUP_FN(3, 0x00, 0), 3 },
		{ GROUP_FN(10, 0x00, 0), 1, GROUP_FN(3, 0x00, 0), 3 },
		{ GROUP_FN(4, 0x00, 0), 1, GROUP_FN(4, 0x00, 0), 1 },
		{ GROUP_FN(8, 0x03, 0), 1, GROUP_FN(0, 0x1e, 0), 3 },
		{ GROUP_FN(7, 0x01, 0), 1, GROUP_FN(5, 0x00, 0), 5 },
		{ GROUP_FN(0, 0x00, 0), 1, GROUP_FN(0, 0x00, 0), 1 },
	};
	static struct pci_above above[PCI_TREE_BUSES];
	static struct iommu_groups g;
	pci_tree_read_fn read = pci_tree_literal(above);
	const uint16_t below = GROUP_FN(2, 0x05, 0);
	const uint16_t full = GROUP_FN(1, 0x02, 0), alone = GROUP_FN(3, 0x02, 0);
	const uint16_t *ids;
	unsigned n = 0, bad = 0;

	for (unsigned table = 0; table < 2; table++) {
		iommu_groups_build(&g, read, 0, above, said,
				   table ? sizeof(said) / sizeof(said[0]) : 0);
		for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			if (cases[i].by_table != table)
				continue;
			n++;
			if (!group_is(&g, cases[i].id, cases[i].name,
				      cases[i].n))
				bad++;
		}
	}

	for (unsigned b = 0; b < PCI_TREE_BUSES; b++)
		above[b].kind = PCI_ABOVE_NONE;
	above[1].kind = PCI_ABOVE_BRIDGE;
	above[1].bridge = GROUP_FN(0, 0x01, 0);
	above[2].kind = PCI_ABOVE_PCIE_TO_PCI;
	above[2].bridge = GROUP_FN(1, 0x00, 0);
	iommu_groups_build(&g, two_bridges_down, 0, above, 0, 0);
	n++;
	if (!group_is(&g, below, GROUP_FN(0, 0x01, 0), 4))
		bad++;

	/* A bus full of them, then two: known whole, and not. */
	above[1].kind = PCI_ABOVE_PCIE_TO_PCI;
	above[2].kind = PCI_ABOVE_NONE;
	iommu_groups_build(&g, everything_answers, 0, above, 0, 0);
	n++;
	if (!group_is(&g, full, GROUP_FN(1, 0x00, 0), 256))
		bad++;
	above[2] = above[1];
	iommu_groups_build(&g, everything_answers, 0, above, 0, 0);
	n++;
	if (iommu_groups_ids(&g, &full, &ids) != 0
	    || iommu_groups_ids(&g, &alone, &ids) != 1)
		bad++;

	*ran = n;
	*wrong = bad;
	return bad == 0;
}
