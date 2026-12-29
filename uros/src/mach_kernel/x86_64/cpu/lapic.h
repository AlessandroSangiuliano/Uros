/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Local APIC (#438).
 *
 * Each processor has one, all of them behind the same physical address —
 * so a CPU reading the local APIC reads *its own*, and the same instruction
 * gives a different answer on each.  That property is what makes it usable
 * as identity, and it is also what makes it the only way one CPU can wake
 * another.
 */

#ifndef _X86_64_CPU_LAPIC_H_
#define _X86_64_CPU_LAPIC_H_

#include <stdint.h>

/*
 * Map the registers and take note of where they are.
 *
 * The base comes from the MSR rather than the MADT, deliberately: the MADT
 * says where the firmware put it, the MSR says where it is now, and they
 * differ on any machine where it has been relocated.  The MADT value is
 * still worth having as a cross-check, which is why the caller passes it.
 *
 * #659: in an x2APIC mode the firmware left on there is nothing to map --
 * the registers are MSRs -- so neither the mapping nor the cross-check is
 * done, and the mode is kept.
 */
void lapic_init(uint64_t madt_base);

/*
 * xAPIC or x2APIC mode, and how it came to be (#659).  lapic_init() keeps an
 * x2APIC mode the firmware left on; lapic_plan_mode() is the one decision,
 * made on the boot processor once the DMAR has been read and before any
 * remapping engine is written, since the mode is part of what an engine is
 * given; lapic_x2apic_planned() is what it decided.  lapic_choose_mode() makes
 * the switch the plan says -- except on bare metal where remapping did not
 * come on with entries for 32-bit ids, when it stays in xAPIC mode and says so
 * -- and every processor runs the mode it settles on (lapic_mode_here(),
 * lapic_enable()).  The boot says which.  "-2" below is also the MADT listing
 * an id xAPIC mode cannot name (above LAPIC_XAPIC_ID_MAX) with nobody asking,
 * lapic_x2apic_needed() -- zero otherwise.
 */
enum lapic_mode {
	LAPIC_MODE_XAPIC,			/* not asked, or nothing to keep */
	LAPIC_MODE_X2APIC_KEPT,			/* the firmware left it on */
	LAPIC_MODE_X2APIC_KEPT_OPTED_OUT,	/* ...and its DMAR asks for none */
	LAPIC_MODE_X2APIC_TURNED_ON,		/* -2, under a hypervisor */
	LAPIC_MODE_X2APIC_ABSENT,		/* -2, and CPUID offers none */
	LAPIC_MODE_X2APIC_OPTED_OUT,		/* -2, and the DMAR asks for none */
	LAPIC_MODE_X2APIC_NOT_ON_METAL,		/* -2 on bare metal, no remapping
						   to 32-bit ids */
	LAPIC_MODE_X2APIC_TURNED_ON_REMAPPED	/* -2, remapped to 32-bit ids */
};
void		lapic_plan_mode(void);
int		lapic_x2apic_planned(void);
uint32_t	lapic_x2apic_needed(void);
void		lapic_choose_mode(void);
enum lapic_mode	lapic_mode(void);
int		lapic_x2apic(void);

/*
 * #659: whether interrupt remapping may come on only with entries for 32-bit
 * ids: the local APIC is in x2APIC mode already, and the machine is bare
 * metal, where the SDM has remapping with EIME come first (13.12.7).
 */
int		lapic_remapping_needs_x2apic_entries(void);

/*
 * 🔴 THE HIGHEST APIC ID AN EIGHT-BIT DESTINATION NAMES ONE PROCESSOR BY (#659).
 *
 * FEH, not FFH: in physical destination mode FFH is every processor -- "either
 * a single destination (local APIC IDs 00H through FEH) or a broadcast to all
 * APICs (the APIC ID is FFH)" (SDM Vol. 3A 253668-093US 13.6.2.1).  The same
 * eight bits are the command register's in xAPIC mode, a redirection entry's
 * 63:56, a message address's 19:12 (13.11.1) and a remapping entry's
 * destination when its engine is not in x2APIC mode, so one limit serves them
 * all; it is also why firmware hands over in x2APIC mode once any id is "255
 * or greater" (13.12.7).  An id of 255 written into any of them would have
 * interrupted every processor.
 */
#define	LAPIC_XAPIC_ID_MAX	0xFEu

/*
 * #659: the command register's destination word for `apic_id' in the mode
 * given (1 for x2APIC), or no: in xAPIC mode an id above LAPIC_XAPIC_ID_MAX
 * names no single processor, and is refused rather than cut to its low byte
 * or sent to all of them.
 */
int		lapic_icr_destination(uint32_t apic_id, int x2apic_mode,
				      uint32_t *high);

/*
 * The vector the local APIC delivers when it has decided, after the fact,
 * that it had nothing to deliver — a line that dropped between the decision
 * to interrupt and the interrupt itself.
 *
 * It is not optional and it is not configurable away: the register that
 * software-enables the APIC is the same register that names this vector, so
 * a kernel that wants interrupts at all has to nominate one.  0xFF because
 * it must not collide with anything real, and the top of the space is the
 * one place guaranteed not to be handed out.
 */
#define LAPIC_SPURIOUS_VECTOR	0xFF

/*
 * Turn this processor's local APIC on and let every priority through.
 *
 * Per processor, not once: the enable bit and the priority threshold are in
 * this CPU's own registers, and an application processor comes out of a
 * startup interrupt with its own copies in whatever state reset left them.
 *
 * Until this runs the APIC accepts nothing.  An interrupt sent to a
 * processor that has not done it is not delayed or refused — it is
 * discarded, with the sender's message register reporting it was delivered.
 */
void lapic_enable(void);

/*
 * #659: this processor in the boot processor's mode -- xAPIC or x2APIC --
 * which every accessor in lapic.c assumes; lapic_enable() makes sure of it,
 * and an application processor does it first, as soon as it can report a
 * fault.  lapic_mode_matches() says whether this processor's IA32_APIC_BASE
 * agrees with the accessors now.
 */
void lapic_mode_here(void);
int lapic_mode_matches(void);

/*
 * Say the current interrupt has been dealt with.
 *
 * Not a formality: the APIC holds the vector's priority level busy until
 * this is written, and refuses anything of equal or lower priority in the
 * meantime.  A handler that returns without it stops the *next* one of its
 * kind from ever arriving, which looks like a sender that failed rather
 * than a receiver that never finished.
 */
void lapic_eoi(void);

/*
 * Whether this processor still has `vector' in service -- accepted and not
 * yet acknowledged.
 *
 * 🔑 The hardware's own answer to the question a deferred interrupt raises:
 * an interrupt that was deferred was acknowledged at the moment it arrived,
 * so by the time its handler runs the bit is clear.  Written for the test
 * that says so, because "the acknowledgement is not given twice" is otherwise
 * a claim about code paths rather than an observation.
 *
 * ⚠️ A register read -- an MMIO access in xAPIC mode, an RDMSR in x2APIC mode
 * (#659) -- and under virtualisation a trip out of the guest either way, the
 * cost #322 rearranged the whole priority mechanism to avoid.  Not for the
 * interrupt path.
 */
int lapic_in_service(uint8_t vector);

/*
 * #1061: whether `vector' waits in this processor's interrupt-request register
 * -- delivered to its APIC and not yet accepted.  A register read, as
 * lapic_in_service() is, and not for the interrupt path either.
 */
int lapic_requested(uint8_t vector);

/*
 * How many interrupts this processor has acknowledged.
 *
 * 🔑 One per interrupt is the invariant, and it is one nobody can check from
 * inside a handler: a deferred interrupt is acknowledged by the dispatch that
 * deferred it and its handler runs later, so the two halves of the count are
 * in different places and different moments.  Counted here, where the
 * acknowledgement actually happens, so the claim can be a subtraction.
 */
uint64_t lapic_ack_count(void);

/* Whether lapic_init() found a usable local APIC. */
int lapic_present(void);

/* This CPU's APIC id, read from its own local APIC. */
uint32_t lapic_id(void);

/* Whether this CPU is the one the firmware started — the MSR says so. */
int lapic_is_bsp(void);

/*
 * The wake-up sequence, INIT then two start-up interrupts.
 *
 * `entry_pa` is where the target begins executing, in real mode, and must
 * be page-aligned below 1 MiB: the message carries a vector, and the CPU
 * turns it into a physical address by shifting it left by twelve, so only
 * the page number fits.  It is the addressing limit of the mechanism, not a
 * convention.
 */
void lapic_send_init(uint32_t apic_id);
void lapic_send_startup(uint32_t apic_id, uint64_t entry_pa);

/*
 * Interrupt this same processor at `vector`.
 *
 * The shortest path through the delivery hardware there is — no
 * destination, no bus arbitration, no second processor that has to be
 * awake and configured — which is exactly what makes it the right first
 * test.  If a self-interrupt does not arrive, nothing about the receiving
 * side works, and there is no point looking at the sending side yet.
 */
void lapic_send_self(uint8_t vector);

/*
 * Interrupt one other processor, or every processor but this one.
 *
 * The broadcast is not a convenience wrapper around a loop: it is one write
 * to the command register instead of one per processor, and the command
 * register takes a single message at a time — so a loop over thirty-one
 * processors is thirty-one waits for the previous message to be accepted,
 * with the last of them delivered long after the first.
 *
 * Neither waits for the interrupt to be *handled*, only for the message to
 * be accepted for delivery -- in xAPIC mode.  In x2APIC mode there is nothing
 * to wait for: the command register has no delivery status (SDM 13.12.9), and
 * the write is the send (#659).  What the target did about it is the caller's
 * question, and the reason the layer above this one counts answers.
 */
void lapic_send_ipi(uint32_t apic_id, uint8_t vector);

/*
 * A non-maskable interrupt to one processor, which is how the kernel gets to
 * choose when one arrives instead of waiting for the hardware to send one.
 *
 * NMI delivery carries no vector — the processor takes vector 2 by
 * definition — so there is no number to pass.  Nor is there a shorthand: the
 * self shorthand is defined for fixed delivery only, so a processor
 * interrupting itself this way has to name its own APIC id like any other
 * destination.
 *
 * It exists for the swapgs-window test of #440, which needs a vector that
 * arrives at a moment the kernel chose and that no flag can hold back.  It
 * is also what an NMI watchdog will be built on (#355 has one on i386).
 */
void lapic_send_nmi(uint32_t apic_id);

/* ------------------------------------------------------------------ */
/*  The timer (#409)                                                    */
/* ------------------------------------------------------------------ */
/*
 * The tick comes from here and not from the 8254, and that is a structural
 * decision rather than a modernisation.  The 8254 is one device with one
 * mask for the whole machine, while interrupt priority is per processor — so
 * a processor sitting at a high priority masks the tick for everybody, which
 * is the coupling that starved the disk on i386 (#304). A timer that lives
 * in each processor's own local APIC cannot have that failure.
 *
 * The 8254 keeps one job: being a frequency that names itself, so this one
 * can be measured. See <time/pit.h>.
 */
/*
 * ── The class it lives in is the whole of whether splsched works (#522) ──
 *
 * 🔴 THE TIMER WAS AT 0xF0, WHICH IS CLASS FIFTEEN, AND SPLHI IS FOURTEEN.  A
 * vector is deferred when its class is at or below the level, so the tick was
 * the one interrupt `splsched()' did not stop -- on a machine whose entire
 * machine-independent scheduler is written on the promise that it does.
 * <kern/sched_prim.h> states it outright: "interrupts below splsched() must be
 * prevented when holding".
 *
 * 🔥 The bill arrived as a boot that stops dead with the processor spinning:
 * run_queue_enqueue() holds the run queue lock, the tick lands inside the
 * critical section, and hertz_tick -> timeout_tick -> thread_wakeup_prim ->
 * thread_setrun -> run_queue_enqueue asks for the SAME lock.  hw_lock_lock()
 * disables preemption but does not mask interrupts, so on one processor the
 * holder is the interrupted path and nothing can ever release it.  Caught with
 * both frames on one stack, either side of trap_common.
 *
 * ⚠️ The class fifteen exemption is right, and it is right about the OTHER
 * things in that class.  A processor must keep answering cross-processor calls
 * while it holds a lock, or one processor's critical section stops the machine
 * -- see <cpu/spl.h>.  The timer is not one of those: nothing waits on a tick,
 * and every kernel that has ever had an splclock has blocked it.
 *
 * 🔑 Deferring it costs nothing new, because the machinery already exists and
 * is already used: spl_defer() records the vector, spl_replay() runs it when
 * the level drops, and clock_event_tick() already has the branch for arriving
 * that way -- `frame->cs == 0' with its own counter.  What changes is that the
 * branch now gets taken by the tick as well as by the device vectors.
 */
#define LAPIC_TIMER_VECTOR	0xE1

/*
 * Measure how fast the timer counts, on this processor, against the 8254.
 * Returns the rate in hertz *after* the divisor, which is the number a
 * countdown is expressed in, or zero if it could not be measured.
 *
 * Boot processor only: the ruler is a single global device, so two processors
 * measuring at the same moment would be two callers programming one counter.
 * The answer is shared because the rate belongs to the machine; the timer
 * that uses it belongs to each processor.
 *
 * By the rule the TSC is calibrated by (time/ruler.c, #508): three runs, each
 * from an edge of the 8254 read back to a later edge, and the median,
 * believed when another run agrees with it within one part in sixty-four; up
 * to four attempts.  Returns zero if none produced such a median.
 */
uint32_t lapic_timer_calibrate(void);

/* The measured rate, or zero if calibration has not run or no attempt
 * agreed — zero rather than one of the runs, because a rate nobody should
 * trust must not be usable by accident. */
uint32_t lapic_timer_hz(void);

/* The last attempt's runs and their brackets (ppm), for reporting: the spread
 * is the interesting part of a calibration and a verdict alone would hide it.
 * A run of zero was set aside before the vote. */
uint32_t lapic_timer_hz_run(unsigned which);
uint64_t lapic_timer_window_ppm(unsigned which);

/* The run the median disagreed with, or -1. */
int lapic_timer_set_aside(void);

/* The median, before any exact source was adopted. */
uint64_t lapic_timer_measured_hz(void);

/* What each exact source states after the divisor, how far it is from the
 * measurement, and which was adopted -- by the rule time/exact.c states for
 * the TSC too (#508, #594). */
struct exact_choice;
const struct exact_choice *lapic_timer_source(void);

/*
 * How many attempts the calibration needed (#464).  One is the ordinary case;
 * more than one means a window was interfered with and measured again, which
 * used to be a panic.
 */
unsigned lapic_timer_calibrate_attempts(void);

/*
 * Arm this processor's timer to deliver `vector` `hz` times a second.
 *
 * Per processor, and called by each: the divisor and the countdown are APIC
 * state, and an application processor arrives with whatever reset left
 * behind rather than with what the boot processor chose.
 *
 * Returns zero if the rate is unknown or the requested tick is faster than
 * one countdown can express — refused rather than rounded to zero, because a
 * countdown of zero means *stopped*, and that failure looks exactly like a
 * working kernel whose clock never fires.
 */
int lapic_timer_start(unsigned hz, uint8_t vector);

/* Stop this processor's timer: the countdown first, then the mask. */
void lapic_timer_stop(void);

/*
 * One-shot mode (#459), the backend under clock_event.
 *
 * setup() points the LVT at the vector with the countdown stopped; arm()
 * starts one countdown of `count' calibrated ticks (convert from time with
 * lapic_timer_hz()).  arm() refuses a count of zero instead of writing it,
 * because zero means stopped and would arm nothing while returning success.
 */
void lapic_timer_oneshot_setup(uint8_t vector);

/*
 * TSC-deadline mode: the LVT selects the vector with mode bits 18:17 = 10b.
 * The countdown is unused; the deadline is an MSR write owned by
 * clock_event.c.
 */
void lapic_timer_deadline_setup(uint8_t vector);
int  lapic_timer_oneshot_arm(uint32_t count);
void lapic_timer_oneshot_disarm(void);	/* #1026: the LVT left as it is */

/* #1061: this processor's LVT timer, and what its countdown has left. */
uint32_t lapic_timer_lvt(void);
uint32_t lapic_timer_count(void);
void lapic_broadcast_ipi(uint8_t vector);

#endif	/* _X86_64_CPU_LAPIC_H_ */
