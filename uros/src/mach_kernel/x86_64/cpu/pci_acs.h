/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	pci_acs.h — which devices can reach each other without an IOMMU seeing
 *	it, and what keeps the others from it (#1181).
 *
 *	🔴 AN IOMMU CONFINES THE REQUESTS THAT REACH IT.  A switch sends a
 *	request for an address behind one of its own ports straight there, and
 *	a device of several functions may do the same among them.  So a device
 *	in a domain of its own could still read and write a neighbour's
 *	registers, by their physical addresses.
 *
 *	Access Control Services turn such a request up, towards the root
 *	complex, where an engine translates it like any other.  A port or a
 *	function that has them says so in an extended capability, and none is on
 *	until software turns it on (PCI-SIG, ECN of 11 October 2006 to the PCI
 *	Express Base Specification, §6.11 and §7.16: "the ECN" below).
 *
 *	What stays in the root complex needs none: an engine there translates
 *	first and only then looks at whose address it is (VT-d Rev 5.20 §3.17),
 *	and each of its own devices may be given a domain by itself (§3.12.4).
 *	On AMD the IOMMU takes every request that comes from below it (48882
 *	Rev 3.11 §2.1).
 */

#ifndef	_X86_64_CPU_PCI_ACS_H_
#define	_X86_64_CPU_PCI_ACS_H_

#include <stdint.h>

#include <cpu/pci_tree.h>

/* One dword of configuration space written, on segment 0. */
typedef void (*pci_acs_write_fn)(uint8_t bus, uint8_t dev, uint8_t func,
				 uint16_t reg, uint32_t value, void *arg);

/* What one function says of itself. */
struct pci_acs {
	uint16_t	at;		/* the capability, or 0: it has none  */
	uint16_t	offers;		/* PCI_ACS_*, what it can do          */
	uint16_t	on;		/* PCI_ACS_*, what it is set to do    */
};

/* What turning them on found and left. */
struct pci_acs_count {
	unsigned	have;		/* functions with the capability      */
	unsigned	refused;	/* and those not left as asked        */
	unsigned	ports;		/* ports a device is below            */
	unsigned	unvalidated;	/* and those that pass on any id      */
	unsigned	joined;		/* buses with a set on them, below    */
};

struct pci_acs pci_acs_of(pci_tree_read_fn read, void *arg, uint16_t bdf);

/*
 * Turn on, in every function that has them, the four that keep devices apart,
 * and turn off the two that would let a request go straight across all the
 * same; what else is on stays.  Each is read back.
 *
 * And write into `joined' which buses hold functions that nothing keeps apart:
 * zero for a bus whose functions are kept from one another and from the rest,
 * or else a number that every bus of one such set has.  The buses that a root
 * complex starts from are zero.
 */
void pci_acs_turn_on(pci_tree_read_fn read, pci_acs_write_fn write, void *arg,
		     const struct pci_above above[PCI_TREE_BUSES],
		     uint8_t joined[PCI_TREE_BUSES], struct pci_acs_count *n);

/* The same of this machine, once translation is on. */
void pci_acs_enable(struct pci_acs_count *n);

/*
 * Of this machine: whether a request of one of two functions to the other's
 * registers comes to an engine.  Non-zero, too, while pci_acs_enable() has not
 * been called: no engine translates, and nothing was promised.
 */
int pci_acs_apart(uint16_t a, uint16_t b);

/* Of this machine: the set the functions of `bus' are in, or zero. */
unsigned pci_acs_set(uint8_t bus);

/*
 * Of this machine: whether what is below the port `bdf' may send under an id
 * that is not from below it, because the port cannot check, or does not.
 */
int pci_acs_passes_any_id(uint16_t bdf);

/*
 * All of it on two literal configuration spaces.  Non-zero when every case is
 * right.
 */
int pci_acs_check(unsigned *ran, unsigned *wrong);

#endif	/* _X86_64_CPU_PCI_ACS_H_ */
