/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 */

/*
 * clock_event.h — when this processor wants to be woken (#459).
 *
 * The kernel had no clock: hertz_tick() had zero callers on x86-64, so no
 * quantum was ever decremented and the scheduler, having handed out the first
 * thread, would never have taken it back.  This is the wire from the hardware
 * to the kernel -- and the shape of that wire matters more than the timer
 * behind it.
 *
 * ONE QUESTION, NOT TWO.  A timer answers "wake me at T".  It does not answer
 * "what time is it" -- that is the timebase (#318), a global clock that has
 * to agree across cores.  They both read the TSC and they are not the same
 * job: a deadline only needs THIS core's counter to move forward, and a ten
 * percent frequency error over ten milliseconds is invisible to a quantum.
 * Conflating them is how a scheduler ends up depending on cross-core
 * synchronisation it never needed.
 *
 * TWO BACKENDS, BOTH REAL.
 *
 *   tsc-deadline   IA32_TSC_DEADLINE (MSR 0x6E0), CPUID.01H:ECX[24].  Write
 *                  an absolute TSC value, get an interrupt when the counter
 *                  passes it.  A WRMSR, not an MMIO round trip, and precise
 *                  to the counter rather than to a bus-clock division.
 *   lapic-oneshot  The local APIC countdown, one-shot.  Works everywhere and
 *                  needs no CPUID feature, at the price of an MMIO write per
 *                  arm -- which on an emulated APIC leaves the guest.
 *
 * Both are implemented and both run here: KVM emulates the TSC deadline timer
 * in its in-kernel APIC even on hosts whose silicon lacks it, so `-cpu max'
 * exercises the deadline path on a machine with no tsc_deadline_timer flag at
 * all.  That is the whole reason the second backend was written now rather
 * than "later, on hardware that has it": a backend nothing ever executes is
 * tested by nobody, and this tree has already paid for that lesson three
 * times in one day.
 *
 * WHY ONE-SHOT AT ALL, GIVEN THE COST.  Measured on i386, which has the same
 * shape of handler: hertz_tick() itself costs 2786 cycles (931 ns), while the
 * whole handler including the APIC EOI costs 15022 -- so an MMIO to the APIC
 * dominates everything else under KVM.  One-shot pays one more of those per
 * event than periodic does.  It is still right, because the win is not cycles
 * per tick: it is the ticks that will not happen.  An idle processor under
 * periodic wakes a hundred times a second to learn there is nothing to do,
 * which is exactly what the #357 idle HLT went to the trouble of avoiding --
 * and #1024 measured it on omen's and OMEGA's metal.  Since #1026 it is armed
 * for its callout queue's next event, or for nothing.
 */

#ifndef	_X86_64_TIME_CLOCK_EVENT_H_
#define	_X86_64_TIME_CLOCK_EVENT_H_

#include <stdint.h>

/*
 * A backend.  Deliberately small: everything above it asks only "wake me in
 * this many nanoseconds", and any timer that can do that fits.
 */
struct clock_event_ops {
	const char	*name;

	/* Usable on this machine at all?  Runs once, on the boot processor. */
	int		(*probe)(void);

	/* Per-processor arming state.  Runs on every processor including the
	 * boot one -- an application processor arrives with whatever reset
	 * left in its APIC, not with what the boot processor configured. */
	void		(*setup)(uint8_t vector);

	/* Fire once, about `ns' from now -- or, when this processor is
	 * re-arming just after its last deadline, `ns' after that deadline,
	 * so that a periodic tick does not run slow by its own delivery time
	 * (#593).  Returns zero if the interval
	 * cannot be expressed, which the caller must treat as a failure to
	 * arm rather than as "armed for zero" -- a countdown of zero means
	 * STOPPED, and that failure looks exactly like a working kernel whose
	 * clock never fires. */
	int		(*arm)(uint64_t ns);

	void		(*stop)(void);

	/* Once, on the boot processor, when this backend is chosen: whatever
	 * the machine has only one of -- a device to route, a handler to
	 * install (#593).  Null for a backend that is all per-processor
	 * state.  Must be idempotent: a -C boot chooses the clock twice. */
	void		(*start)(uint8_t vector);
	/* #1025: fire at the TSC's `tsc', now if it has gone by, and leave
	 * the tick's own schedule (due_tsc[], #593) as it is: for a callout
	 * due before the next tick, and for the tick again after it.  Null
	 * for a backend whose deadline is not this processor's own, the
	 * HPET's broadcast: there a callout runs at the tick.
	 * #1026: answers the TSC count it is armed for, `tsc' or before it
	 * where the timer does not count as far, and 0 if it refused. */
	uint64_t	(*arm_until)(uint64_t tsc);
	/* #1026: armed for nothing, set up as it was and the tick's schedule
	 * where it was, unlike stop.  Null where arm_until is. */
	void		(*disarm)(void);
};

/*
 * Choose a backend.  Boot processor, once, before any processor arms.
 * `vector' is the IDT vector the backend must deliver on.
 */
void		clock_event_init(uint8_t vector);

/* Per-processor setup.  Every processor, boot one included. */
void		clock_event_setup_cpu(void);

/* Arm this processor's timer.  Zero means it could not be armed. */
int		clock_event_arm_ns(uint64_t ns);

/* Arm for one scheduler tick (the rate chosen by clock_event_init). */
int		clock_event_arm_tick(void);

void		clock_event_stop(void);

/*
 * #1024: `n' arms of this processor's timer timed into `cycles', in TSC
 * counts, and the deadline armed before them armed again.  How many it timed,
 * and on which processor in *on_cpu: 0 on the HPET's broadcast or with no TSC
 * rate.
 */
unsigned	clock_event_arm_cost(uint64_t *cycles, unsigned n, unsigned *on_cpu);

/*
 * #1026: and `n' stops of this processor's tick, each with its return.  0
 * where every processor keeps its tick (clock_event_tick_kept()).
 */
unsigned	clock_event_idle_cost(uint64_t *cycles, unsigned n,
				      unsigned *on_cpu);

/* #1024: the vector every processor's tick arrives on. */
unsigned	clock_event_vector(void);

/* Which backend won, for the boot log and for DDB.  Never NULL. */
const char	*clock_event_name(void);

/*
 * #594, #593: move every processor's tick off the TSC, or off the HPET, to the
 * first other backend in the preference order that can take it.  Thread
 * context, interrupts on.  Three outcomes, and the caller has to tell them
 * apart: only after the first may the named clock's rate be withdrawn -- in
 * the third the tick still runs on it, and a deadline with no rate is a
 * processor with no clock.
 */
enum {
	CLOCK_EVENT_LEFT,		/* every processor now elsewhere */
	CLOCK_EVENT_NOT_ON,		/* the tick was elsewhere already */
	CLOCK_EVENT_NOWHERE_TO_GO,	/* on it still: no other backend
					   can take the tick */
};
int		clock_event_leave_tsc(void);
int		clock_event_leave_hpet(void);

/* #594: how many ticks this processor has taken since boot. */
unsigned long	clock_event_ticks(unsigned cpu);

/*
 * #1027: how many interrupts `cpu''s timer has given, for whatever it was
 * armed, and how many times it was programmed: one for each, and those that a
 * deadline sooner than the one it was armed for asked for in between.
 */
uint64_t	clock_event_interrupts(unsigned cpu);
uint64_t	clock_event_programs(unsigned cpu);

/*
 * #1027: the arm that the clock's interrupt left to be made as its trap leaves,
 * once the next thread is chosen, if it has not been made with the choice.
 * Interrupts off.
 */
void		clock_event_settle(void);

/*
 * #1027: whether a processor's timer is armed for a deadline, and a slice ends
 * at its own; with the HPET's broadcast, at the tick nearest to it.
 */
int		clock_event_by_deadline(void);

/*
 * #1026: a processor with nothing to run has no tick.  clock_event.c says when
 * it is stopped, what still wants it, and when it comes back.
 *
 * clock_event_idle()		the processor is about to wait: interrupts
 *				off, from machine_idle() alone.
 * clock_event_idle_exit()	it has something to run: before any other
 *				thread, from machine_idle_exit() alone.
 * clock_event_tick_off()	whether `cpu''s tick is stopped now.
 * clock_event_ticks_skipped()	the ticks that `cpu' has not taken so far,
 *				having nothing to run: with
 *				clock_event_ticks(), all that time held.
 * clock_event_ticks_missing()	#1122: and the ticks that it was owed with
 *				something to run and that never came, a late
 *				one having come for those that it stood for.
 * clock_event_missing_so_far()	and a line of them, begun by `who', with what
 *				the tick's window now open has held: WRONG
 *				where a processor's clock has stopped, else for
 *				the log alone if `periodic'.
 * clock_event_tick_kept()	why no processor of this machine stops its
 *				tick, or null where an idle one does.
 * clock_event_first_ticks()	whether `cpu' is in the first tenth of a second
 *				of its ticks, which it takes idle or not.
 * clock_event_tick_hold()	every processor's tick kept on, idle or not,
 * clock_event_tick_release()	until released: for a check that counts ticks
 *				or waits for one.  Thread context.
 * clock_event_rate_moved()	the TSC's rate or the timebase changed: the
 *				processors with no tick look at their queues
 *				by the new one, or take their tick back where
 *				it now counts the time.  Thread context.
 * clock_event_say_idle()	which it is, said once in a boot.
 */
void		clock_event_idle(unsigned cpu);
void		clock_event_idle_exit(unsigned cpu);
int		clock_event_tick_off(unsigned cpu);
uint64_t	clock_event_ticks_skipped(unsigned cpu);
uint64_t	clock_event_ticks_missing(unsigned cpu);
void		clock_event_missing_so_far(const char *who, int periodic);
const char	*clock_event_tick_kept(void);
int		clock_event_first_ticks(unsigned cpu);
void		clock_event_tick_hold(void);
void		clock_event_tick_release(void);
void		clock_event_rate_moved(void);
void		clock_event_say_idle(void);

/* The scheduler tick rate, in Hz, and its period in nanoseconds. */
unsigned	clock_event_hz(void);

/*
 * Print whatever the tick handlers have recorded and not yet said (#461).
 *
 * ⚠️ THREAD CONTEXT ONLY.  The reports are recorded in the timer interrupt and
 * printed here because printf() takes a lock that a thread on the same
 * processor may already hold -- and the handler, reached through a gate that
 * clears IF, would wait for it forever.  Calling this from an interrupt puts
 * that deadlock straight back.
 *
 * clock_event_report_piece()	a line of it, or the few of one report: nonzero
 *				when it has said something, and there may be
 *				more.  The idle loop's (#849).
 */
void	clock_event_drain_reports(void);
int	clock_event_report_piece(void);
uint64_t	clock_event_tick_ns(void);

/*
 * #1025: the interrupts `cpu''s timer gave for its callout queue alone, armed
 * for the queue's next event and not for the tick: what callout_test counts.
 */
uint64_t	clock_event_callout_interrupts(unsigned cpu);

/* #1026: and those of them that found no callout due: a wakeup for nothing. */
uint64_t	clock_event_callouts_for_nothing(unsigned cpu);

/*
 * #1025: the TSC count `cpu''s timer is armed for, its tick's deadline or its
 * queue's next event, 0 where it is armed for neither -- its tick stopped and
 * its queue empty (#1026): what callout_test [1] waits on before it puts a
 * callout on that processor's queue.
 */
uint64_t	clock_event_armed_tsc(unsigned cpu);

/*
 * #1061: the backstop's interrupt, on the boot processor (time/backstop.c):
 * its own timer looked at for an interrupt it lost -- armed for a deadline a
 * second gone, none held back, waiting or in service; noted, to be said WRONG
 * by clock_event_drain_reports(), and the timer armed again -- and every other
 * processor whose deadline went by a second ago sent a message for its queue,
 * whose handler looks at its own.  And with this processor's tick stopped, what
 * that tick does for the whole machine (#1026).
 */
struct trap_frame;
void		clock_event_backstop_check(struct trap_frame *frame);

/*
 * #1061: the timer interrupts `cpu' lost so far, and how long after its
 * deadline, at the latest, one has come, in microseconds: the census's.
 */
uint32_t	clock_event_lost_so_far(unsigned cpu);
uint64_t	clock_event_latest_us(unsigned cpu);

/* #1061: what found a timer interrupt lost. */
#define CLOCK_EVENT_LOST_BY_MESSAGE	0	/* a message for its queue, IPI 0xE3 */
#define CLOCK_EVENT_LOST_BY_BACKSTOP	1	/* the backstop's interrupt */

/*
 * #1061, callout_test [7]: this processor's timer loses the interrupt it is
 * armed for -- armed again an hour on, as far as its countdown reaches, its
 * deadline left where it was -- as an interrupt lost on its way, and the loss,
 * once found, is the test's: not counted, not said WRONG, and answered by
 * clock_event_lose_found(), CLOCK_EVENT_LOST_BY_* + 1, 0 while nothing has
 * found it.  clock_event_lose() answers 0 where it could not: no processor's
 * timer armed for a deadline of its own, or an interrupt of this one's already
 * waiting in the APIC.  clock_event_lose_undo() arms it again where nothing
 * found it.  Interrupts off, on the processor that loses.
 */
int		clock_event_lose(void);
unsigned	clock_event_lose_found(unsigned cpu);
void		clock_event_lose_undo(void);

/*
 * #1026, callout_test [8]: the same loss, of the interrupt that this
 * processor's timer is next armed for with its tick stopped.  Interrupts off,
 * on that processor; clock_event_lose_undo() takes it back.
 */
void		clock_event_lose_when_stopped(void);

/*
 * The tick handler itself: hertz_tick(), the EOI, and the re-arm.
 *
 * ⚠️ Reads cs and rip from the frame, so it must NOT be reachable through an
 * spl deferral without the frame being real -- see the note in the
 * implementation.  trap.h's replay contract hands out a frame with only
 * `vector` valid.
 */
struct trap_frame;
void		clock_event_tick(struct trap_frame *frame);

/*
 * Measure the tick against the TSC for `seconds', before the
 * machine-independent kernel is entered (-C).  Its own handler, which does
 * not call hertz_tick(): there is no thread here to charge time to.
 */
void		clock_event_burnin(unsigned seconds);

#endif	/* _X86_64_TIME_CLOCK_EVENT_H_ */
