/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The I/O APIC: where device interrupts come in (#409).
 *
 * ── Why not the 8259 ──────────────────────────────────────────────────
 *
 * The legacy controller is one device with one mask for the whole machine,
 * and interrupt priority is per processor. So a processor sitting at a high
 * priority masks device interrupts for everybody — which is not a theory: it
 * is what starved the disk on i386 and hung the boot in #304. The I/O APIC
 * delivers to a *vector*, and each processor masks vectors for itself
 * through its own local APIC, so the coupling does not exist.
 *
 * The 8259 is already remapped and masked before any of this runs
 * (<cpu/pic.h>), which makes it a control rather than a competitor: with it
 * silent, an interrupt arriving on a vector this file programmed cannot have
 * come from anywhere else.
 *
 * ── The registers are behind a window ─────────────────────────────────
 *
 * Only two addresses are mapped. One selects a register by number and the
 * other reads or writes whichever is selected, so every access is two stores
 * or a store and a load, and none of them is atomic with respect to another
 * processor doing the same thing. This said the lock could wait, because
 * only the boot processor programmed pins, before the others were started;
 * that stopped being true when user-level drivers could claim a line (#457),
 * and the window is now taken in turns -- see ioapic.c (#593).
 *
 * ── ⚠️ The trap that #381 already paid for ────────────────────────────
 *
 * The I/O APIC does not latch an edge that arrives while the pin is masked.
 * The 8259 did — it held the front in its interrupt request register and
 * delivered it on unmask — so code that masks a line per event, which was
 * safe there, loses interrupts here. A device that goes on asserting
 * afterwards (a 16550 with a full receive FIFO) then never fires again.
 *
 * Level-triggered lines are safe to mask that way, because the line is still
 * asserted when it is unmasked and the interrupt simply happens again. So
 * the trigger mode is not decoration and has to come from the firmware,
 * which is what the overrides in <cpu/acpi.h> carry.
 */

#ifndef _X86_64_CPU_IOAPIC_H_
#define _X86_64_CPU_IOAPIC_H_

#include <stdint.h>

/*
 * Where the legacy lines land in the vector space: pin n on vector 0x40+n.
 *
 * Above the architectural exceptions and well below the vectors the kernel
 * keeps for itself, and the same base i386 chose (#311) — not from habit,
 * but because the number is arbitrary and two architectures picking the same
 * arbitrary number is one fewer thing to remember.
 */
#define IOAPIC_ISA_VECTOR_BASE	0x40

/*
 * Map the first I/O APIC the firmware described and put every one of its
 * pins in a known state — masked.
 *
 * Masked rather than left alone, because the firmware does not hand over a
 * blank controller: it has been routing interrupts for its own purposes up
 * to this moment, and a pin it left enabled delivers to a vector this kernel
 * never chose. That arrives as an unclaimed interrupt at best.
 *
 * Returns zero if the firmware described no controller, in which case
 * nothing else here may be called.
 */
int ioapic_init(void);

/* Whether a controller was found and mapped. */
int ioapic_present(void);

/* Its identity and how many pins it has, as the controller itself reports. */
uint32_t ioapic_id(void);
uint32_t ioapic_version(void);
unsigned ioapic_pin_count(void);

/*
 * Point one pin at one vector on one processor, and unmask it.
 *
 * `flags` is the MADT encoding — see ACPI_TRIGGER_* and ACPI_POLARITY_* in
 * <cpu/acpi.h> — because that is where the answer comes from and translating
 * it at the call site would mean every caller translating it the same way.
 * Zero in either field means the ISA default, which is edge triggered and
 * active high.
 *
 * Physical destination: the interrupt goes to exactly one processor, named
 * by its APIC id. Broadcast and lowest-priority delivery both exist and
 * neither is wanted yet — one because an interrupt handled twice is worse
 * than one handled slowly, the other because it hands the choice to the
 * hardware before there is a scheduler with an opinion.
 */
int ioapic_route(uint32_t gsi, uint8_t vector, uint32_t apic_id,
		 uint16_t flags);

/*
 * ⚠️ #684: it answers.  1 routed; 0 when interrupts are remapped and the pin's
 * entry could not be written -- the pin left masked and nothing of it written,
 * for the caller to refuse what it was asked.  It panicked.
 */

/*
 * Mask and unmask one pin.
 *
 * ⚠️ Read the note above before masking an edge-triggered line per event.
 * The controller does not hold the front while the pin is masked, and the
 * interrupt is gone rather than deferred.
 */
void ioapic_mask(uint32_t gsi);
void ioapic_unmask(uint32_t gsi);

/* Whether a pin is currently masked, so the state can be checked and not
 * merely assumed to be what it was last set to. */
int ioapic_is_masked(uint32_t gsi);

/*
 * Whether this controller owns a pin, by its global number -- the question to
 * ask before routing one.  Its range starts where the MADT says, which is not
 * always zero: on a board whose first I/O APIC starts at GSI 24, a pin count
 * says nothing about ISA 4, and every function above that takes a GSI panics
 * on one it does not own (#598's C12).
 */
int ioapic_owns(uint32_t gsi);

/*
 * A redirection entry's destination word for a processor, or no: an APIC id
 * above LAPIC_XAPIC_ID_MAX names no single processor there -- past eight bits
 * it would be cut (#598's C16), and 255 is the broadcast (#659) -- and is
 * refused.  ioapic_route() panics on one, unless interrupts are remapped to
 * 32-bit ids, where the destination is the remapping entry's (#659); a caller
 * that can refuse asks first.
 */
int ioapic_rte_destination(uint32_t apic_id, uint32_t *high);

/*
 * #598 point 3: tell the controller directly that the interrupt on `vector'
 * was handled, which clears Remote IRR on the level pins carrying it -- for
 * when the processor's broadcast EOI does not come, or does not match.  The
 * register is version 0x20's; on an older controller this does nothing, and
 * ioapic_direct_eoi() says so.
 */
int ioapic_direct_eoi(void);
void ioapic_eoi(uint8_t vector);

/*
 * #599: for the -Y test (ioapic_race_test.c), and #598: remapping asks it of
 * every pin before turning remapping on.  A pin is "untouched" when its low
 * half is still what ioapic_init() wrote -- masked, no vector -- which no
 * routed pin is.  ioapic_set_vector() changes the vector by the same
 * read-modify-write that masks and unmasks; the low half is put back with
 * ioapic_set_low_half().
 */
int ioapic_pin_untouched(uint32_t gsi);
uint32_t ioapic_low_half(uint32_t gsi);
void ioapic_set_low_half(uint32_t gsi, uint32_t low);
void ioapic_set_vector(uint32_t gsi, uint8_t vector);
uint32_t ioapic_first_gsi(void);

/*
 * #598's C12: for ioapic_selftest() only.  Moves where this controller's pins
 * begin and answers where they began, so the boot can ask a claim below them
 * as a board starting at GSI 24 would -- and puts it back at once.
 */
uint32_t ioapic_set_first_gsi(uint32_t gsi);

/*
 * ── 🔴 A PIN HAS ONE OWNER, AND IT IS ASKED BY THE PIN (#600) ─────────
 *
 * Several ISA lines can arrive on one pin.  A PC's MADT sends ISA 0 to GSI 2
 * and says nothing about ISA 2, which therefore arrives on GSI 2 as well
 * (acpi_irq_to_gsi() is the identity where there is no override).  The HPET's
 * LegacyReplacement puts every processor's tick on ISA 0's pin (#593), and
 * device_md_irq_register() used to refuse it by the line's NUMBER, 0 and 8 --
 * so a task holding the master port registered line 2, took the tick's pin by
 * its own number, and stopped every clock in the machine.
 *
 * So the owner is recorded here, against the pin, and only the owner routes,
 * masks, unmasks or releases it.  Each function below asks and acts in one turn
 * under this file's claim lock, so no claim can land between another's question
 * and its route.  A pin nobody claimed is left to whoever routes it: the boot's
 * self-tests route theirs by hand, before any claim is made.
 */
#define IOAPIC_OWNER_NONE	0u
#define IOAPIC_OWNER_CLOCK	1u		/* LegacyReplacement, the backstop */
#define IOAPIC_OWNER_LINE(n)	(2u + (n))	/* ISA line n, device_md_irq_register() */
#define IOAPIC_OWNER_UNROUTED	0xFFu		/* #684: in *holder alone -- nobody
						   holds it, and routing it was refused */

/* Who holds a pin: IOAPIC_OWNER_NONE for a pin nobody claimed or not this
 * controller's. */
unsigned ioapic_owner(uint32_t gsi);

/*
 * Claim a pin for `owner' and route it, as ioapic_route() does -- or refuse,
 * touching nothing, when another owner holds it, and say which in *holder.  A
 * pin this controller does not own is refused with *holder NONE, and one whose
 * routing ioapic_route() refused with *holder UNROUTED, the claim undone (#684).
 */
int ioapic_claim_route(uint32_t gsi, unsigned owner, uint8_t vector,
		       uint32_t apic_id, uint16_t flags, unsigned *holder);

/*
 * Take a pin whoever holds it, and answer who did: for the clock, which has to
 * run (hpet_event.c says so when a line had it).  Routes nothing.
 */
unsigned ioapic_take(uint32_t gsi, unsigned owner);

/* Mask, unmask, or mask and give back a pin -- each only if `owner' holds it,
 * and nothing otherwise. */
void ioapic_mask_owned(uint32_t gsi, unsigned owner);
void ioapic_unmask_owned(uint32_t gsi, unsigned owner);
void ioapic_release(uint32_t gsi, unsigned owner);

/*
 * #857: a level line held back by a raised level.  The deferral masks its pin
 * before the acknowledgement, so that the broadcast EOI does not deliver it
 * again at once, and the replay gives the pin back after the handler -- unless
 * the owner masked it meanwhile, for its own flow control, in which case it
 * stays masked until the owner's unmask.  An owner's unmask while a deferral
 * holds the pin leaves it masked for the replay to open.  Each answers whether
 * it acted: masked, and opened.
 */
int ioapic_defer_mask_owned(uint32_t gsi, unsigned owner);
int ioapic_replay_unmask_owned(uint32_t gsi, unsigned owner);

#endif	/* _X86_64_CPU_IOAPIC_H_ */
