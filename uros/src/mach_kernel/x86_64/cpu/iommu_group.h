/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	iommu_group.h — the functions that are one device to an IOMMU, since
 *	their requests carry ids in common (#1179).
 *
 *	🔑 AN ENGINE TELLS DEVICES APART BY THE ID A REQUEST CARRIES, and behind
 *	a PCI bridge that need not be the sender's (<cpu/pci_tree.h>).  What is
 *	there "can only be collectively assigned to a single domain", and
 *	software "must program multiple context entries, each corresponding to
 *	the possible set of source-ids", all alike (VT-d Rev 5.20 §3.12.1).  So
 *	it is a group: one domain, and the same entry for every id of it.
 *
 *	A function's requests may carry its own id, the one each bridge above it
 *	puts in its place, and the one an alias entry of the IVRS gives for any
 *	of those (48882 Rev 3.11, Table 107).  Two ids that one function may send
 *	are of one group, and so are the groups that have an id in common: the
 *	tree and the tables need not agree on which it is.
 */

#ifndef	_X86_64_CPU_IOMMU_GROUP_H_
#define	_X86_64_CPU_IOMMU_GROUP_H_

#include <stdint.h>

#include <cpu/iommu.h>
#include <cpu/pci_tree.h>

/* A full bus of them; a function alone, as nearly all are, takes no room. */
#define	IOMMU_GROUPED_IDS	256u

struct iommu_groups {
	uint16_t	id[IOMMU_GROUPED_IDS];	/* a group's together, rising */
	uint16_t	group[IOMMU_GROUPED_IDS]; /* its name: its lowest id  */
	unsigned	n;
	int		more;			/* some did not fit           */
};

/*
 * The groups among the functions that answer in configuration space, by the
 * bridges above them and the alias entries among the `n' scopes at `sc'.  Only
 * the buses that either names are read.
 */
void iommu_groups_build(struct iommu_groups *g, pci_tree_read_fn read,
			void *arg, const struct pci_above above[PCI_TREE_BUSES],
			const struct iommu_scope *sc, unsigned n);

/*
 * The name of the group that `id' is of, one number for all that are one
 * device; or `id' itself, which is alone.
 */
uint16_t iommu_groups_name(const struct iommu_groups *g, uint16_t id);

/*
 * The ids of that group, from *ids on, and how many -- or `id' itself, one.
 * Zero when they are of a group and are not all known: there were more than
 * fit, and an entry left out would be a way round the group's domain.
 */
unsigned iommu_groups_ids(const struct iommu_groups *g, const uint16_t *id,
			  const uint16_t **ids);

/* This machine's, read when its tables are; and the name in it of `bdf''s. */
const struct iommu_groups *iommu_groups(void);
uint16_t iommu_group_of(uint16_t bdf);

/*
 * All of it on a literal configuration space and literal alias entries.
 * Non-zero when every case is right.
 */
int iommu_groups_check(unsigned *ran, unsigned *wrong);

#endif	/* _X86_64_CPU_IOMMU_GROUP_H_ */
