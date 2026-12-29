/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	pci_tree.h — which bridge each PCI bus is behind, and what requester id
 *	a function's transactions carry when they reach the root complex (#610).
 *
 *	🔑 AN ENGINE POLICES A REQUESTER ID, NOT A FUNCTION.  It finds its tables
 *	by the bus, device and function a request carries, and behind a bridge
 *	those need not be the sender's: a conventional PCI bridge forwards what
 *	comes from behind it under its own id, and a PCI Express to PCI bridge
 *	may put its secondary bus number, device 0 and function 0 in place of the
 *	sender's (VT-d Rev 5.20 §3.12.1 and §3.12.2).  Whatever is behind either
 *	shares one id, and a domain given to one function there under its own
 *	numbers is a domain its DMA does not go through.
 *
 *	A PCI Express port, a root complex's or a switch's, passes the id on as
 *	it is.
 */

#ifndef	_X86_64_CPU_PCI_TREE_H_
#define	_X86_64_CPU_PCI_TREE_H_

#include <stdint.h>

#define	PCI_TREE_BUSES	256u

/* What is above a bus, by what it does to the ids that cross it. */
enum pci_above_kind {
	PCI_ABOVE_NONE = 0,	/* a root bus, or no bus at all             */
	PCI_ABOVE_PORT,		/* a PCI Express port: they cross as they are */
	PCI_ABOVE_BRIDGE,	/* a conventional bridge: its own instead   */
	PCI_ABOVE_PCIE_TO_PCI	/* PCI Express to PCI or PCI-X: its secondary
				   bus, device 0, function 0, or the sender's */
};

struct pci_above {
	uint8_t		kind;		/* enum pci_above_kind             */
	uint8_t		last;		/* the last bus behind the bridge  */
	uint16_t	bridge;		/* its bus, device and function    */
};

/*
 * One dword of configuration space, as pci_cfg_read() gives it on segment 0:
 * all ones where no function answers.
 */
typedef uint32_t (*pci_tree_read_fn)(uint8_t bus, uint8_t dev, uint8_t func,
				     uint16_t reg, void *arg);

/*
 * What a function's PCI Express capability says it is, a PCI_EXP_TYPE_*, or
 * PCI_TREE_NOT_EXPRESS where it has none.
 */
#define	PCI_TREE_NOT_EXPRESS	0xFFu
unsigned pci_tree_express_type(pci_tree_read_fn read, void *arg, uint8_t bus,
			       uint8_t dev, uint8_t func);

/*
 * Read the bridges out of configuration space, all 256 buses of it, into what
 * is above each bus.  Function 0 of every device is asked for, and the other
 * seven where it answers: some 8200 reads, once a boot, on a machine with an
 * IOMMU.
 *
 * ⚠️ As firmware left them.  Nothing in this system numbers a bus, and a bridge
 * nobody numbered has nothing behind it that answers.
 */
void pci_tree_walk(pci_tree_read_fn read, void *arg,
		   struct pci_above above[PCI_TREE_BUSES]);

/* This machine's, read at the first call, which the boot makes. */
const struct pci_above *pci_tree(void);

/*
 * Whether there may be a function on this bus: a bridge leads to it, or a
 * function 0 answers there.  Then all 256 of its numbers are to be asked, and
 * not those alone that a header says a device has.
 */
int pci_tree_answers(pci_tree_read_fn read, void *arg,
		     const struct pci_above above[PCI_TREE_BUSES], uint8_t bus);

/*
 * The buses behind the bridge `bdf', first to last.  Zero when nothing is
 * behind it, or it is no bridge.
 */
int pci_tree_behind(const struct pci_above above[PCI_TREE_BUSES], uint16_t bdf,
		    uint8_t *first, uint8_t *last);

/*
 * One of a bridge's two windows of memory, the one for what may be prefetched
 * or the other: its first address and its last.  Zero when it is closed.
 */
int pci_tree_window(pci_tree_read_fn read, void *arg, uint16_t bridge,
		    int prefetched, uint64_t *first, uint64_t *last);

/* The same of a bridge of this machine's. */
int pci_window(uint16_t bridge, int prefetched, uint64_t *first,
	       uint64_t *last);

/*
 * #1109: the functions that what the processors write at `addr' passes, from
 * the root bus down: the bridges that have it in a window, and last the device
 * that has it in a region.  Each of them decodes memory now, and one that has
 * its decoding switched off takes the address off the bus.  How many they are,
 * or zero when no device that answers has it in a region.
 *
 * ⚠️ A region says where it begins and not where it ends, which is measured
 * with the decoding switched off.  But it begins at a multiple of its size, so
 * it is no longer than the lowest bit set in its base; and regions do not
 * overlap, so of two that may have the address on one bus, the one that begins
 * nearer below it does.
 */
#define	PCI_PATH_MAX	32u
unsigned pci_tree_path(pci_tree_read_fn read, void *arg, uint64_t addr,
		       uint16_t path[PCI_PATH_MAX]);

/* The same on this machine. */
unsigned pci_path(uint64_t addr, uint16_t path[PCI_PATH_MAX]);

/*
 * Whether `bdf' shares its requester id: PCI_ABOVE_NONE when what it sends
 * carries its own numbers and nothing else's does, or else the kind of the
 * bridge that makes it not so, and in *as the id its transactions may carry.
 * A conventional bridge shares its own id with all that is behind it.
 */
enum pci_above_kind pci_tree_shares_id(const struct pci_above above[PCI_TREE_BUSES],
				       uint16_t bdf, uint16_t *as);

/*
 * The walk, the two answers and the windows, on a literal configuration space:
 * ports, a switch, a PCI Express to PCI bridge with a conventional one behind
 * it, a conventional one on the root bus, one nobody numbered.  And the ways to
 * an address, on another (#1109).  Non-zero when every case is right.
 */
int pci_tree_check(unsigned *ran, unsigned *wrong);

/* That space's reader, and its bridges in `above', for a check of what is made
 * of a tree (#1179). */
pci_tree_read_fn pci_tree_literal(struct pci_above above[PCI_TREE_BUSES]);

#endif	/* _X86_64_CPU_PCI_TREE_H_ */
