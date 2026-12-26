/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.
 */

/*
 *	device/pci.h — the PCI configuration header, said once (#427).
 *
 *	It was said four times: in hal_server's pci_scan.c, in ahci.h, again in
 *	ahci_module.c beside the header that already had it, and in
 *	virtio_module.c.  Four copies of a layout that is fixed by a standard is
 *	not four risks of disagreement -- they agreed -- it is four places to
 *	look when the fifth reader wants to know what bit 3 of a BAR means, and
 *	nowhere that says it.
 *
 *	🔑 Only what the standard fixes lives here.  A driver's own registers are
 *	its own business and stay in its own header: this is the part every
 *	device answers the same way because the bus says so.
 */

#ifndef	_DEVICE_PCI_H_
#define	_DEVICE_PCI_H_

/*
 * How much configuration space a function has: 256 bytes, all that the two
 * ports can name, and 4096 where it is reached as memory, which PCI Express
 * keeps its extended capabilities in (#1181).
 */
#define	PCI_CFG_BYTES		0x100u
#define	PCI_CFG_BYTES_EXPRESS	0x1000u

/*
 * ── Configuration-space offsets ──────────────────────────────────────
 *
 * Type 0 header (an ordinary device; a bridge is type 1 and differs from
 * 0x10 on, which is why the BAR count below is not six for everything).
 */
#define	PCI_VENDOR_ID		0x00
#define	PCI_DEVICE_ID		0x02
#define	PCI_COMMAND		0x04
#define	PCI_STATUS		0x06
#define	PCI_CLASS_REV		0x08
#define	PCI_HEADER_TYPE		0x0E
#define	PCI_BAR0		0x10

/*
 * ⚠️ 0x0E is a BYTE offset and configuration space is reached a dword at a
 * time, so the header type arrives in the third byte of the dword at 0x0C.
 * Named here rather than shifted at the call site: an off-by-one-byte shift
 * reads the latency timer, which is a small number and looks like a type.
 */
#define	PCI_HDR_DWORD		0x0C
#define	PCI_HEADER_TYPE_OF(d)	(((d) >> 16) & 0xFFu)

#define	PCI_BAR(n)		(PCI_BAR0 + (n) * 4u)
#define	PCI_INTERRUPT_LINE	0x3C

/* The BAR slots a type 0 header has.  SLOTS, not regions -- see below. */
#define	PCI_NUM_BAR_SLOTS	6

/*
 * ── What kind of header this is, and how many BAR slots that leaves ──
 *
 * 🔴 A BRIDGE HAS TWO, AND THE FOUR AFTER THEM ARE NOT BARs.  From 0x18 on, a
 * type 1 header holds the primary, secondary and subordinate bus numbers and
 * the I/O and memory windows the bridge forwards -- so a reader that assumes
 * six decodes a bus topology as if it were addresses, and a WRITER that
 * assumes six reprograms the windows every device behind the bridge is reached
 * through.
 *
 * ⚠️ Which is the difference between this being untidy and being dangerous.
 * Reading six slots on a bridge produced regions nobody used; measuring six
 * writes all ones into them.  The count has to come from the header type
 * before anything touches a slot.
 *
 * Bit 7 of the byte is not part of the type: it says the device has other
 * functions, which is a different question and is asked elsewhere.
 */
#define	PCI_HEADER_TYPE_MASK	0x7Fu
#define	PCI_HEADER_MULTIFUNC	0x80u

#define	PCI_HEADER_TYPE_NORMAL	0x00u	/* an ordinary device: six slots */
#define	PCI_HEADER_TYPE_BRIDGE	0x01u	/* PCI-to-PCI: two, then the windows */
#define	PCI_HEADER_TYPE_CARDBUS	0x02u	/* one, and a layout of its own */

#define	PCI_NUM_BAR_SLOTS_BRIDGE	2

/*
 * A type 1 header's bus numbers, one dword: the bus the bridge is on in the
 * low byte, then the first bus behind it, its secondary, and the last, its
 * subordinate.  Firmware writes them; a secondary of zero is a bridge nobody
 * numbered, and nothing behind it answers (#610).
 */
#define	PCI_BUS_NUMBERS		0x18
#define	PCI_SECONDARY_OF(d)	(((d) >> 8) & 0xFFu)
#define	PCI_SUBORDINATE_OF(d)	(((d) >> 16) & 0xFFu)

/*
 * And its two windows of memory: what it sends down, and so does not send up
 * when it comes from below (#1181).  One dword each, whole megabytes: the base in
 * the low half and the limit in the high one, bits 31:20 of the address in bits
 * 15:4.  The second is for what may be prefetched, and where its low four bits
 * say so it has 64, with the upper halves in the two dwords after it.
 */
#define	PCI_BRIDGE_MEMORY		0x20
#define	PCI_BRIDGE_PREFETCHED		0x24
#define	PCI_BRIDGE_PREFETCHED_BASE_HI	0x28
#define	PCI_BRIDGE_PREFETCHED_LIMIT_HI	0x2C
#define	PCI_WINDOW_BASE_OF(d)		(((d) & 0xFFF0u) << 16)
#define	PCI_WINDOW_LIMIT_OF(d)		(((d) & 0xFFF00000u) | 0xFFFFFu)
#define	PCI_WINDOW_IS_64(d)		(((d) & 0xFu) == 1u)

/* ── The command register ─────────────────────────────────────────── */
#define	PCI_CMD_IO_ENABLE	(1u << 0)
#define	PCI_CMD_MEM_ENABLE	(1u << 1)
#define	PCI_CMD_BUS_MASTER	(1u << 2)
#define	PCI_CMD_INTX_DISABLE	(1u << 10)	/* the function's INTx held low */

/*
 * ── What a base address register says about itself ───────────────────
 *
 * 🔑 The two encodings do not share a layout, and reading one as the other is
 * the defect this file exists to make hard:
 *
 *   memory BAR   bit 0 = 0.  Bits 2:1 are the TYPE, and 0b10 means the
 *                address is 64 bits wide and its upper half is in the NEXT
 *                slot.  Bit 3 is prefetchable.  The address is bits 31:4.
 *
 *   I/O BAR      bit 0 = 1.  Bits 2:1 are not a type at all -- bit 1 is
 *                reserved -- and an I/O BAR is never 64-bit.  The address is
 *                bits 31:2.
 *
 * ⚠️ So the mask depends on which one it is, and the type field means nothing
 * until bit 0 has been read.  virtio_module.c gets this right today for the
 * only reason that counts: it checks `bar0 & 1' before masking with ~3.
 */
#define	PCI_BAR_SPACE_IO	0x1u	/* bit 0: 1 = I/O, 0 = memory */

#define	PCI_BAR_MEM_TYPE_MASK	0x6u	/* bits 2:1, memory BARs only */
#define	PCI_BAR_MEM_TYPE_32	0x0u
#define	PCI_BAR_MEM_TYPE_64	0x4u	/* the upper half is the next slot */

#define	PCI_BAR_MEM_PREFETCH	0x8u	/* bit 3, memory BARs only */

#define	PCI_BAR_MEM_ADDR_MASK	0xFFFFFFF0u
#define	PCI_BAR_IO_ADDR_MASK	0xFFFFFFFCu

/*
 * ── Class codes, as PCI_CLASS_REV carries them ───────────────────────
 *
 * The register is (class << 24) | (subclass << 16) | (progif << 8) | rev.
 */
#define	PCI_CLASS_OF(class_rev)		(((class_rev) >> 24) & 0xFFu)
#define	PCI_SUBCLASS_OF(class_rev)	(((class_rev) >> 16) & 0xFFu)
#define	PCI_PROGIF_OF(class_rev)	(((class_rev) >> 8) & 0xFFu)

#define	PCI_CLASS_STORAGE	0x01
#define	PCI_CLASS_DISPLAY	0x03
#define	PCI_CLASS_SYSTEM	0x08	/* a system peripheral, by base class */
#define	PCI_SUBCLASS_IOMMU	0x06	/* and the one that polices DMA       */

/*
 * 🔑 A device that says it IS memory.  Class 5 subclass 0 is a RAM controller,
 * and the distinction matters to anything deciding whether a region may be
 * WRITTEN to: the prefetchable bit is not that answer, because a device is free
 * to mark a register aperture prefetchable and QEMU's virtio does exactly that.
 * What the device declares itself to be is the answer.
 */
#define	PCI_CLASS_MEMORY	0x05
#define	PCI_SUBCLASS_RAM	0x00
#define	PCI_SUBCLASS_SATA	0x06
#define	PCI_PROGIF_AHCI		0x01

/*
 * ── The capability list ──────────────────────────────────────────────
 *
 * A singly linked list inside configuration space: PCI_CAP_POINTER holds the
 * offset of the first capability, each capability's first byte is its id and
 * its second is the offset of the next, and zero ends it.
 *
 * ⚠️ The list is only there if PCI_STATUS says so.  A device without the
 * capability-list bit has whatever the vendor left at 0x34, and following it
 * walks arbitrary bytes of that device's own configuration space -- which
 * reads as a capability of some id and is not one.
 *
 * ⚠️ And the offsets are DEVICE-relative and byte-granular, while the two
 * mechanisms that reach configuration space both read dwords.  A capability
 * at 0x52 is in the dword at 0x50, shifted.
 */
#define	PCI_STATUS_CAP_LIST	(1u << 4)	/* in PCI_STATUS */
#define	PCI_CAP_POINTER		0x34

#define	PCI_CAP_ID_MSI		0x05
#define	PCI_CAP_ID_EXP		0x10
#define	PCI_CAP_ID_MSIX		0x11

/*
 * PCI Express: a function without the capability is a conventional one.  The
 * half-word after its id and next pointer says in bits 7:4 what the function
 * is, and what a bridge is decides whose requester id the transactions from
 * behind it carry (#610).
 */
#define	PCI_EXP_TYPE_OF(d)	(((d) >> 20) & 0xFu)	/* its first dword */
#define	PCI_EXP_TYPE_ROOT_PORT	0x4u
#define	PCI_EXP_TYPE_UPSTREAM	0x5u	/* a switch's port toward the root */
#define	PCI_EXP_TYPE_DOWNSTREAM	0x6u	/* and one away from it            */
#define	PCI_EXP_TYPE_TO_PCI	0x7u	/* PCI Express to PCI or PCI-X     */
#define	PCI_EXP_DEVICE_CONTROL	0x08	/* and Device Status above it      */
#define	PCI_EXP_STATUS_PENDING	0x20u	/* a read of its has no answer yet */

/*
 * PCI Express's own list of capabilities, from 0x100 up, past what the two
 * ports reach (#1181).  One dword heads each: the id in bits 15:0, a version in
 * 19:16 and the next one's offset in 31:20, zero in the last.
 */
#define	PCI_EXT_CAP_FIRST	0x100u
#define	PCI_EXT_CAP_ID_OF(d)	((d) & 0xFFFFu)
#define	PCI_EXT_CAP_NEXT_OF(d)	(((d) >> 20) & 0xFFCu)

/*
 * Access Control Services: what a port or a function does with a request that
 * is for one beside it (#1181).  The dword after the head has what it can do in
 * its low half, and what it is set to do, the same bits, in its high one
 * (PCI-SIG, ECN of 11 October 2006, 7.16.2 and 7.16.3).
 */
#define	PCI_EXT_CAP_ID_ACS	0x000Du
#define	PCI_ACS_REGS		0x04	/* that dword, from the capability  */
#define	PCI_ACS_SOURCE		0x01u	/* V: an id not from below: refused */
#define	PCI_ACS_TRANSLATED	0x02u	/* B: "already translated": refused */
#define	PCI_ACS_REDIRECT	0x04u	/* R: a request for a peer goes up  */
#define	PCI_ACS_COMPLETION	0x08u	/* C: and a completion              */
#define	PCI_ACS_FORWARD		0x10u	/* U: and what was turned up below  */
#define	PCI_ACS_EGRESS		0x20u	/* E: a vector says which go across */
#define	PCI_ACS_DIRECT		0x40u	/* T: one "already translated" does */
#define	PCI_ACS_MASK		0x7Fu

/*
 * ── MSI-X ────────────────────────────────────────────────────────────
 *
 * 🔑 An interrupt that is not a wire.  The device is told an address and a
 * value, and it raises its interrupt by WRITING that value to that address --
 * so there is no pin, no routing table in the firmware's AML to interpret,
 * and no sixteen-line ceiling.  Which is why this is the answer to a PCI
 * device on a Q35 arriving on a global system interrupt of 16 or above.
 *
 * ⚠️ And it is why an MSI-X table a driver could write is the same hole as a
 * DMA engine a driver could aim (#432/#511): the address is an ordinary
 * memory address as far as the device is concerned.
 *
 * The capability itself is small -- a control word and two BAR references.
 * The table it points at is in one of the device's own BARs, which is what
 * `BIR' selects.
 */
#define	PCI_MSIX_CONTROL	0x02	/* 16 bits, from the capability */
#define	PCI_MSIX_TABLE		0x04	/* BIR in bits 2:0, offset above */
#define	PCI_MSIX_PBA		0x08	/* same shape, the pending array */

#define	PCI_MSIX_CTL_TABLE_SIZE	0x07FFu	/* entries MINUS ONE, per the spec */
#define	PCI_MSIX_CTL_FUNC_MASK	0x4000u	/* mask every vector, whatever the
					 * per-entry bits say */
#define	PCI_MSIX_CTL_ENABLE	0x8000u

#define	PCI_MSIX_BIR_MASK	0x7u
#define	PCI_MSIX_OFFSET_MASK	0xFFFFFFF8u

/*
 * One table entry, and the layout is the standard's rather than ours.
 *
 * ⚠️ `vector_control' bit 0 is a MASK, so a freshly reset entry is masked and
 * an entry is armed by CLEARING a bit rather than setting one.
 */
#define	PCI_MSIX_ENTRY_SIZE	16
#define	PCI_MSIX_ENTRY_ADDR_LO	0x0
#define	PCI_MSIX_ENTRY_ADDR_HI	0x4
#define	PCI_MSIX_ENTRY_DATA	0x8
#define	PCI_MSIX_ENTRY_CTL	0xC
#define	PCI_MSIX_ENTRY_MASKED	0x1u

/*
 * #977: MSI's capability, the one without a table: the message is in
 * configuration space itself, and one enable bit is all the masking a
 * function without per-vector masking has.
 *
 * As Serial ATA AHCI 1.3.1 lays it out, §2.3 (pages 12-13), an HBA's
 * implementation of it: the PCI specification is not on our machines, and
 * PCI-SIG gives it to its members.  Where the data sits moves with the
 * 64-bit bit, since the upper half of the address takes its place.
 */
#define	PCI_MSI_CONTROL		0x02	/* MC, 16 bits, from the capability */
#define	PCI_MSI_ADDR		0x04	/* MA, the low 32 bits, dword aligned */
#define	PCI_MSI_ADDR_HI		0x08	/* MUA, with PCI_MSI_CTL_64BIT only */
#define	PCI_MSI_DATA_32		0x08	/* MD, 16 bits, without it */
#define	PCI_MSI_DATA_64		0x0C	/* MD, 16 bits, with it */

#define	PCI_MSI_CTL_ENABLE	0x0001u	/* MSIE: messages, and not the pin */
#define	PCI_MSI_CTL_MMC		0x000Eu	/* messages it can ask for, as log2 */
#define	PCI_MSI_CTL_MME		0x0070u	/* messages enabled, as log2: 0 = one */
#define	PCI_MSI_CTL_64BIT	0x0080u	/* C64: it can write a 64-bit address */

#endif	/* _DEVICE_PCI_H_ */
