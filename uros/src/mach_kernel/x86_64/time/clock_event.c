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
 * clock_event.c — the two backends, and how one is chosen (#459).
 *
 * Design rationale lives in clock_event.h.  What is here is the arithmetic,
 * which is where a timer is actually got wrong.
 */

#include <x86_64/time/clock_event.h>
#include <x86_64/time/tsc.h>
#include <x86_64/cpu/lapic.h>
#include <x86_64/cpu/regs.h>
#include <x86_64/boot/bootarg.h>
#include <kern/misc_protos.h>		/* printf */
#include <ddb/ddb.h>		/* #428: the console door */
#include <kern/time_out.h>		/* hertz_tick -- the whole point */
#include <sync/barrier.h>		/* #461: publish the tick reports */
#include <kern/cpu_number.h>		/* cpu_number */
#include <kern/cpu_data.h>		/* #459: disable_preemption */
#include <mach/machine.h>		/* #593: machine_slot[], who is up */
#include <kern/rcu.h>		/* the tick's quiescent state (#455) */
#include <x86_64/cpu/ipi.h>		/* #594: every processor leaves the TSC */
#include <x86_64/cpu/percpu.h>		/* #594: percpu_intr_disable */
#include <x86_64/time/hpet_event.h>	/* #593: the third backend */
#include <machine_time.h>		/* #1024: machine_time_info */
#include <mach/host_info.h>		/* #1024: HOST_TIME_BACKEND_* */
#include <x86_64/time/pmtimer.h>	/* #593: the ticks against a ruler */
#include <x86_64/time/line.h>		/* #593: one printf per line */
#include <x86_64/time/window.h>		/* #593: what both windows share */
#include <x86_64/cpu/iommu.h>		/* #598: the refusals, before the panic */
#include <x86_64/time/backstop.h>	/* #1061: a second interrupt */
#include <kern/assert.h>
#include <kern/processor.h>		/* #1026: is this processor idle */
#include <kern/sched.h>			/* #1027: thread_slice_update */
#include <machine/slice.h>
#include <x86_64/power_save.h>		/* #1026: machine_idle_note, _poke */

/* The monotonic time through clock_dev.c's floor: the queues' clock (#1025). */
extern uint64_t			urmach_monotonic_ns(void);
#include <cpus.h>			/* NCPUS */
#include <trap/trap.h>			/* struct trap_frame */
#include <mach/machine/vm_types.h>	/* vm_offset_t */
#include <cpu/regs.h>			/* cpu_pause */
#include <vm/pmap.h>			/* #688: pmap_kernel(), for -t */
#include <kern/thread.h>		/* #688: current_thread(), for -t */
#include <kern/task.h>			/* #688: kernel_task, for -t */
#include <kern/ast.h>			/* #459 TEMP */
#include <kern/callout.h>		/* #1025: each processor's queue */
#include <x86_64/time/timebase.h>	/* #1025: the queues' clock */
#include <x86_64/cpu/smp.h>		/* #1025: cpu_to_apic, for the message */

/* ------------------------------------------------------------------ rate */

/*
 * The scheduler tick.
 *
 * 100 Hz, and chosen rather than inherited: on i386 HZ is #defined in
 * i386/AT386/fdreg.h -- the floppy driver's header -- which is not a decision,
 * it is where the constant happened to land.
 *
 * Why not faster.  Measured on i386 with the same shape of handler:
 * hertz_tick() costs 2786 cycles, 931 ns at 2.99 GHz.  At 100 Hz that is
 * 0.0093% of a processor; at 1000 Hz, 0.093%.  So throughput is not what
 * decides -- at either rate the tick is noise.  What decides is that the cost
 * is paid PER PROCESSOR: this machine is built for 64 of them, each with its
 * own timer, and a rate ten times higher is ten times as many processors woken
 * out of HLT (#357) to be told there is nothing to do.
 *
 * Why not slower.  What a thread has used goes into its priority at the tick,
 * and 10 ms is coarse for that already.  Its slice no longer waits for one: it
 * ends at a deadline of its own (#1027).
 *
 * And only a processor that has a thread to run pays it (#1026).  Until then
 * every arm was one tick, busy or idle, and #1024 measured what that cost on
 * omen's and OMEGA's metal: a processor with nothing to run for ten seconds
 * was woken a hundred times a second, every time by its own tick.
 */
#define	CLOCK_EVENT_HZ		100u
#define	NS_PER_SEC		1000000000ULL

static unsigned		event_hz = CLOCK_EVENT_HZ;
static uint64_t		tick_ns;

/*
 * -t (#688), the merge test's entry 53: one panic, and two processors that
 * reach halt_cpu() with a task's address space loaded, each the way it does.
 *
 * - B, the first processor whose tick interrupts a task's own code in ring 3,
 *   is held in this handler.  It holds no kernel lock, having come from ring
 *   3, and has interrupts on: the class-15 vectors reach it -- the calls TLB
 *   shootdowns travel by, the AST's and the stop -- while this tick's own
 *   class, 14, is in service and keeps the rest out.
 * - A, the first other processor whose tick then finds it inside the kernel on
 *   a task's thread -- a system call or a task's trap -- panics there, and
 *   halt_cpu() runs on A with that task's CR3.  The first only: the others
 *   whose ticks meet the same test before the stop reaches them go on, as a
 *   second panic would be #599's double panic and not this test.
 * - The panic's stop reaches B in the hold, and halt_cpu() runs on B with B's
 *   task's CR3, as on every processor a panic's stop finds inside a task.
 *
 * A task's thread and not only its space: a first version took the
 * bootstrap's loader, a kernel thread with the new task's map borrowed to
 * copy its image in, which is a task's CR3 too but no system call.
 *
 * B is held a fifth of a second at a time, then let go for a second before the
 * next: held until A came, the first B under TCG was the bootstrap itself,
 * the one task running, and nothing else could make the system call A is.
 * The state says who may move it -- A takes it only from a B still held, and B
 * lets go only of a state A has not taken -- so B never leaves a hold A has
 * counted on.  After two minutes of holds with no A, B panics itself and says
 * that the stop's way was not asked.  Read once, at boot.
 */
#define	TASK_PANIC_HOLD_CYCLES	800000000ULL		/* a fifth of a second at 4 GHz */
#define	TASK_PANIC_REST_CYCLES	4000000000ULL		/* a second at 4 GHz */
#define	TASK_PANIC_GIVE_UP_CYCLES	480000000000ULL	/* two minutes at 4 GHz */
#define	TASK_PANIC_NOBODY	(-1)	/* the state: no B held */
#define	TASK_PANIC_FIRED	(-2)	/* A has taken the panic; else B's processor */

static int		task_panic_armed;
static volatile int	task_panic_state = TASK_PANIC_NOBODY;
static uint64_t		task_panic_first;	/* the first hold's TSC */
static volatile uint64_t task_panic_rest;	/* no hold before this TSC */
static uint8_t		event_vector;

/* ------------------------------------------------------ tsc-deadline ---- */

#define	MSR_IA32_TSC_DEADLINE	0x6E0
#define	CPUID_01_ECX_TSC_DEADLINE (1u << 24)


static int tscdl_probe(void)
{
	uint32_t a, b, c, d;

	/*
	 * Two conditions, and both are needed for a REASON, not for symmetry:
	 * the CPUID bit says the MSR exists, and a calibrated tsc_hz says we
	 * can turn nanoseconds into counter ticks.  Without the second, the
	 * MSR would be written with a number that means nothing.
	 */
	cpuid(1, &a, &b, &c, &d);
	if ((c & CPUID_01_ECX_TSC_DEADLINE) == 0) {
		/*
		 * Which of the two failed, said out loud.  "unavailable" alone
		 * is the shape of message that sends someone to read the wrong
		 * half: the CPUID bit is a property of the machine (or of what
		 * the emulator was told to advertise), the calibration is a
		 * property of our own boot, and they are fixed in different
		 * places.
		 */
		printf("clock_event: tsc-deadline: CPUID.01H:ECX[24] clear — "
		       "the MSR does not exist here (try -cpu max, or "
		       "-cpu host,+tsc-deadline: KVM emulates it even where "
		       "the silicon has none)\n");
		return 0;
	}
	if (tsc_hz() == 0) {
		printf("clock_event: tsc-deadline: the MSR exists but tsc_hz "
		       "is 0 — nothing to convert nanoseconds with, so the "
		       "deadline would be written in units of nothing\n");
		return 0;
	}

	return 1;
}

static void tscdl_setup(uint8_t vector)
{
	/*
	 * The APIC timer LVT still selects the vector in TSC-deadline mode --
	 * the deadline replaces the countdown, not the delivery path.  Mode
	 * bits 18:17 == 10b.
	 */
	lapic_timer_deadline_setup(vector);

	/* Disarm: a stale deadline from before this processor was configured
	 * would fire once, immediately, and be indistinguishable from a real
	 * tick arriving impossibly early. */
	wrmsr(MSR_IA32_TSC_DEADLINE, 0);
}

/*
 * 🔑 THE NEXT DEADLINE IS COUNTED FROM THE LAST ONE, NOT FROM NOW (#593).
 *
 * Counted from now, every period is the interval plus however long the tick
 * took to be delivered and handled, so the tick runs slow by exactly that,
 * every period -- and the kernel's time of day with it, which the boot
 * processor's ticks kept until #318: since #1026 it is read from the timebase,
 * tick or no tick.  Measured on one binary at four processors, ten-second
 * windows against the TSC and the PM timer: the TSC deadline delivered 985 to
 * 991 ticks per thousand under KVM and the LAPIC countdown 951 to 970 under
 * TCG -- a clock 1.5% and 3.5% slow -- while the HPET's broadcast, which
 * counted from the deadline from the start, delivered 994 to 1000.  The boot
 * line "10 ticks took ..." had been saying it since #459, in the other
 * direction: more than a thousand per mille of nominal per tick.
 *
 * From the last deadline when this processor is re-arming after it: the
 * deadline has passed, by less than the interval.  From now otherwise -- the
 * first arm, one after the backend changed, or a tick held back so long that
 * the next deadline has gone as well; the ticks lost there are lost, the spl
 * replay giving back the one interrupt the timer made while held (#522,
 * #717) -- to what counts ticks, and not to the kept time, read from the
 * timebase (#318), nor to the timeouts, deadlines on it (#1025) -- and a
 * deadline is never armed in the past.
 *
 * In TSC counts, for both of the APIC timer's modes: the deadline mode
 * writes TSC values anyway, and the countdown says nothing about when it
 * reached zero, so the TSC is what it is measured by.  Zero: none yet, or one
 * that no longer counts.
 */
static uint64_t	due_tsc[NCPUS];

/*
 * #1025: where each processor's timer is armed now, in TSC counts, and for
 * what: its tick (due_tsc[]), its callout queue's next event, or the end of the
 * running thread's slice (#1027, processor->slice_end); the queue's next event,
 * as machine_callout_new() gave it, 0 for none; and whether the processor is
 * inside its clock's handler, which arms the timer itself once it is done.
 * Each processor's own, except that callout_due_tsc[] of another one is written
 * by whoever put a callout on its queue, under that queue's lock.
 */
#define TIMER_FOR_TICK		0
#define TIMER_FOR_CALLOUT	1
#define TIMER_FOR_SLICE		2

static uint64_t		armed_tsc[NCPUS];
static unsigned char	armed_for[NCPUS];
static volatile uint64_t	callout_due_tsc[NCPUS];
static unsigned char	in_clock_handler[NCPUS];
static uint64_t		callout_interrupts[NCPUS];
static uint64_t		callout_for_nothing[NCPUS];	/* none was due */
static uint64_t		callout_messages[NCPUS];

/*
 * 🔑 ONE INTERRUPT, ONE ARM (#1027).
 *
 * The clock's interrupt knows the tick's next deadline and the queue's, and not
 * the third that its processor may have: the end of the next slice, which
 * begins once the next thread is chosen, and that is done as the trap leaves
 * (trap_take_ast()).  Armed in the handler, the timer was to be armed again
 * there; and each arm leaves the guest under a hypervisor.
 *
 * So the handler leaves it owed, the deadline that has come still in
 * armed_tsc[], and it is armed for whichever comes first (timer_settle()):
 *
 *   by machine_slice_set(), as the next thread's slice begins, or as the same
 *   thread is chosen again;
 *   by clock_event_settle(), as the trap leaves with no other chosen, and
 *   before it runs anything else than that choice -- a thread's return
 *   handlers may sleep, or run for long.
 *
 * Interrupts are off from the handler to one of the two, but for what
 * ast_taken() and thread_block_reason() do on their way to the choice: an
 * interrupt that lands there settles it as it leaves, and a callout put on the
 * queue there finds a deadline gone by and arms nothing.  An arm that nobody
 * made is a deadline gone by like a lost interrupt's, and what looks for these
 * finds it (clock_event_lost()).
 */
static unsigned char	timer_owed[NCPUS];

/*
 * 🔑 A PROCESSOR WITH NOTHING TO RUN HAS NO TICK (#1026).
 *
 * What the tick does, it does for the thread it finds: its priority that goes
 * down with use, which half of its time it is in, and the quiescent state of
 * one that neither switches nor waits.  A processor with nothing to run has
 * none of these, and since #318, #1025 and #788 the clocks, the waits and the
 * processors' times are read from the timebase and the TSC and count no ticks.
 *
 *   IT STOPS at the tick that finds the processor idle, in place of the arm
 *   for the next one: the timer is armed for the processor's callout queue
 *   alone, or for nothing.  And as the processor goes to wait, if the last
 *   time it was stopped for a tick or more (`longer').  So one that waits for
 *   microseconds at a time, as between two halves of an RPC, never stops it
 *   and pays nothing; one with a little work every fifty milliseconds takes no
 *   tick for it.
 *
 *   IT COMES BACK before the processor runs a thread (clock_event_idle_exit()),
 *   at the next point of the schedule it had: due_tsc[] stays where that is
 *   counted from, and the ticks that went by are counted as skipped.
 *
 *   IT IS KEPT while tick_wanted() finds a reason, and comes back to an idle
 *   processor that finds one as it goes to wait -- there alone, so that
 *   whoever gives a reason to a processor that sleeps has only to wake it.
 *
 * `off' and what is counted with it are the processor's own, written with
 * interrupts off.  `seq' is odd while they change, due_tsc[] with them, for
 * whoever reads them from another processor (clock_event_ticks_skipped()).
 *
 * #1122: and how long it has gone without one while it was on.  `seen' is the
 * TSC at its last tick, or as it came back, or as this processor's clock was
 * set up; `missing' the points of the schedule that had gone by since then
 * each time that it was stopped (clock_event_ticks_missing()).
 */
struct tick_idle {
	volatile uint32_t	seq;
	volatile uint32_t	off;		/* stopped now */
	uint32_t		longer;	/* the last time, a tick or more */
	volatile uint64_t	skipped; /* ticks, up to the last return */
	uint64_t		stops;
	volatile uint64_t	seen;
	volatile uint64_t	missing;
} __attribute__((aligned(64)));

static struct tick_idle	tick_idle[NCPUS];
static volatile int	tick_held;	/* clock_event_tick_hold()'s */
static int		tick_idle_asked;	/* idle_tick=1 */

static uint64_t	tick_counts(void);
static void	tick_idle_set(unsigned cpu, uint32_t off, uint64_t due,
			      uint64_t skipped);
static int	tick_finds_idle(void);
static int	tick_wanted(unsigned cpu);
static void	tick_stop(unsigned cpu);
static void	tick_restart(unsigned cpu);
static int	clock_event_queue_at_the_tick(void);
static void	clock_event_master_looks(struct trap_frame *frame);

static int	timer_by_deadline(void);
static int	timer_tick_is_due(unsigned cpu, uint64_t *by);
static void	timer_sooner(unsigned cpu);
static void	timer_owe(unsigned cpu);
static void	timer_for_queue(unsigned cpu);
static void	clock_event_callout_arm(unsigned cpu);
static void	clock_event_between_ticks(unsigned cpu,
					  struct trap_frame *frame,
					  uint64_t by);
static void	clock_event_callout_message(struct trap_frame *frame);

/*
 * #1061: the timer interrupts each processor lost -- its timer armed for a
 * deadline gone by a second and more, and no interrupt for it held back by
 * the level, waiting in the APIC or in service -- each processor's first
 * LOST_SAID noted as found, to be said in thread context as the clock's other
 * reports are; and how late, at the latest, an interrupt of its timer has come
 * after its deadline, which that second is measured against.  The count and
 * the notes are written by their processor alone, with interrupts off;
 * lost_said[] by whoever says a note, and lost_knocked[] by whichever tick
 * sends a message for one.
 */
#define LOST_SAID		4

struct lost_note {
	uint64_t	late;		/* TSC counts past the deadline */
	uint64_t	reg;		/* IA32_TSC_DEADLINE, or the countdown */
	uint32_t	lvt;		/* the LVT timer */
	uint32_t	level;
	unsigned char	deadline;	/* reg is IA32_TSC_DEADLINE */
	unsigned char	armed_for;
	unsigned char	by;
};

static struct lost_note		lost_note[NCPUS][LOST_SAID];
static volatile uint32_t	lost_count[NCPUS];
static volatile uint32_t	lost_said[NCPUS];
static volatile uint64_t	lost_knocked[NCPUS];
static uint64_t			lost_latest[NCPUS];

/*
 * #1061, callout_test [7]: a loss the test asked for (clock_event_lose()), and
 * what found it, CLOCK_EVENT_LOST_BY_* + 1.  Each processor's own.
 */
static volatile unsigned char	lost_asked[NCPUS];
static volatile unsigned char	lost_asked_by[NCPUS];
static unsigned char		lose_when_stopped[NCPUS];	/* [8]'s */

static int	clock_event_lost(unsigned cpu, unsigned by);
static void	clock_event_lost_knock(unsigned me);
static void	clock_event_lost_say(unsigned cpu, uint32_t i);

/*
 * #1027: the interrupts each processor's timer gave, and the times that it was
 * programmed, a stop too.  Its own processor's, with interrupts off.
 */
static uint64_t		timer_interrupts[NCPUS];
static uint64_t		timer_programs[NCPUS];

static void timer_programmed(void)
{
	unsigned cpu = cpu_number();

	if (cpu < NCPUS)
		timer_programs[cpu]++;
}

/* The tick's next deadline, by the schedule it keeps. */
static uint64_t next_due_tsc(uint64_t now, uint64_t ticks)
{
	unsigned cpu = cpu_number();
	uint64_t last = cpu < NCPUS ? due_tsc[cpu] : 0;
	uint64_t next = now + ticks;

	if (last != 0 && now >= last && now - last < ticks)
		next = last + ticks;
	if (cpu < NCPUS)
		due_tsc[cpu] = next;
	return next;
}

/* Where the timer is armed, written by whoever arms it (#1025). */
static void timer_is_armed(unsigned cpu, uint64_t tsc, unsigned char what)
{
	if (cpu < NCPUS) {
		armed_tsc[cpu] = tsc;
		armed_for[cpu] = what;
	}
}

static void forget_due_tsc(void)
{
	unsigned cpu = cpu_number();

	if (cpu < NCPUS)
		due_tsc[cpu] = 0;
	timer_is_armed(cpu, 0, TIMER_FOR_TICK);
}

static int tscdl_arm(uint64_t ns)
{
	uint64_t ticks, now, next, rate = tsc_hz();

	/*
	 * Read at every arm rather than copied at probe (#508): the refinement
	 * replaces the boot rate once, a second after the scheduler starts, and
	 * a copy taken here earlier would go on arming by the old one.  A
	 * second place to update is a second place to forget.
	 */
	if (rate == 0)
		return 0;

	/*
	 * ticks = ns * tsc_hz / 1e9, computed so that neither end overflows.
	 *
	 * ⚠️ ns * tsc_hz overflows 64 bits for ns beyond a few seconds at
	 * gigahertz rates, so the division comes first for the seconds part
	 * and second for the remainder.  A timer that silently wraps arms for
	 * a moment in the past, which fires immediately, forever -- a livelock
	 * that reads as "the clock is too fast".
	 */
	ticks = (ns / NS_PER_SEC) * rate
	      + ((ns % NS_PER_SEC) * rate) / NS_PER_SEC;
	if (ticks == 0)
		ticks = 1;		/* never arm for "now or earlier" */

	now = rdtsc();
	next = next_due_tsc(now, ticks);
	timer_is_armed(cpu_number(), next, TIMER_FOR_TICK);
	timer_programmed();
	wrmsr(MSR_IA32_TSC_DEADLINE, next);
	return 1;
}

static void tscdl_stop(void)
{
	/* Zero disarms the deadline: architecturally defined, unlike the APIC
	 * countdown where zero also means stopped but by a different route. */
	timer_programmed();
	wrmsr(MSR_IA32_TSC_DEADLINE, 0);
	forget_due_tsc();
}

/*
 * #1025: fire at `tsc', absolute as the register is, and at once where that has
 * gone by.  #1027: it is now, then, that the interrupt is late from, as a
 * countdown's is: a timer armed a moment ago has lost nothing yet
 * (clock_event_lost()).  Nor is it zero, which would disarm it (tscdl_stop()).
 */
static uint64_t tscdl_arm_until(uint64_t tsc)
{
	uint64_t	now = rdtsc();

	if (tsc < now)
		tsc = now;
	timer_programmed();
	wrmsr(MSR_IA32_TSC_DEADLINE, tsc);
	return tsc;
}

/* #1026: zero is "no deadline", and the LVT is left as it was set up. */
static void tscdl_disarm(void)
{
	timer_programmed();
	wrmsr(MSR_IA32_TSC_DEADLINE, 0);
}

static const struct clock_event_ops tscdl_ops = {
	"tsc-deadline", tscdl_probe, tscdl_setup, tscdl_arm, tscdl_stop, 0,
	tscdl_arm_until, tscdl_disarm
};

/* ----------------------------------------------------- lapic one-shot --- */

static int lapic_probe_ev(void)
{
	return lapic_present() && lapic_timer_hz() != 0;
}

static void lapic_setup_ev(uint8_t vector)
{
	lapic_timer_oneshot_setup(vector);
}

static int lapic_arm(uint64_t ns)
{
	uint64_t hz = lapic_timer_hz();
	uint64_t rate = tsc_hz();
	uint64_t count;

	if (hz == 0)
		return 0;

	/*
	 * #593: counted from the last deadline, and the countdown cannot say
	 * when it reached zero, so the TSC says how late this re-arm is and the
	 * interval is shortened by it -- see next_due_tsc().  With no TSC rate
	 * there is nothing to measure the lateness by, and the countdown is
	 * counted from now.  The split below, for tscdl_arm()'s reason.
	 */
	if (rate != 0) {
		uint64_t ticks = (ns / NS_PER_SEC) * rate
			       + ((ns % NS_PER_SEC) * rate) / NS_PER_SEC;
		uint64_t now = rdtsc();
		uint64_t next = next_due_tsc(now, ticks ? ticks : 1);
		uint64_t d = next - now;

		timer_is_armed(cpu_number(), next, TIMER_FOR_TICK);
		ns = (d / rate) * NS_PER_SEC + ((d % rate) * NS_PER_SEC) / rate;
	} else {
		forget_due_tsc();
	}

	/* Same split as above, same reason. */
	count = (ns / NS_PER_SEC) * hz + ((ns % NS_PER_SEC) * hz) / NS_PER_SEC;
	if (count == 0)
		count = 1;
	/*
	 * The countdown is 32 bits.  An interval longer than it can express is
	 * clamped rather than truncated: waking early is a wasted interrupt,
	 * waking after a wrap is a deadline missed by minutes.
	 */
	if (count > 0xFFFFFFFFULL)
		count = 0xFFFFFFFFULL;

	timer_programmed();
	return lapic_timer_oneshot_arm((uint32_t)count);
}

static void lapic_stop_ev(void)
{
	timer_programmed();
	lapic_timer_stop();
	forget_due_tsc();
}

/*
 * #1025: fire at the TSC's `tsc', counted down from now.  Rounded up, so that
 * the countdown does not end before the TSC reaches it: a callout's interrupt
 * a little early finds nothing due and costs a second one.  With no TSC rate
 * there is no `tsc' to count to, and machine_callout_new() asks for none.
 *
 * #1026: and as far as its 32 bits go, 68 seconds at QEMU's 62.5 MHz: answered
 * is where the countdown ends, which is where the interrupt is late from
 * (clock_event_lost()).
 */
static uint64_t lapic_arm_until(uint64_t tsc)
{
	uint64_t hz = lapic_timer_hz(), rate = tsc_hz(), now, d, count;

	if (hz == 0 || rate == 0)
		return 0;
	now = rdtsc();
	d = tsc > now ? tsc - now : 1;
	/* d * hz / rate, split as lapic_arm() splits it, rounded up. */
	count = (d / rate) * hz + ((d % rate) * hz + rate - 1) / rate;
	if (count == 0)
		count = 1;
	if (count > 0xFFFFFFFFULL) {
		count = 0xFFFFFFFFULL;
		d = (count / hz) * rate + ((count % hz) * rate) / hz;
	}
	timer_programmed();
	return lapic_timer_oneshot_arm((uint32_t)count) ? now + d : 0;
}

/* #1026: the countdown at zero, and the LVT as it was set up. */
static void lapic_disarm(void)
{
	timer_programmed();
	lapic_timer_oneshot_disarm();
}

static const struct clock_event_ops lapic_ops = {
	"lapic-oneshot", lapic_probe_ev, lapic_setup_ev, lapic_arm,
	lapic_stop_ev, 0, lapic_arm_until, lapic_disarm
};

/* --------------------------------------------------------- selection ---- */

static const struct clock_event_ops *ops;

/*
 * The timer armed for `tsc', or for as near it as it can count, and where that
 * is kept, with what it is for, TIMER_FOR_*.  0 where the backend refused, and
 * nothing is changed; and where it arms no such deadline, which one that has
 * the tick stopped finds when the tick is leaving for the HPET
 * (clock_event_leave(), #1026).
 */
static int
timer_arm_until(unsigned cpu, uint64_t tsc, unsigned char what)
{
	const struct clock_event_ops	*to = ops;	/* once: it changes */
	uint64_t			at;

	at = to->arm_until != 0 ? to->arm_until(tsc) : 0;
	if (at == 0)
		return 0;
	timer_is_armed(cpu, at, what);
	return 1;
}

/*
 * Preference order, best first.  Kept as a table so that adding a backend is
 * adding a row, and so the boot log can say what was rejected as well as what
 * won -- "why did it pick that one" is a question that gets asked at 2am.
 *
 * #593: the HPET LAST, and argued rather than appended.  The two above are
 * each processor's own timer, armed by one WRMSR or one APIC write on the
 * processor that wants the interrupt.  The HPET is one device for the whole
 * machine: every arm is a read of its counter and, often, a write to its
 * comparator -- each an exit to the host under an emulator, where the APIC
 * is emulated in the kernel's own module -- taken under a lock every
 * processor shares, and every tick but the boot processor's arrives as an IPI
 * the boot processor sends.  It costs more on every axis and gains nothing a
 * working APIC timer lacks, so it is the backend for when the APIC timer
 * cannot be used: the machine where that used to end the boot with the panic
 * in clock_event_init().
 */
static const struct clock_event_ops * const backends[] = {
	&tscdl_ops,
	&lapic_ops,
	&hpet_event_ops,
};

void
clock_event_init(uint8_t vector)
{
	unsigned i;
	int forced_lapic, forced_hpet;

	tick_ns = NS_PER_SEC / event_hz;
	trap_set_handler(IPI_VECTOR_CALLOUT, clock_event_callout_message); /* #1025 */
	backstop_init();						/* #1061 */
	event_vector = vector;

	/*
	 * -T forces the LAPIC backend even where the deadline works, so the
	 * two can be compared on the SAME binary.  An A/B across two builds
	 * measures the builds as much as the change.
	 *
	 * -H (#593) forces the HPET the same way, past both of the APIC
	 * timer's modes: the backend a machine reaches only when the APIC
	 * timer cannot be used would otherwise be run by no boot at all.
	 */
	forced_lapic = boot_flag('T');
	forced_hpet = boot_flag('H');
	task_panic_armed = boot_flag('t');
	{
		uint64_t	v;

		/* #1026: every processor's tick kept on, for an A/B on one
		 * binary. */
		tick_idle_asked = boot_value("idle_tick", &v) == 1 && v != 0;

		/* #1027: a thread's slice, for a comparison of lengths. */
		if (boot_value("slice_us", &v) == 1) {
			if (v >= SCHED_SLICE_US_LEAST &&
			    v <= SCHED_SLICE_US_MOST)
				sched_slice_us = (unsigned) v;
			printf("clock_event: a thread's slice is of %u us%s "
			       "(slice_us, #1027)\n", sched_slice_us,
			       sched_slice_us == v ? "" :
			       ", what was asked for being out of bounds");
		}
	}

	ops = (const struct clock_event_ops *) 0;
	for (i = 0; i < sizeof(backends) / sizeof(backends[0]); i++) {
		const struct clock_event_ops *b = backends[i];
		int usable = b->probe();

		if (forced_hpet && b != &hpet_event_ops) {
			printf("clock_event: %s %s, skipped by -H\n",
			       b->name, usable ? "available" : "unavailable");
			continue;
		}
		if (forced_lapic && b == &tscdl_ops) {
			printf("clock_event: %s %s, skipped by -T\n",
			       b->name, usable ? "available" : "unavailable");
			continue;
		}
		printf("clock_event: %s %s\n",
		       b->name, usable ? "available" : "unavailable");
		if (usable && ops == (const struct clock_event_ops *) 0)
			ops = b;
	}

	if (ops == (const struct clock_event_ops *) 0) {
		/*
		 * Loud, and not a fallback.  A kernel whose clock never fires
		 * boots, runs the first thread and then stops scheduling --
		 * which on the console is indistinguishable from a hang, and
		 * that is precisely the failure #459 exists to end.
		 */
		panic("clock_event: no usable timer backend — the scheduler "
		      "would never preempt anything (#459)");
	}

	if (ops->start)
		ops->start(vector);

	/*
	 * #593: whether the APIC timer keeps counting in the deep C-states
	 * (ARAT, CPUID.06H:EAX[2]).  Without it a processor sleeping deeper
	 * than C1 loses its tick, and needs a timer outside its core to wake it
	 * -- the HPET's broadcast.  Printed so the question is answered per
	 * machine rather than assumed: the idle loop only halts today, and C1
	 * keeps the APIC timer counting whatever this says.
	 */
	{
		uint32_t a, b, c, d;

		cpuid(0, &a, &b, &c, &d);
		if (a >= 6) {
			cpuid(6, &a, &b, &c, &d);
			printf("clock_event: the APIC timer %s in deep C-states "
			       "(ARAT, CPUID.06H:EAX[2] = %u); the idle loop "
			       "halts, in C1 (#593)\n",
			       (a & 4) ? "keeps counting" : "STOPS",
			       (a >> 2) & 1);
		} else {
			printf("clock_event: CPUID has no leaf 6, so nothing "
			       "says whether the APIC timer counts in deep "
			       "C-states; the idle loop halts, in C1 (#593)\n");
		}
	}

	printf("clock_event: using %s at %u Hz (%llu ns per tick)\n",
	       ops->name, event_hz, (unsigned long long) tick_ns);
}

void
clock_event_setup_cpu(void)
{
	unsigned	cpu = cpu_number();

	if (ops)
		ops->setup(event_vector);
	if (cpu < NCPUS)
		tick_idle[cpu].seen = rdtsc();		/* #1122 */
}

int
clock_event_arm_ns(uint64_t ns)
{
	return ops ? ops->arm(ns) : 0;
}

int
clock_event_arm_tick(void)
{
	return clock_event_arm_ns(tick_ns);
}

void
clock_event_stop(void)
{
	if (ops)
		ops->stop();
}

/* #1024: the vector every processor's tick arrives on. */
unsigned
clock_event_vector(void)
{
	return event_vector;
}

/*
 * #1024: what the machine keeps time by, for host_info(HOST_TIME_INFO) --
 * the TSC's rate the backends arm by, the tick's rate and the backend.
 */
void
machine_time_info(struct machine_time_info *t)
{
	t->tsc_hz = tsc_hz();
	t->hz = event_hz;
	t->backend = ops == &tscdl_ops ? HOST_TIME_BACKEND_TSC_DEADLINE
		   : ops == &lapic_ops ? HOST_TIME_BACKEND_LAPIC
		   : ops == &hpet_event_ops ? HOST_TIME_BACKEND_HPET
		   : HOST_TIME_BACKEND_NONE;
}

/*
 * #1024: what one arm of this processor's timer costs, in its TSC's counts:
 * the backend's own arm, which the end of every tick calls, timed `n' times
 * into `cycles' with interrupts off.  Each is a second out, so none fires,
 * and the deadline that was armed before them is armed again after, with
 * due_tsc[] as it was, so that the tick neither moves nor counts from the
 * measurement: a deadline that went by meanwhile fires at once, late and not
 * lost.  Answers how many it timed, and the processor in *on_cpu: 0 on the
 * HPET's broadcast, whose deadline is not this processor's own, or with no
 * TSC rate to arm by.  The processor is read with interrupts off, where the
 * thread can no longer move.
 */
unsigned
clock_event_arm_cost(uint64_t *cycles, unsigned n, unsigned *on_cpu)
{
	unsigned	cpu, i;
	uint64_t	rate = tsc_hz(), saved, now, t0, left;

	if ((ops != &tscdl_ops && ops != &lapic_ops) || rate == 0)
		return 0;

	percpu_intr_disable();
	cpu = cpu_number();
	if (cpu >= NCPUS) {
		percpu_intr_enable();
		return 0;
	}
	*on_cpu = cpu;
	saved = due_tsc[cpu];
	for (i = 0; i < n; i++) {
		t0 = rdtsc_ordered();
		(void) ops->arm(NS_PER_SEC);
		cycles[i] = rdtsc_ordered() - t0;
	}
	now = rdtsc();
	left = saved > now ? saved - now : 0;
	due_tsc[cpu] = 0;
	if (saved == 0)
		(void) ops->arm(tick_ns);
	else
		(void) ops->arm(left == 0 ? 1
			: (left / rate) * NS_PER_SEC
			  + ((left % rate) * NS_PER_SEC) / rate);
	due_tsc[cpu] = saved;
	timer_sooner(cpu);	/* #1025: and the queue's or a slice's end */
	percpu_intr_enable();
	return n;
}

/*
 * #1026: and what one stop of this processor's tick and its return cost, timed
 * the same way: tick_stop() and tick_restart(), as an idle stretch of a tick
 * or more calls them, the queue's look and the timer's arms in them.  Each
 * with interrupts off, and on again between one and the next, for the tick
 * that falls due there; one that falls due between a stop and its return is
 * skipped, as any that an idle processor sleeps through.  0 where no processor
 * stops its tick.
 */
unsigned
clock_event_idle_cost(uint64_t *cycles, unsigned n, unsigned *on_cpu)
{
	unsigned	cpu, i;
	uint64_t	t0;

	if (clock_event_tick_kept() != 0)
		return 0;
	for (i = 0; i < n; i++) {
		percpu_intr_disable();
		cpu = cpu_number();
		if (cpu >= NCPUS) {
			percpu_intr_enable();
			return 0;
		}
		*on_cpu = cpu;
		t0 = rdtsc_ordered();
		tick_stop(cpu);
		tick_restart(cpu);
		cycles[i] = rdtsc_ordered() - t0;
		percpu_intr_enable();
	}
	return n;
}

/*
 * #594, #593: the tick leaves a clock the watchdog has named -- the TSC, or
 * the HPET's counter.
 *
 * Every processor has to do it for itself -- each has its own timer, or its
 * own deadline in the HPET's broadcast -- so this processor does, and then
 * asks the others by cross-call.  Each one, with interrupts off: takes its
 * deadline out of the old backend, sets up the new one and arms one tick.  A
 * processor that was inside its tick handler when the backend changed
 * finished that handler first (interrupts are off in it) and re-armed the old
 * backend one last time; the cross-call arrives after, and replaces it.
 *
 * ⚠️ The cross-call, not "each processor notices at its next tick".  The next
 * tick is a deadline on the clock that has just been found wrong, and a clock
 * that stopped would never deliver it: the processor would lose its clock for
 * good.
 *
 * ⚠️ Called BEFORE the named clock's rate is withdrawn (tsc_distrust()), never
 * after: until every processor has answered, some may still re-arm the old
 * backend, and tscdl_arm() with a rate of zero refuses -- a processor whose
 * re-arm is refused has no clock.  ipi_call_others() returns only when all
 * have done it.
 *
 * The first other backend in the preference order that probes usable, and
 * its start() before anything is pointed at it.  Processors not yet online
 * set themselves up with `ops' when they arrive, which by then is the new one.
 * If none can take the tick, it stays where it is, and the caller says so.
 */
static const struct clock_event_ops *leaving;

static void
clock_event_resetup(void *arg)
{
	unsigned	cpu = cpu_number();

	(void) arg;
	/* #1026: the tick back first, its skipped ones counted by the clock
	 * that it had; an idle processor stops the new one if it can. */
	if (cpu < NCPUS && tick_idle[cpu].off)
		tick_restart(cpu);
	leaving->stop();
	ops->setup(event_vector);
	(void) ops->arm(tick_ns);
	timer_sooner(cpu);		/* #1025, #1027 */
}

static int
clock_event_leave(const struct clock_event_ops *from)
{
	const struct clock_event_ops	*to = 0;
	unsigned			i;

	if (ops != from)
		return CLOCK_EVENT_NOT_ON;
	for (i = 0; i < sizeof(backends) / sizeof(backends[0]); i++)
		if (backends[i] != from && backends[i]->probe()) {
			to = backends[i];
			break;
		}
	if (to == 0)
		return CLOCK_EVENT_NOWHERE_TO_GO;

	if (to->start)
		to->start(event_vector);

	disable_preemption();
	leaving = from;
	ops = to;
	barrier();

	percpu_intr_disable();
	clock_event_resetup((void *) 0);
	percpu_intr_enable();

	ipi_call_others(clock_event_resetup, (void *) 0);
	enable_preemption();

	return CLOCK_EVENT_LEFT;
}

int
clock_event_leave_tsc(void)
{
	return clock_event_leave(&tscdl_ops);
}

int
clock_event_leave_hpet(void)
{
	return clock_event_leave(&hpet_event_ops);
}

const char *
clock_event_name(void)
{
	return ops ? ops->name : "none";
}

unsigned
clock_event_hz(void)
{
	return event_hz;
}

uint64_t
clock_event_tick_ns(void)
{
	return tick_ns;
}

uint64_t
clock_event_interrupts(unsigned cpu)
{
	return cpu < NCPUS ? timer_interrupts[cpu] : 0;
}

uint64_t
clock_event_programs(unsigned cpu)
{
	return cpu < NCPUS ? timer_programs[cpu] : 0;
}

uint64_t
clock_event_callout_interrupts(unsigned cpu)
{
	return cpu < NCPUS ? callout_interrupts[cpu] : 0;
}

uint64_t
clock_event_callouts_for_nothing(unsigned cpu)
{
	return cpu < NCPUS ? callout_for_nothing[cpu] : 0;
}

/*
 * Read from another processor, as `cpu' last wrote it: a 64-bit load, which
 * x86-64 does in one, and volatile, so that a caller's loop reads it again.
 */
uint64_t
clock_event_armed_tsc(unsigned cpu)
{
	return cpu < NCPUS ? *(volatile uint64_t *) &armed_tsc[cpu] : 0;
}

/* ------------------------------------------------------- burn-in ------- */

/*
 * Does the clock keep time, and for how long does it keep keeping it?
 *
 * `first tick arrived' proves the wire; it says nothing about the rate.  And
 * the rate cannot be measured from the ordinary boot, because this kernel
 * currently stops at bootstrap_create (#422) within a few milliseconds of
 * starting its first thread -- less than one tick.  So the measurement gets a
 * boot of its own, under -C, before the machine-independent kernel is entered.
 *
 * ⚠️ Its own handler, which does NOT call hertz_tick().  There is no current
 * thread here to charge time to, and calling it would be measuring a crash.
 * What this checks is everything below hertz_tick -- arm, deliver, re-arm --
 * against the TSC, which is a different counter driven by a different thing
 * than the APIC bus clock, so their agreement is evidence rather than a
 * tautology.
 */
static volatile unsigned long	burnin_ticks;

/*
 * #612: the handler re-arms only while the burn-in runs.  The burn-in now
 * gives interrupts back as it found them -- on, on the boot path -- and a tick
 * that fired between its `cli' and the stop is delivered then, to this
 * handler, which is the vector's until machine_init() installs the real one.
 * Re-arming from there would keep the timer running into setup_main(), where
 * machine_init() counts on nothing being able to tick yet.
 */
static volatile int		burnin_running;

static void
burnin_handler(struct trap_frame *frame)
{
	(void) frame;
	burnin_ticks++;
	if (!trap_in_replay())		/* #748: see clock_event_tick() */
		lapic_eoi();
	if (burnin_running)
		(void) clock_event_arm_tick();

	/*
	 * No preemption level to give back (#718).  trap.c calls an external
	 * vector's handler with no disable_preemption() around it, and this
	 * one raises none, so the re-enable that was here released a level
	 * nobody had raised: 200 times in a two-second burn-in, which left
	 * processor 0 at -200 for the rest of the boot.  clock_event_tick()
	 * has the pair because it raises the level itself.
	 */
}

/*
 * #1122: and the rate is judged, half a second at a time.  It was printed and
 * no more: a tick a fifth slow, 833 per mille, passed.  Not the whole of it
 * against the TSC, as a host that does not run its guest for a while takes
 * ticks from any clock -- the ones that go by while an interrupt waits are
 * lost, on hardware too.  But a rate that is off is off in every half second,
 * and what the host does is not: so one of them within a tenth is enough.
 */
#define BURNIN_HALF(ticks)	((ticks) / 2)
#define BURNIN_OFF(half)	((half) / 10)

void
clock_event_burnin(unsigned seconds)
{
	uint64_t	t0, t1, expect, got, half, next;
	unsigned long	want = (unsigned long) event_hz * seconds;
	unsigned long	owed = BURNIN_HALF(event_hz), counted = 0;
	unsigned long	n, off, nearest = 0, least = ~0UL;
	int		was_on = interrupts_enabled();

	if (tsc_hz() == 0) {
		printf("clock_event: burn-in skipped — no calibrated TSC to "
		       "check the tick against, and checking a timer against "
		       "itself proves nothing\n");
		return;
	}

	trap_set_handler(event_vector, burnin_handler);
	clock_event_setup_cpu();
	burnin_ticks = 0;
	burnin_running = 1;

	t0 = rdtsc();
	if (!clock_event_arm_tick()) {
		burnin_running = 0;
		printf("clock_event: burn-in could not arm %s\n",
		       clock_event_name());
		return;
	}

	/*
	 * Interrupts on, and a bounded wait.  Bounded against the TSC and not
	 * against the tick count, because the failure being looked for is
	 * exactly "the tick stops arriving" -- a loop that waited for ticks
	 * would hang on the bug instead of reporting it.
	 */
	__asm__ __volatile__("sti");
	expect = tsc_hz() * (uint64_t) seconds;
	half = next = tsc_hz() / 2;
	do {
		cpu_pause();
		t1 = rdtsc();
		if (t1 - t0 >= next) {
			n = burnin_ticks - counted;
			counted += n;
			next += half;
			off = n > owed ? n - owed : owed - n;
			if (off < least) {
				least = off;
				nearest = n;
			}
		}
	} while (t1 - t0 < expect);
	__asm__ __volatile__("cli");

	burnin_running = 0;
	clock_event_stop();
	got = burnin_ticks;

	printf("clock_event: burn-in %s — %llu ticks in %u s, expected %lu "
	       "(%llu per mille), and %lu of %lu in the half second nearest to "
	       "its rate%s (#1122)\n",
	       clock_event_name(), (unsigned long long) got, seconds, want,
	       (unsigned long long) (want ? (got * 1000ULL) / want : 0),
	       nearest, owed, least <= BURNIN_OFF(owed) ? "" :
	       " -- WRONG: the tick does not keep the rate that it is asked "
	       "for, by the TSC");

	/*
	 * #598: and under remapping a timer that never fired is first a
	 * message an engine refused -- an HPET message through an entry that
	 * is absent (22h), names another source (26h), or an IO_PAGE_FAULT.
	 * The thread that reads refusals out does not exist yet, and the boot
	 * stops here, so the engines are asked now and the answer said first:
	 * the refusal, or that there was none.
	 */
	if (got == 0) {
		if (iommu_fault_report_now() == 0 && iommu_interrupts_remapped())
			printf("clock_event: burn-in: no engine recorded a "
			       "refusal (#598)\n");
		panic("clock_event: the timer armed and never fired — the "
		      "kernel would have no clock at all (#459)");
	}

	/*
	 * 🔴 Interrupts back as they were found (#612).  The `cli' above closes
	 * the measurement and used to be the end of it, so every caller got
	 * them back off: boot reaches here with them on, and at more than one
	 * processor setup_main()'s first cross-call, from pmap_steal_memory(),
	 * met ipi_call_others()'s check and stopped the boot.
	 */
	if (was_on)
		__asm__ __volatile__("sti");
}

/* ------------------------------------------------------- the tick ------ */

/*
 * The wire from the timer to the kernel (#459).
 *
 * This is what did not exist: hertz_tick() had zero callers on x86-64, so no
 * quantum was ever decremented, no AST was ever raised, and the scheduler --
 * up, and having run the first thread -- would never have taken a processor
 * back.
 *
 * ⚠️ THE FRAME MAY BE A STUB.  trap.h's contract: a handler reached through
 * an spl deferral is handed a frame with only `vector` valid; the interrupt it
 * stands for happened at a moment whose registers are gone.  This handler
 * reads cs and rip, so it must cope with their absence rather than believe
 * zeros -- a cs of zero would read as ring 0 and charge userland's time to the
 * kernel, quietly, forever.
 *
 * i386 solved the same problem with a per-CPU masked_pc[] captured when the
 * tick was deferred (hardclock.c).  Doing the same here means reaching into
 * the spl path, which belongs to #454; until then a replayed tick is counted
 * as kernel time with pc 0 AND COUNTED SEPARATELY, so the accounting says how
 * much of itself is approximate instead of hiding it.
 */
unsigned long	clock_tick_replayed[NCPUS];
unsigned long	clock_tick_delivered[NCPUS];

/*
 * Does the clock actually tick, and at the rate it claims?
 *
 * Asked because everything else here only shows that the code RUNS: the boot
 * reaching setup_main proves the timer was armed, not that a single interrupt
 * ever arrived.  A clock that is armed and silent looks exactly like a clock
 * that works until something needs preempting.
 *
 * Checked against the TSC, which is a different counter driven by a different
 * thing than the APIC's bus clock -- so agreement between them is evidence,
 * where the timer counting its own ticks would only be a tautology.
 *
 * One report per processor, at one second's worth of ticks.  Not repeated:
 * this answers "did it start and is the rate right", and a line per second
 * forever would bury every other message on the console.
 */
static unsigned long	selftest_ticks[NCPUS];
static uint64_t		selftest_tsc0[NCPUS];

/*
 * #594: every tick, per processor, and only counted -- unlike the self-test's
 * count above, which stops once the TSC has no rate, which is exactly when the
 * watchdog needs to ask whether every processor still has a clock.
 */
static volatile unsigned long	tick_count[NCPUS];

unsigned long
clock_event_ticks(unsigned cpu)
{
	return cpu < NCPUS ? tick_count[cpu] : 0;
}

/*
 * 🔥 RECORDED HERE, PRINTED SOMEWHERE ELSE, AND THAT IS NOT TIDINESS (#461).
 *
 * This used to call printf() directly, from the timer interrupt handler.  It
 * deadlocked the machine.
 *
 * printf() takes printf_lock.  A thread holding it can be interrupted -- the
 * timer is class 14, which arrives wherever the processor's level is below
 * SPLHI, as a thread's is while it holds printf_lock (#522, #717) -- and the
 * handler then reaches for the same lock, on the same processor, with IF
 * already cleared by the gate.  It waits for a lock that only it could release.
 * The other processors pile onto the same lock the next time any of them
 * prints, and the machine stops: four processors, one instruction, interrupts
 * off.  Measured at three boots in six of the #461 test; the mid-message
 * truncation in the log was the holder being caught in the act.
 *
 * A lock shared between thread context and interrupt context has to be taken
 * with interrupts off on BOTH sides, and printf_lock is not -- so the rule
 * that applies is the older and simpler one: a timer interrupt handler does
 * not print.  It leaves a note, and a thread reads it.
 *
 * The bits are published after the data with a write barrier, and read before
 * it with a read one, so a reader that sees the flag sees the numbers.
 */
#define CLOCK_REPORT_FIRST	0x1
#define CLOCK_REPORT_RATE	0x2

struct clock_report {
	volatile uint32_t	pending;
	uint64_t		elapsed;
};

static struct clock_report clock_report[NCPUS];

static void
clock_selftest(unsigned cpu)
{
	unsigned long	n;

	if (cpu >= NCPUS || tsc_hz() == 0)
		return;

	n = ++selftest_ticks[cpu];
	if (n == 1) {
		selftest_tsc0[cpu] = rdtsc();
		/*
		 * Two questions, not one, and the first has to be answered on
		 * its own: DID a tick arrive.  Reporting only a rate after a
		 * second of them means a boot that ends sooner says nothing --
		 * and silence there is indistinguishable from a clock that
		 * never ticked at all.
		 *
		 * Per processor, because the claim is per processor.  Scheduler
		 * accounting on 64 processors cannot be one CPU\'s business, and
		 * i386 shows what the alternative costs: its boot processor
		 * receives no LAPIC tick at all and takes its accounting from a
		 * device the whole machine shares.
		 */
		smp_wmb();
		clock_report[cpu].pending |= CLOCK_REPORT_FIRST;
		machine_idle_note();
		return;
	}
	/*
	 * The rate, over as many ticks as the boot lives long enough to give.
	 * A tenth of a second is enough to catch a rate that is wrong by a
	 * factor, which is the failure worth catching early; a full second is
	 * longer than this kernel currently runs before it stops at #422.
	 */
	if (n != (unsigned long) (event_hz / 10) + 1)
		return;

	clock_report[cpu].elapsed = rdtsc() - selftest_tsc0[cpu];
	smp_wmb();
	clock_report[cpu].pending |= CLOCK_REPORT_RATE;
	machine_idle_note();
}

/* ---------------------------------------------- the tick's windows ---- */

/*
 * #593: every processor's ticks against the TSC and the PM timer, in windows
 * of 1 s, then 10 s, then a minute -- whatever the backend, so that two
 * backends can be compared on one binary, -H against none.  The HPET's own
 * report says how late its comparator matched; this says whether each
 * processor got the ticks it was owed, which is the question for all three.
 *
 * Driven by the boot processor's tick, timed by the TSC -- or by the PM timer
 * when the TSC has no rate (#594) -- closed in the tick and printed by
 * clock_event_drain_reports().  The PM timer's total is added up a tick at a
 * time, because at 24 bits it wraps every 4.7 s; a gap between two ticks
 * longer than four seconds by the TSC makes that total no longer a time, and
 * the line says so.  With its tick stopped, by the interrupts that the boot
 * processor goes on taking (clock_event_master_looks()).
 *
 * #1026: what a processor is owed is a tick for each point of its schedule,
 * and it does not take those that come while it has nothing to run.  The line
 * says how many it took and how many it skipped, and judges the two together:
 * a clock that stopped under a thread takes none and skips none.
 *
 * #1026: and the timebase, which every wait and every clock is read from, over
 * the same window: within a tenth of the TSC, or it stood still -- a 32-bit
 * count whose base nobody took again does, for half of the time, and so does
 * everybody who would say so.  Not judged on the tick, which is what the
 * window counts.
 *
 * 🔴 AND A CLOCK THAT STOPPED IS SAID BEFORE A WINDOW CLOSES (#1122).  They
 * close a second, eleven and seventy-one after the first tick, and the first
 * is not judged by its count: a boot that ends sooner than eleven seconds, or
 * between two closes, was judged by nobody, and one in five of a sweep's was
 * such a boot.  And since a processor with nothing to run skips its ticks, one
 * that idles for most of a window holds more than half of them with a clock
 * that is dead.  So the points of its schedule that went by while its tick was
 * on, with no tick at them and none since that came late for them, are counted
 * for each processor (clock_event_ticks_missing()), and judged since boot: as a
 * window closes, in each report of the quiet census, which says what the window
 * now open has held, and as a machine that is asked to halt does.
 *
 * Judged from TICKS_GONE on.  A tick that comes late accounts for the ones it
 * stood for, but one that has not come yet does not: a host that has other work
 * holds a processor for a second and more -- 1.9 s at the most in nine thousand
 * boots of ours, on a machine that ran eight at a time.  And that is why the
 * first window's count is not judged: in one boot of a hundred there half of a
 * processor's first second went by so.
 */
#define TICKS_GONE	(3 * event_hz)

static struct {
	int		open;
	unsigned	index;
	uint64_t	tsc0, tsc_last, tb0;
	struct pm_total	pm;
	unsigned long	ticks0[NCPUS];
	uint64_t	skipped0[NCPUS];
} tw;

static struct {
	unsigned	index;
	uint64_t	tsc, pm, tb;
	int		pm_valid;
	unsigned long	ticks[NCPUS];
	uint64_t	skipped[NCPUS];
} tw_report;

static volatile int	tw_pending;
static unsigned		tw_dropped;
static unsigned		tw_next;	/* 0 its own line, c + 1 cpu c's */

/*
 * #1122: clock_event_ticks_missing(), and where it is a clock that stopped,
 * again until two ticks later: a machine that has just gone on after it was
 * held whole, by its host or in the debugger, has its ticks still to take.
 */
static uint64_t
ticks_gone(unsigned cpu)
{
	uint64_t	n = clock_event_ticks_missing(cpu), t0 = rdtsc();

	while (n >= TICKS_GONE && rdtsc() - t0 < 2 * tick_counts()) {
		cpu_pause();
		n = clock_event_ticks_missing(cpu);
	}
	return n;
}

static void
tick_window_open(uint64_t now)
{
	unsigned c;

	for (c = 0; c < NCPUS; c++) {
		tw.ticks0[c] = tick_count[c];
		tw.skipped0[c] = clock_event_ticks_skipped(c);
	}
	tw.tsc0 = tw.tsc_last = now;
	tw.tb0 = timebase_mono_ns();
	pm_total_open(&tw.pm);
	tw.open = 1;
}

static void
tick_window_account(void)
{
	uint64_t	rate = tsc_hz(), now = rdtsc(), want;
	unsigned	c;
	int		closed;

	if (!tw.open) {
		tick_window_open(now);
		return;
	}
	pm_total_step(&tw.pm, rate != 0 && now - tw.tsc_last > 4 * rate);
	tw.tsc_last = now;

	want = window_seconds(tw.index);
	if (rate != 0)
		closed = now - tw.tsc0 >= want * rate;
	else if (pmtimer_present())
		closed = tw.pm.sum >= want * PMTIMER_HZ;
	else
		return;		/* no clock to close a window by */
	if (!closed)
		return;

	if (!handoff_free(&tw_pending)) {
		tw_dropped++;
	} else {
		tw_report.index = tw.index;
		tw_report.tsc = now - tw.tsc0;
		tw_report.tb = timebase_mono_ns() - tw.tb0;
		tw_report.pm = tw.pm.sum;
		tw_report.pm_valid = pm_total_valid(&tw.pm);
		for (c = 0; c < NCPUS; c++) {
			tw_report.ticks[c] = tick_count[c] - tw.ticks0[c];
			tw_report.skipped[c] = clock_event_ticks_skipped(c) -
					       tw.skipped0[c];
		}
		handoff_publish(&tw_pending);
		machine_idle_note();
	}
	tw.index++;
	tick_window_open(now);
}

/* The window's own line. */
static void
tick_window_say(void)
{
	uint64_t	rate = tsc_hz(), ms, by_tsc;
	int		still = 0, back;
	struct line	l;

	/*
	 * Three states of the PM timer, and they are said apart: absent; a
	 * total a gap longer than its wrap made meaningless -- which is not
	 * the same as absent, and printing "no PM timer" for it would be the
	 * line lying about the machine; and a total that is a time.  Without
	 * a TSC rate the gap cannot be seen at all, and the line says that
	 * instead of vouching for the total.
	 */
	line_start(&l);
	put_s(&l, "clock_event: window ");
	put_u(&l, tw_report.index);
	put_s(&l, " on ");
	put_s(&l, clock_event_name());
	put_s(&l, ", ");
	if (rate != 0) {
		put_u(&l, tw_report.tsc * 1000 / rate);
		put_s(&l, " ms by the TSC, ");
	} else {
		put_s(&l, "the TSC has no rate, ");
	}
	if (!pmtimer_present()) {
		put_s(&l, "no PM timer");
	} else if (!tw_report.pm_valid) {
		put_s(&l, "the PM timer wrapped inside a gap between two ticks");
	} else {
		put_u(&l, tw_report.pm * 1000 / PMTIMER_HZ);
		put_s(&l, " ms by the PM timer");
		if (rate == 0)
			put_s(&l, ", which without a TSC rate cannot be "
				  "checked for a gap longer than its wrap");
	}
	back = (int64_t) tw_report.tb < 0;
	ms = (back ? 0 - tw_report.tb : tw_report.tb) / 1000000;
	put_s(&l, back ? ", -" : ", ");
	put_u(&l, ms);
	put_s(&l, " by the timebase");
	if (tw_dropped != 0)
		put_s(&l, "; windows were dropped while one waited to be "
			  "printed");
	put_s(&l, " (#593)");
	if (rate != 0 && timebase_resolution_ns() < tick_ns) {
		by_tsc = tw_report.tsc * 1000 / rate;
		still = back || ms < by_tsc - by_tsc / 10 ||
			ms > by_tsc + by_tsc / 10;
	}
	if (still)
		put_s(&l, " -- WRONG: every wait goes by the timebase, and it "
			  "did not go with the TSC (#1026)");
	/* #920: for the log, not the screen, but where there is a verdict */
	printf_log_only_if(!still, "%s\n", l.b);
}

/* And processor c's ticks in it. */
static void
tick_window_say_cpu(unsigned c)
{
	uint64_t	rate = tsc_hz();
	uint64_t	t = tw_report.ticks[c];
	uint64_t	skipped = tw_report.skipped[c];
	uint64_t	gone = ticks_gone(c);
	int		judged = 0;
	int		wrong = 1;
	uint64_t	permille = 0;
	struct line	l;

	line_start(&l);
	put_s(&l, "clock_event: cpu ");
	put_u(&l, c);
	put_s(&l, " took ");
	put_u(&l, t);
	put_s(&l, " ticks in window ");
	put_u(&l, tw_report.index);
	if (skipped != 0) {
		put_s(&l, ", and skipped ");
		put_u(&l, skipped);
		put_s(&l, " with nothing to run");
		t += skipped;
	}
	if (rate != 0 && tw_report.tsc != 0) {
		permille = t * 1000 * rate
			   / ((uint64_t) event_hz * tw_report.tsc);
		judged = 1;
		put_s(&l, ", ");
		put_u(&l, permille);
		put_s(&l, " per mille of nominal by the TSC");
	}
	if (pmtimer_present() && tw_report.pm_valid && tw_report.pm != 0) {
		uint64_t by_pm = t * 1000 * PMTIMER_HZ
				 / ((uint64_t) event_hz * tw_report.pm);

		if (!judged) {
			permille = by_pm;
			judged = 1;
		}
		put_s(&l, ", ");
		put_u(&l, by_pm);
		put_s(&l, rate != 0 ? " by the PM timer"
				    : " per mille of nominal by the PM timer");
	}

	/*
	 * A verdict, and only for a clock that STOPPED.  The numbers above are
	 * read rather than judged: a tick lost to a processor held past its
	 * deadline is a fact of emulation and of hardware alike.  But fewer
	 * than half the ticks a window holds is not a rate that is off, it is a
	 * clock that did not run -- ablations/593-unchecked.patch took every
	 * processor to 6 per mille for 43 s at a time, and the run was reported
	 * as passed, because nothing here said so.  Window 0 is not judged so:
	 * it opens before every processor has started to tick, and is short
	 * enough for a host to take half of it (#1122).  What is missing since
	 * boot is judged as any window closes.
	 */
	if (judged && tw_report.index > 0 && tick_count[c] == 0)
		put_s(&l, " -- WRONG: this processor is up and has never "
			  "ticked, its clock never started (#593)");
	else if (judged && tw_report.index > 0 && permille < 500)
		put_s(&l, " -- WRONG: fewer than half the ticks the window "
			  "holds, the clock stopped (#593)");
	else if (gone >= TICKS_GONE) {
		put_s(&l, " -- WRONG: ");
		put_u(&l, gone);
		put_s(&l, " since boot never came with its tick on, the clock "
			  "stopped (#1122)");
	} else
		wrong = 0;
	/* #920: a verdict is drawn, a count is for the log */
	printf_log_only_if(!wrong, "%s\n", l.b);
}

/*
 * The report a line at a time, and the next for whoever claims it next (#849):
 * the idle loop says one a pass, looking for a thread between two, and those of
 * all the processors that this kernel is built for are more than the console's
 * ring holds.  Nonzero when it has said one.
 */
static int
tick_window_piece(void)
{
	unsigned	c;

	if (!handoff_claim(&tw_pending))
		return 0;
	if (tw_next == 0)
		tick_window_say();
	else
		tick_window_say_cpu(tw_next - 1);

	/*
	 * Every processor that is up, and only those -- NOT "every processor
	 * that has ticked".  That was the test here, and it left out exactly
	 * the processor whose clock never started: under
	 * ablations/593-never-ticks.patch the lines named the other three and
	 * the run passed.  Up the way the debugger asks it (ddb.c): the slot is
	 * a processor and it is running.
	 */
	for (c = tw_next; c < NCPUS; c++)
		if (machine_slot[c].is_cpu && machine_slot[c].running)
			break;
	if (c == NCPUS) {
		tw_next = 0;
		handoff_release(&tw_pending);
	} else {
		tw_next = c + 1;
		handoff_publish(&tw_pending);
	}
	return 1;
}

/*
 * #1122: what the window now open has held so far, on the processor that closes
 * them, and the ticks that never came since boot, the most on any processor.  A
 * second and more of those are in every boot of a development kernel:
 * callout_test [7] has processor 1 lose its timer's interrupt, and found
 * (#1061).
 */
void
clock_event_missing_so_far(const char *who, int periodic)
{
	uint64_t	rate = tsc_hz(), most = 0, fewest = ~0ULL, open = 0, n;
	unsigned	c, most_cpu = 0, few_cpu = 0, index = 0;
	int		wrong;
	struct line	l;

	percpu_intr_disable();
	if (cpu_number() == (unsigned) master_cpu && tw.open && rate != 0) {
		index = tw.index;
		open = rdtsc() - tw.tsc0;
		for (c = 0; c < NCPUS; c++) {
			if (!machine_slot[c].is_cpu || !machine_slot[c].running)
				continue;
			n = tick_count[c] - tw.ticks0[c] +
			    clock_event_ticks_skipped(c) - tw.skipped0[c];
			if (n < fewest) {
				fewest = n;
				few_cpu = c;
			}
		}
	}
	percpu_intr_enable();
	for (c = 0; c < NCPUS; c++) {
		if (!machine_slot[c].is_cpu || !machine_slot[c].running)
			continue;
		n = ticks_gone(c);
		if (n > most) {
			most = n;
			most_cpu = c;
		}
	}
	wrong = most >= TICKS_GONE;

	line_start(&l);
	put_s(&l, who);
	if (open != 0 && fewest != ~0ULL) {
		put_s(&l, "the tick's window ");
		put_u(&l, index);
		put_s(&l, ", ");
		put_u(&l, open * 1000 / rate);
		put_s(&l, " ms so far: ");
		put_u(&l, fewest);
		put_s(&l, " ticks taken or skipped at the fewest, cpu ");
		put_u(&l, few_cpu);
		put_s(&l, "'s; ");
	}
	put_s(&l, "ticks that never came since boot: ");
	if (rate == 0) {
		put_s(&l, "not counted, the TSC has no rate");
	} else if (most == 0) {
		put_s(&l, "none");
	} else {
		put_u(&l, most);
		put_s(&l, " at the most, cpu ");
		put_u(&l, most_cpu);
		put_s(&l, "'s");
	}
	put_s(&l, " (#1122)");
	if (wrong)
		put_s(&l, " -- WRONG: with its tick on, its clock stopped");
	printf_log_only_if(periodic && !wrong, "%s\n", l.b);
}

int
clock_event_report_piece(void)
{
	unsigned	cpu;

	/*
	 * ⚠️ Thread context only.  This prints, and printing is exactly what the
	 * handler may not do -- calling this from an interrupt would put the
	 * deadlock back where it was found.
	 *
	 * Any processor may drain any other\'s: the numbers are written once by
	 * their owner and never changed, and the flag is what says they are
	 * there.  Cleared before printing rather than after, so that two
	 * processors draining at once produce one report rather than two.
	 */
	for (cpu = 0; cpu < NCPUS; cpu++) {
		uint32_t	bits = clock_report[cpu].pending;
		uint64_t	elapsed, expect;

		if (bits == 0)
			continue;

		smp_rmb();
		clock_report[cpu].pending &= ~bits;

		if (bits & CLOCK_REPORT_FIRST)
			printf("clock_event: cpu %u — first tick arrived (%s)\n",
			       cpu, clock_event_name());

		if ((bits & CLOCK_REPORT_RATE) == 0)
			return 1;

		elapsed = clock_report[cpu].elapsed;
		expect = tsc_hz() / 10;		/* a tenth of a second of it */

		/*
		 * Reported as a ratio in tenths of a percent rather than as a
		 * verdict.  A tolerance here would be a number invented at the
		 * desk: under TCG the guest\'s TSC and its emulated APIC are not
		 * driven by the same thing at all.  The number is printed so it
		 * can be READ.
		 */
		printf("clock_event: cpu %u — %u ticks took %llu TSC, a tenth of "
		       "a second is %llu (%llu per mille of nominal), backend "
		       "%s\n", cpu, event_hz / 10,
		       (unsigned long long) elapsed, (unsigned long long) expect,
		       (unsigned long long) (expect ? (elapsed * 1000ULL) / expect
						   : 0),
		       clock_event_name());
		return 1;
	}

	/*
	 * #1061: the timer interrupts each processor lost, as each was found --
	 * the first LOST_SAID of each, the census counting the rest.  Each note
	 * is said once: by whoever moves lost_said[] past it.
	 */
	for (cpu = 0; cpu < NCPUS; cpu++) {
		uint32_t	k = lost_count[cpu], s;

		smp_rmb();
		while ((s = lost_said[cpu]) < k && s < LOST_SAID)
			if (__sync_bool_compare_and_swap(&lost_said[cpu], s,
							 s + 1)) {
				clock_event_lost_say(cpu, s);
				return 1;
			}
	}

	/*
	 * #1061: and the backstop's silences mended.  Every processor's ticks,
	 * whatever the backend (#593).  And the HPET broadcast's own
	 * accounting, when it is the clock.
	 */
	return backstop_report_piece() || tick_window_piece() ||
	       hpet_event_report_piece();
}

void
clock_event_drain_reports(void)
{
	while (clock_event_report_piece())
		;
}

/*
 * -t's B (#688): held with interrupts on until A takes the panic, and then
 * never back -- the stop's interrupt takes this processor into halt_cpu() from
 * inside the loop.  Or let go, interrupts off again as the tick found them,
 * when the hold ran out with no A.
 */
static void
task_panic_hold(unsigned cpu, uint64_t t0)
{
	/*
	 * The first hold is said, so that a boot which ends with no panic
	 * tells "B was held and no A came" from "no B ever came" (#688).
	 * It is printed here, in the tick, unlike the reports that
	 * clock_event_drain_reports() prints later: a line that may come after
	 * the boot has ended cannot be read as absent.  This tick landed in a
	 * task's user code, so this processor holds no lock of the kernel's,
	 * and with interrupts still off nothing comes in on top of the printf.
	 * The time it takes comes out of the hold.
	 */
	if (task_panic_first == 0) {
		task_panic_first = t0;
		printf("clock_event: -t holds cpu %u in a task's code, its first "
		       "hold; the panic waits for another processor inside the "
		       "kernel on a task's thread (#688)\n", cpu);
	}
	interrupts_enable();
	while (task_panic_state == (int) cpu &&
	       rdtsc_ordered() - t0 < TASK_PANIC_HOLD_CYCLES)
		cpu_pause();
	if (__sync_bool_compare_and_swap(&task_panic_state, (int) cpu,
					 TASK_PANIC_NOBODY)) {
		interrupts_disable();
		if (rdtsc_ordered() - task_panic_first >= TASK_PANIC_GIVE_UP_CYCLES)
			panic("task_panic: asked for with -t, in a task's code on cpu "
			      "%u, and no other processor came inside the kernel "
			      "on a task's thread while one was held: the stop's way "
			      "is not asked (#688)", cpu);
		task_panic_rest = rdtsc_ordered() + TASK_PANIC_REST_CYCLES;
		return;
	}
	for (;;)
		cpu_pause();
}

void
clock_event_tick(struct trap_frame *frame)
{
	unsigned	cpu = cpu_number();
	boolean_t	usermode;
	vm_offset_t	pc;
	uint64_t	by = 0;

	/*
	 * #1061: how long after its deadline this interrupt came, the latest of
	 * them kept -- what clock_event_lost()'s second is measured against.  Of
	 * one that came now only: a replayed tick (frame->cs == 0) came when the
	 * level held it back, and its handler runs as the level drops.
	 */
	if (cpu < NCPUS && frame->cs != 0 && armed_tsc[cpu] != 0) {
		uint64_t	now = rdtsc(), armed = armed_tsc[cpu];

		if (now > armed && now - armed > lost_latest[cpu])
			lost_latest[cpu] = now - armed;
	}
	if (cpu < NCPUS)
		timer_interrupts[cpu]++;		/* #1027 */

	/*
	 * #1025: before this processor's tick -- the callouts due, and the end
	 * of a slice (#1027), and none of the tick's work, which waits for the
	 * tick's own deadline.
	 */
	if (cpu < NCPUS && !timer_tick_is_due(cpu, &by)) {
		clock_event_between_ticks(cpu, frame, by);
		return;
	}

	/*
	 * #1026: a tick that had fired already as its processor stopped it, and
	 * was waiting for its interrupts to be on.  It was not stopped in time,
	 * and this is a tick like any other.
	 */
	if (cpu < NCPUS && tick_idle[cpu].off)
		tick_idle_set(cpu, 0, due_tsc[cpu], 0);

	/*
	 * A real frame always has a code segment with the selector's index
	 * set; a stub frame is all zeros.  Distinguishing them on cs is exact
	 * here because no valid cs is zero -- a null selector cannot be the
	 * one that was executing.
	 */
	if (frame->cs == 0) {
		clock_tick_replayed[cpu]++;
		usermode = FALSE;
		pc = 0;
	} else {
		clock_tick_delivered[cpu]++;
		usermode = (frame->cs & 3) != 0;
		pc = (vm_offset_t) frame->rip;
		/* -t (#688), on a real frame: a replayed one does not know
		 * where its tick landed. */
		if (task_panic_armed && current_thread() != THREAD_NULL &&
		    current_thread()->task != kernel_task &&
		    percpu()->loaded_pmap != pmap_kernel()) {
			int	b = task_panic_state;
			uint64_t now = rdtsc_ordered();

			if (usermode) {
				if (now >= task_panic_rest &&
				    __sync_bool_compare_and_swap(&task_panic_state,
								 TASK_PANIC_NOBODY,
								 (int) cpu))
					task_panic_hold(cpu, now);
			} else if (b >= 0 && b != (int) cpu &&
				   __sync_bool_compare_and_swap(&task_panic_state, b,
								TASK_PANIC_FIRED))
				panic("task_panic: asked for with -t, on a task's "
				      "thread inside the kernel, with cpu %d held "
				      "in a task's code until the stop (#688)", b);
		}
	}

	/*
	 * Preemption held off ACROSS hertz_tick (#459).
	 *
	 * Not a precaution: hertz_tick() disables and re-enables preemption
	 * internally, and its re-enable reaches kernel_preempt_check() -- which
	 * context-switches.  From inside an interrupt handler that means the
	 * switch happens with IF clear and the frame on the interrupt stack,
	 * and this function never returns: the EOI below is never written and
	 * the timer is never re-armed, so the local APIC holds this vector's
	 * priority busy and not one further tick is ever delivered.
	 *
	 * Measured exactly so, three runs out of three: the first tick arrived,
	 * one thread was preempted into, and the processor was never
	 * interrupted again.  The AST check that follows this handler was
	 * called zero times, because the handler it follows never came back.
	 *
	 * i386 holds it off here for the same reason and says so at
	 * lapic_timer_handler; that comment was read this morning and its
	 * consequence was not.  The switch still happens -- it happens on the
	 * way OUT of the trap, where the frame is a real one and the hardware
	 * has already been put back.
	 */
	/*
	 * The debugger's console door (#428), before the tick's own work.
	 *
	 * Here because this is the one thing that runs on every processor at a
	 * fixed rate whatever else the machine is doing, which is exactly the
	 * property a way in has to have.  Before hertz_tick() rather than
	 * after, so that a machine wedged INSIDE the scheduler's own accounting
	 * can still be interrupted by an operator.
	 *
	 * ⚠️ Only the boot processor asks.  The UART is one device.
	 */
	if (cpu == (unsigned) master_cpu)
		ddb_poll_console(frame);

	disable_preemption();

	/*
	 * ⚠️ The full rip, not its low half.  #453 widened this argument to
	 * vm_offset_t, and i386 still has one call site casting it to
	 * natural_t -- harmless where they are the same width and a silent
	 * truncation to the low 32 bits here.
	 */
	hertz_tick(usermode, pc);

	/*
	 * 🔥 QSBR's THIRD CHECKPOINT, and it was never ported (#455).
	 *
	 * <kern/rcu.h> names three places a processor reports that it holds no
	 * read reference: a context switch, the idle loop, and this tick.  The
	 * first two are in kern/sched_prim.c and so arrived with the
	 * machine-independent tree; the third is machine-dependent -- i386 has
	 * it in hardclock.c -- and x86-64 had no equivalent at all.
	 *
	 * The tick is not a redundant third: it is the BACKSTOP, and it is the
	 * only one that covers a processor which neither switches nor idles.  A
	 * thread spinning in a tight loop is exactly that, and without this
	 * every grace period on the machine waits for it for ever.  Observed as
	 * a wedged bench with
	 *
	 *   urmach_rcu: WARNING cpu 5 not quiescent
	 *               (qs_seq=5 snap=5 depth=0 idle=0 running=1)
	 *
	 * -- depth ZERO, so the processor was not holding anything; it simply
	 * had no way to say so.
	 *
	 * ⚠️ Inside the preemption-disabled region and after hertz_tick(), which
	 * is where i386 puts it, and it reports nothing when the interrupted
	 * code was itself inside a read section -- the depth gate in
	 * urmach_rcu_quiescent_state() is what makes a tick landing mid-lookup
	 * safe.
	 */
	urmach_rcu_quiescent_state();

	/*
	 * And one step of the grace-period machine, so that deferred
	 * reclamation makes progress without anybody blocking in a grace
	 * period (#566).  It returns at once when nothing is queued.
	 */
	urmach_rcu_advance();

	/*
	 * 🔴 AND NOTHING FOR THE CONSOLE (#1147).  This drained the ring here,
	 * before the next tick is armed, since #567, on the word that it
	 * never waits for the transmitter and so cannot lengthen a tick by a
	 * device.  The device was the screen: each byte handed to the port was
	 * drawn there, inside the port's hold, and on GitHub's Intel 6975P-C
	 * runners under KVM a glyph sometimes cost 2.8 ms -- a drain of 186
	 * bytes held this handler 0.52 s, one 13.6 s, with the next tick
	 * unarmed, and every tick of it was lost to the clock.  Nor did it
	 * get out what nobody else would: a writer waits for the port and
	 * hands over the whole ring, and what is queued with no flush after it
	 * goes with the next writer or an idle processor's drain.
	 */

	if (cpu < NCPUS) {
		tick_count[cpu]++;
		tick_idle[cpu].seen = rdtsc();		/* #1122 */
	}
	clock_selftest(cpu);
	if (cpu == (unsigned) master_cpu)
		tick_window_account();

	/*
	 * #1025: this processor's callouts due by now -- the ones that only make
	 * a thread runnable run here, the others go to its softclock thread --
	 * and the queue's next event, which the timer is armed for below if it
	 * comes before the next tick.  After the tick is counted: a timebase
	 * kept at the tick (timebase=tick) counts the master's, and a queue run
	 * before the count read the tick before -- on the master every wait
	 * lasted a tick more, callout_test [5].  i386's hertz_tick() counts and
	 * then runs its queue, as here.
	 */
	if (cpu < NCPUS)
		in_clock_handler[cpu] = 1;
	callout_process(machine_callout_now());
	if (cpu < NCPUS)
		in_clock_handler[cpu] = 0;

	/*
	 * Acknowledge, then re-arm.
	 *
	 * In this order because they are not interchangeable: the APIC holds
	 * this vector's priority busy until the EOI, so arming first would
	 * schedule an interrupt that the APIC is still refusing to deliver.
	 *
	 * And re-arming is not optional the way it was under a periodic timer:
	 * a one-shot that nobody re-arms fires exactly once, which is a clock
	 * that ticks a single time and then a machine that looks hung.
	 *
	 * #748: and acknowledged only when the tick really arrived.  A tick a
	 * raised level held back was acknowledged when it was held, and this
	 * handler runs again for it from spl_replay() when the level drops; a
	 * second acknowledgement there dismissed whatever the processor had in
	 * service by then, which <trap/trap.h> says of trap_in_replay().
	 *
	 * #1027: and armed as the trap leaves, once the next thread is chosen,
	 * where the timer is armed by a deadline.
	 */
	if (!trap_in_replay())
		lapic_eoi();
	if (cpu >= NCPUS || !timer_by_deadline())
		(void) clock_event_arm_tick();
	else {
		(void) next_due_tsc(rdtsc(), tick_counts());
		if (tick_finds_idle() && !tick_wanted(cpu))
			tick_stop(cpu);			/* #1026 */
		else
			timer_owe(cpu);
	}
	if (cpu == (unsigned) master_cpu)
		backstop_tick();	/* #1061: is the backstop beating */
	machine_idle_poke();		/* #1026: what was noted for one idle */

	/*
	 * And the other half of the pair above (#461).
	 *
	 * 🔥 IT WAS MISSING, AND NOTHING COULD TELL.  #459 wrote the
	 * disable_preemption() above together with the paragraph explaining why
	 * it has to be there, and no matching re-enable.  While the primitive
	 * expanded to nothing, a missing nothing is still nothing: the leak was
	 * exactly as invisible as the mechanism.
	 *
	 * The moment the counter became real (#461) it grew by one per tick and
	 * never came back down, so trap_take_ast() -- which refuses to preempt
	 * above zero -- refused forever.  Measured: 1, then 221, then 440, then
	 * 660 over eight hundred million turns of a thread that should have
	 * been taken off the processor a thousand times.
	 *
	 * _no_check, deliberately, and for the reason the paragraph above
	 * gives: taking the switch HERE is the thing being avoided.  The AST is
	 * taken on the way out of the trap, where the frame is real and the
	 * hardware has been put back.
	 */
	enable_preemption_no_check();
}

/*
 * #1025: the TSC count at which the timebase will read `when', from the two
 * read now: what a backend arms by.  Off by the difference of the two clocks'
 * rates over the wait where the timebase is not on the TSC -- a callout's
 * interrupt that comes a little early finds it not due and is armed again.
 * And one that comes late is late by as much, which the next tick put an end
 * to until an idle processor had none (#1026): so four seconds at most there,
 * and the queue is looked at again.  An hour at most where the two are one
 * clock, so that nothing here can overflow.  0 with no TSC rate.
 */
static uint64_t
callout_ns_to_tsc(uint64_t when)
{
	uint64_t	rate = tsc_hz(), now_tsc, now_ns, d, most;

	if (rate == 0)
		return 0;
	now_tsc = rdtsc();
	now_ns = machine_callout_now();
	if (when <= now_ns)
		return now_tsc;
	d = when - now_ns;
	most = (timebase_on_tsc() ? 3600 : 4) * NS_PER_SEC;
	if (d > most)
		d = most;
	return now_tsc + (d / NS_PER_SEC) * rate
	       + ((d % NS_PER_SEC) * rate + NS_PER_SEC - 1) / NS_PER_SEC;
}

/*
 * Arm this processor's timer for its queue's next event if that comes before
 * what it is armed for, outside the clock's handler, as a callout is put on the
 * queue.  Interrupts held off or deferred by the caller.
 */
static void
clock_event_callout_arm(unsigned cpu)
{
	uint64_t	c;

	if (cpu >= NCPUS || ops == 0 || ops->arm_until == 0)
		return;
	c = callout_due_tsc[cpu];
	if (c != 0 && (armed_tsc[cpu] == 0 || c < armed_tsc[cpu]))
		(void) timer_arm_until(cpu, c, TIMER_FOR_CALLOUT);
}

/* ------------------------------------------- the end of a slice ------- */

/* Whether the timer is armed for a deadline, and not for a tick at a time. */
static int
timer_by_deadline(void)
{
	return ops != 0 && ops->arm_until != 0 && tsc_hz() != 0;
}

int
clock_event_by_deadline(void)
{
	return timer_by_deadline();
}

/*
 * How far ahead an interrupt of the clock's looks for the end of a slice.  A
 * little: an end so near is worth no interrupt of its own, and a slice as long
 * as a tick, begun as one ends the slice before, would have it each time.  Half
 * a tick where the tick alone ends a slice, which is at the nearest one then.
 */
#define SLICE_SLACK_US	50

static uint64_t
slice_slack(void)
{
	return machine_slice_counts(timer_by_deadline() ? SLICE_SLACK_US :
				    (unsigned) (tick_ns / 2000));
}

unsigned long
machine_slice_due(void)
{
	return rdtsc() + slice_slack();
}

/*
 * Whether the interrupt that has come is the tick's, by the deadline of the
 * tick and not by what the timer was armed for: a timer armed again for
 * something sooner may have fired already for what it was armed for before.
 * And by when a deadline has come, for the two others: now, or the timer's own
 * deadline where its clock is a little ahead of the TSC.  With the tick
 * stopped, an interrupt that comes with the timer armed for nothing is the tick
 * that was stopped too late.
 */
static int
timer_tick_is_due(unsigned cpu, uint64_t *by)
{
	uint64_t	now, armed = armed_tsc[cpu];

	if (!timer_by_deadline())
		return 1;
	now = rdtsc();
	if (armed > now && armed - now < tick_counts() / 16)
		now = armed;
	*by = now;
	if (tick_idle[cpu].off)
		return armed_for[cpu] == TIMER_FOR_TICK;
	return due_tsc[cpu] <= now;
}

/*
 * The timer armed for what comes first (#1027): the tick's deadline, the
 * queue's next event, or the end of the running thread's slice.  Interrupts
 * off.
 */
static void
timer_settle(unsigned cpu)
{
	uint64_t	first = due_tsc[cpu], c = callout_due_tsc[cpu];
	uint64_t	end = cpu_to_processor(cpu)->slice_end;
	unsigned char	what = TIMER_FOR_TICK;

	timer_owed[cpu] = 0;
	if (tick_idle[cpu].off) {
		timer_for_queue(cpu);
		return;
	}
	if (c != 0 && c < first) {
		first = c;
		what = TIMER_FOR_CALLOUT;
	}
	if (end != 0 && end < first) {
		first = end;
		what = TIMER_FOR_SLICE;
	}
	if (first == 0 || !timer_arm_until(cpu, first, what)) {
		(void) clock_event_arm_tick();
		timer_sooner(cpu);
	}
}

/*
 * The clock's interrupt is done, and its timer is to be armed: as the trap
 * leaves, or here from a replay, which leaves none.
 */
static void
timer_owe(unsigned cpu)
{
	if (trap_in_replay())
		timer_settle(cpu);
	else
		timer_owed[cpu] = 1;
}

void
clock_event_settle(void)
{
	unsigned	cpu = cpu_number();

	assert(!interrupts_enabled());
	if (cpu < NCPUS && timer_owed[cpu])
		timer_settle(cpu);
}

/*
 * The timer has just been armed for the tick, or for nothing: and for what
 * comes before, if anything does.  Interrupts off.
 */
static void
timer_sooner(unsigned cpu)
{
	uint64_t	end;

	if (cpu >= NCPUS)
		return;
	clock_event_callout_arm(cpu);
	end = cpu_to_processor(cpu)->slice_end;
	if (end != 0 && end < armed_tsc[cpu])
		(void) timer_arm_until(cpu, end, TIMER_FOR_SLICE);
}

/*
 * <machine/slice.h>: the slice of the thread that this processor runs, or is
 * about to switch to, ends somewhere else than it did.  At splsched.  The timer
 * is armed for that if it is armed for something later; and if the interrupt
 * that brought this processor here left it to be armed, it is armed for
 * whatever comes first.
 */
void
machine_slice_set(void)
{
	unsigned	cpu = cpu_number();
	uint64_t	end;
	int		enabled;

	if (cpu >= NCPUS)
		return;
	end = current_processor()->slice_end;
	if (!timer_owed[cpu] && (end == 0 || end >= armed_tsc[cpu]))
		return;
	enabled = interrupts_enabled();
	interrupts_disable();
	if (timer_owed[cpu])
		timer_settle(cpu);
	else if (end < armed_tsc[cpu])
		(void) timer_arm_until(cpu, end, TIMER_FOR_SLICE);
	if (enabled)
		interrupts_enable();
}

/* ----------------------------------- a processor with nothing to run ---- */

/* The tick's interval in TSC counts, as the backends' arm computes it. */
static uint64_t
tick_counts(void)
{
	uint64_t	rate = tsc_hz();

	return (tick_ns / NS_PER_SEC) * rate
	     + ((tick_ns % NS_PER_SEC) * rate) / NS_PER_SEC;
}

/* #1122: how many whole ticks lie between the two. */
static uint64_t
ticks_between(uint64_t from, uint64_t to)
{
	uint64_t	p = tick_counts();

	return p != 0 && from != 0 && to > from ? (to - from) / p : 0;
}

/* tick_idle[] and the schedule it is counted from, for a reader elsewhere. */
static void
tick_idle_set(unsigned cpu, uint32_t off, uint64_t due, uint64_t skipped)
{
	struct tick_idle	*t = &tick_idle[cpu];
	uint64_t		now = rdtsc();

	t->seq++;
	smp_wmb();
	due_tsc[cpu] = due;
	t->skipped += skipped;
	if (off)
		t->missing += ticks_between(t->seen, now);	/* #1122 */
	else
		t->seen = now;
	t->off = off;
	smp_wmb();
	t->seq++;
}

/* Whether the tick found its processor with nothing to run. */
static int
tick_finds_idle(void)
{
	processor_t	me = current_processor();

	return me->state == PROCESSOR_IDLE &&
	       current_thread() == me->idle_thread;
}

/*
 * Why no processor of this machine stops its tick, or null where one with
 * nothing to run does.  With the callout queues run at the tick
 * (clock_event_queue_at_the_tick()) the tick is what ends every wait.
 */
const char *
clock_event_tick_kept(void)
{
	return tick_idle_asked ? "idle_tick=1 on the command line"
	     : ops == 0 || ops->arm_until == 0
	     ? "the clock is the HPET's broadcast, which no processor arms"
	     : tsc_hz() == 0 ? "the TSC has no rate to arm a deadline by"
	     : clock_event_queue_at_the_tick() ? "the timebase counts the ticks"
	     : (const char *) 0;
}

int
clock_event_first_ticks(unsigned cpu)
{
	return cpu < NCPUS && selftest_ticks[cpu] <= event_hz / 10;
}

/*
 * What an idle processor still ticks for: asked at its tick, and each time it
 * goes to wait.
 *
 *   - no processor of the machine stops its tick (clock_event_tick_kept());
 *   - a test counts ticks, or waits for one (clock_event_tick_hold());
 *   - the first tenth of a second of them, which every processor takes: did a
 *     tick arrive, and is its rate right (clock_selftest());
 *   - a grace period that a callback queued here waits for, which moves a step
 *     at a tick (urmach_rcu_needs_tick()).
 */
static int
tick_wanted(unsigned cpu)
{
	return clock_event_tick_kept() != 0 || tick_held != 0 ||
	       clock_event_first_ticks(cpu) || urmach_rcu_needs_tick();
}

/*
 * With the tick stopped: the timer armed for this processor's queue alone, the
 * whole of it looked at (callout_next_event()), or for nothing where nothing
 * waits.  Interrupts off.
 */
static void
timer_for_queue(unsigned cpu)
{
	const struct clock_event_ops	*to;
	uint64_t			c;

	disable_preemption();
	in_clock_handler[cpu] = 1;
	callout_next_event();
	in_clock_handler[cpu] = 0;
	c = callout_due_tsc[cpu];
	if (c == 0 || !timer_arm_until(cpu, c, TIMER_FOR_CALLOUT)) {
		to = ops;
		if (to->disarm != 0)
			to->disarm();
		timer_is_armed(cpu, 0, TIMER_FOR_TICK);
	}
	if (lose_when_stopped[cpu] && clock_event_lose())
		lose_when_stopped[cpu] = 0;	/* callout_test [8]'s */
	enable_preemption_no_check();
}

/*
 * 🔑 THE TICK STOPPED, on a processor with nothing to run, its next deadline
 * in due_tsc[].  Interrupts off.  A callout that another processor puts on
 * this one's queue from here on brings its message, as ever, if it comes
 * before what the queue's look found.
 */
static void
tick_stop(unsigned cpu)
{
	tick_idle_set(cpu, 1, due_tsc[cpu], 0);
	tick_idle[cpu].stops++;
	timer_for_queue(cpu);
}

/*
 * 🔑 AND BACK, at the next point of the schedule it had: due_tsc[] was the
 * deadline of the first tick skipped, and each interval gone by since is
 * another.  The timer stays armed for the queue if that comes first.
 * Interrupts off.
 */
static void
tick_restart(unsigned cpu)
{
	uint64_t	p = tick_counts(), due = due_tsc[cpu], now, n = 0;

	if (p == 0 || due == 0) {
		/* no rate, or no schedule, to go on by: from now */
		tick_idle_set(cpu, 0, 0, 0);
		(void) clock_event_arm_tick();
		clock_event_callout_arm(cpu);
		return;
	}
	now = rdtsc();
	if (now >= due) {
		n = (now - due) / p + 1;
		due += n * p;
	}
	tick_idle_set(cpu, 0, due, n);
	tick_idle[cpu].longer = n != 0;
	if ((armed_tsc[cpu] == 0 || due < armed_tsc[cpu]) &&
	    !timer_arm_until(cpu, due, TIMER_FOR_TICK))
		(void) clock_event_arm_tick();
}

void
clock_event_idle(unsigned cpu)
{
	if (cpu >= NCPUS)
		return;
	if (tick_idle[cpu].off) {
		if (tick_wanted(cpu))
			tick_restart(cpu);
	} else if (tick_idle[cpu].longer && !tick_wanted(cpu))
		tick_stop(cpu);
}

void
clock_event_idle_exit(unsigned cpu)
{
	if (cpu >= NCPUS || !tick_idle[cpu].off)
		return;
	percpu_intr_disable();
	if (tick_idle[cpu].off)
		tick_restart(cpu);
	percpu_intr_enable();
}

int
clock_event_tick_off(unsigned cpu)
{
	return cpu < NCPUS && tick_idle[cpu].off != 0;
}

/*
 * Up to now: with the tick stopped, a tick for each point of the schedule that
 * has gone by since.
 */
uint64_t
clock_event_ticks_skipped(unsigned cpu)
{
	uint64_t		p = tick_counts(), n, due, now;
	uint32_t		seq, off;
	struct tick_idle	*t;

	if (cpu >= NCPUS)
		return 0;
	t = &tick_idle[cpu];
	do {
		while ((seq = t->seq) & 1)
			cpu_pause();
		smp_rmb();
		n = t->skipped;
		off = t->off;
		due = *(volatile uint64_t *) &due_tsc[cpu];
		smp_rmb();
	} while (t->seq != seq);
	if (off && p != 0 && due != 0) {
		now = rdtsc();
		if (now >= due)
			n += (now - due) / p + 1;
	}
	return n;
}

/*
 * #1122: and the ones that it was owed with its tick on and that never came: up
 * to the last stop, and since its last tick.  One that comes late takes back
 * the second part: it stands for those that went by as it waited.
 */
uint64_t
clock_event_ticks_missing(unsigned cpu)
{
	uint64_t		n, seen;
	uint32_t		seq, off;
	struct tick_idle	*t;

	if (cpu >= NCPUS)
		return 0;
	t = &tick_idle[cpu];
	do {
		while ((seq = t->seq) & 1)
			cpu_pause();
		smp_rmb();
		n = t->missing;
		off = t->off;
		seen = t->seen;
		smp_rmb();
	} while (t->seq != seq);
	return off ? n : n + ticks_between(seen, rdtsc());
}

/*
 * A cross-call to every other processor.  A reason to tick that comes from
 * elsewhere (tick_wanted()) finds an idle one asleep, and the call sends it
 * round its idle loop, which asks as it goes to wait again.  And one whose
 * timer is armed for its queue by a rate or a timebase that has changed since
 * is armed by the new one.
 */
static void
clock_event_look_again(void *arg)
{
	unsigned	cpu = cpu_number();

	(void) arg;
	if (cpu < NCPUS && tick_idle[cpu].off)
		timer_for_queue(cpu);
}

void
clock_event_rate_moved(void)
{
	disable_preemption();
	ipi_call_others(clock_event_look_again, (void *) 0);
	enable_preemption();
}

void
clock_event_tick_hold(void)
{
	(void) __sync_add_and_fetch(&tick_held, 1);
	clock_event_rate_moved();
}

void
clock_event_tick_release(void)
{
	(void) __sync_sub_and_fetch(&tick_held, 1);
}

/* Said once in a boot, with the other lines of its clock. */
void
clock_event_say_idle(void)
{
	const char	*why = clock_event_tick_kept();

	if (why != 0)
		printf("clock_event: every processor keeps its tick, with "
		       "nothing to run too: %s (#1026)\n", why);
	else
		printf("clock_event: a processor with nothing to run stops its "
		       "tick and wakes for its own next deadline (#1026)\n");
}

/*
 * What the boot processor's tick does for the whole machine, done with its
 * tick stopped by the interrupts that it goes on taking: its callouts', at
 * least two each second (recompute_priorities(), the TSC's watchdog), and the
 * backstop's.  The debugger's way in from the console; the window over every
 * processor's ticks, whose PM timer wraps every 4.7 s; and whether the
 * backstop beats.
 */
static void
clock_event_master_looks(struct trap_frame *frame)
{
	ddb_poll_console(frame);
	tick_window_account();
	backstop_tick();
}

/*
 * An interrupt of the timer's that is not the tick's.  The callouts due by `by'
 * run, the ones that only make a thread runnable here; then the running
 * thread's slice, if it is over by then, which looks for who is ready (#1027).
 * Then the timer is armed, for the queue alone with the tick stopped.
 * Preemption held off across it, for clock_event_tick()'s reason, and
 * acknowledged before the arm, for its other one.
 */
static void
clock_event_between_ticks(unsigned cpu, struct trap_frame *frame, uint64_t by)
{
	processor_t	me = cpu_to_processor(cpu);
	uint64_t	c = callout_due_tsc[cpu];
	int		queues = armed_for[cpu] == TIMER_FOR_CALLOUT &&
				 armed_tsc[cpu] <= by;

	if (queues)
		callout_interrupts[cpu]++;
	if (cpu == (unsigned) master_cpu && tick_idle[cpu].off)
		clock_event_master_looks(frame);	/* #1026 */
	disable_preemption();
	if (queues || (c != 0 && c <= by)) {
		in_clock_handler[cpu] = 1;
		if (callout_process(machine_callout_now()) == 0 && queues)
			callout_for_nothing[cpu]++;
		in_clock_handler[cpu] = 0;
	}
	by += slice_slack();
	if (me->slice_end != 0 && me->slice_end <= by)
		thread_slice_update(me, current_thread(), by);
	if (!trap_in_replay())
		lapic_eoi();
	if (tick_idle[cpu].off)
		timer_for_queue(cpu);			/* #1026: no tick */
	else
		timer_owe(cpu);
	enable_preemption_no_check();
}

/*
 * IPI_VECTOR_CALLOUT: another processor put a callout on this one's queue, or
 * its tick found this one's timer armed for a deadline gone by a second and
 * more (#1061, clock_event_lost_knock()).  Acknowledged first and only when it
 * really arrived, as the AST's is (#748); then the timer is looked at for an
 * interrupt it lost, and armed for the queue if that comes first.
 */
static void
clock_event_callout_message(struct trap_frame *frame)
{
	unsigned	cpu = cpu_number();

	(void) frame;
	if (!trap_in_replay())
		lapic_eoi();
	if (cpu < NCPUS) {
		callout_messages[cpu]++;
		(void) clock_event_lost(cpu, CLOCK_EVENT_LOST_BY_MESSAGE);	/* #1061 */
		clock_event_callout_arm(cpu);
	}
}

/*
 * #1061: whether this processor's timer lost its interrupt, and if it did,
 * the timer armed again and the loss noted.  Interrupts off, on `cpu'.
 *
 * One lost interrupt stopped a processor's clock for good.  The tick arms its
 * next deadline in its own handler, and clock_event_callout_arm() arms only
 * for a deadline sooner than the one armed, which after a lost one none is;
 * in #1061's boot the master's tick stopped 14 s in and nothing on its queue
 * ran for the 600 s after, and 1061-widen-master-tick-lost stops it so.
 *
 * Lost is armed for a deadline gone by a second and more, with no interrupt
 * for it held back by the level -- spl_defer() counts a tick it holds, and the
 * level's drop gives it back -- waiting in the APIC, or in service.  A second
 * and not a tick or two, because an interrupt can be late without being lost:
 * under TCG the timer is QEMU's, run by its main loop, which a loaded host can
 * hold while the deadline goes by with nothing in the APIC, and a timer armed
 * again takes the late interrupt away -- a new deadline replaces the old --
 * and says WRONG of a boot with nothing wrong.  How late one has come is kept
 * (lost_latest[]) and said, so that the second is measured against a number.
 *
 * Armed again for the next tick, and for the queue's next event or the end of a
 * slice if that comes first -- long due by now, and so at once.  With the tick
 * stopped (#1026) for the queue alone; and a timer armed for nothing has lost
 * nothing.  The note keeps what the timer's own register read:
 * IA32_TSC_DEADLINE, which the timer clears as it fires (SDM Vol. 3A
 * 253668-093US 13.5.4.1), so that 0 says a timer that fired and an interrupt
 * that never reached its handler, and the deadline still there a timer that
 * never fired; or the countdown, which reads 0 once it has run out.
 */
static int
clock_event_lost(unsigned cpu, unsigned by)
{
	struct percpu		*p;
	struct lost_note	*n;
	uint64_t		armed, now, rate = tsc_hz();
	uint32_t		k;
	uint8_t			v = event_vector;

	if (cpu >= NCPUS || rate == 0 || (ops != &tscdl_ops && ops != &lapic_ops))
		return 0;
	armed = armed_tsc[cpu];
	now = rdtsc();
	if (armed == 0 || in_clock_handler[cpu] || now <= armed ||
	    now - armed < rate)
		return 0;
	p = percpu();
	if (p->pending_ticks != 0 ||
	    (p->pending[v >> 6] & (1ULL << (v & 63))) != 0 ||
	    lapic_requested(v) || lapic_in_service(v))
		return 0;

	if (lost_asked[cpu]) {
		/* callout_test [7]'s, asked for: the test's, not the machine's */
		lost_asked[cpu] = 0;
		lost_asked_by[cpu] = (unsigned char) (by + 1);
	} else {
		k = lost_count[cpu];
		if (k < LOST_SAID) {
			n = &lost_note[cpu][k];
			n->late = now - armed;
			n->deadline = ops == &tscdl_ops;
			n->reg = n->deadline ? rdmsr(MSR_IA32_TSC_DEADLINE)
					     : lapic_timer_count();
			n->lvt = lapic_timer_lvt();
			n->level = p->ipl;
			n->armed_for = armed_for[cpu];
			n->by = (unsigned char) by;
		}
		smp_wmb();
		lost_count[cpu] = k + 1;
		machine_idle_note();
	}

	timer_owed[cpu] = 0;		/* an arm nobody made is made here */
	if (tick_idle[cpu].off)
		armed_tsc[cpu] = 0;
	else
		(void) clock_event_arm_tick();
	timer_sooner(cpu);
	return 1;
}

/*
 * #1061: the backstop's interrupt, on the boot processor (time/backstop.c):
 * its own timer looked at, as a message's handler looks at its processor's,
 * and every other processor whose timer went by a second ago sent its
 * message -- so that a loss on every processor at once, no tick left to send
 * one, is found too.  Its handler's context: interrupts off.
 */
void
clock_event_backstop_check(struct trap_frame *frame)
{
	unsigned	cpu = cpu_number();

	if (cpu >= NCPUS)
		return;
	(void) clock_event_lost(cpu, CLOCK_EVENT_LOST_BY_BACKSTOP);
	clock_event_lost_knock(cpu);
	if (tick_idle[cpu].off)
		clock_event_master_looks(frame);	/* #1026 */
}

/*
 * #1061: from the backstop's interrupt on the boot processor, a message for
 * its queue to every other processor up whose timer is armed for a deadline
 * gone by a second and more, one a second at most for each: its handler asks
 * clock_event_lost().  A processor that lost its interrupt has nothing of its
 * own that would find it: halted, it waits for an interrupt that never comes,
 * and running a thread that spins -- #1061's master ran one on
 * thread_switch() -- it may never enter the kernel again.  Sent from the
 * backstop alone, and not from every processor's tick as well: with a
 * backstop the ticks' messages found nothing it would not, and no boot could
 * fail without them.
 */
static void
clock_event_lost_knock(unsigned me)
{
	uint64_t	now, rate = tsc_hz();
	unsigned	c;

	if (rate == 0 || (ops != &tscdl_ops && ops != &lapic_ops))
		return;
	now = rdtsc();
	for (c = 0; c < NCPUS; c++) {
		uint64_t	a, k;

		if (c == me || !machine_slot[c].is_cpu || !machine_slot[c].running)
			continue;
		a = *(volatile uint64_t *) &armed_tsc[c];
		if (a == 0 || now <= a || now - a < rate)
			continue;
		k = lost_knocked[c];
		if (k != 0 && (now <= k || now - k < rate))
			continue;
		if (!__sync_bool_compare_and_swap(&lost_knocked[c], k, now))
			continue;
		lapic_send_ipi(cpu_to_apic(c), IPI_VECTOR_CALLOUT);
	}
}

/*
 * #1061: one lost interrupt, said in thread context: which processor, what
 * its timer was armed for, how long after its deadline it was found and by
 * what, what the timer's register read, its LVT and its level.  One printf
 * with no buffer of its own -- the kernel's sprintf() writes through one
 * static pointer (time/line.h) -- and under the console's 256 bytes (#802)
 * with every field at its widest.
 */
static void
clock_event_lost_say(unsigned cpu, uint32_t i)
{
	struct lost_note	*n = &lost_note[cpu][i];
	uint64_t		khz = tsc_hz() / 1000;
	static const char * const nth[LOST_SAID] = { "st", "nd", "rd", "th" };
	static const char * const what[] = { "tick", "callouts", "slice" };

	printf("clock_event: cpu %u's timer interrupt for its %s never came, "
	       "found %llu ms after its deadline %s; the %s %#llx%s; LVT %#x, "
	       "level %u; armed again, the %u%s time -- WRONG (#1061)\n", cpu,
	       what[n->armed_for],
	       (unsigned long long) (khz != 0 ? n->late / khz : 0),
	       n->by == CLOCK_EVENT_LOST_BY_MESSAGE ? "at a message" :
	       backstop_source() == BACKSTOP_RTC ? "by the RTC" : "by the 8254",
	       !n->deadline ? "countdown had" :
	       n->reg == 0 ? "timer fired, IA32_TSC_DEADLINE" :
	       "timer never fired, IA32_TSC_DEADLINE",
	       (unsigned long long) n->reg, n->deadline ? "" : " left",
	       n->lvt, n->level, i + 1, nth[i]);
}

/*
 * #1061, callout_test [7]: a loss asked for (<x86_64/time/clock_event.h>).
 * The timer is armed an hour on, which replaces the deadline it was armed for
 * and leaves armed_tsc[] at it, as an interrupt lost on its way leaves it; one
 * that had fired already waits in the APIC, and then nothing is lost, and the
 * timer is armed again for that deadline.
 */
int
clock_event_lose(void)
{
	unsigned	cpu = cpu_number();
	uint64_t	rate = tsc_hz();

	if (cpu >= NCPUS || rate == 0 || (ops != &tscdl_ops && ops != &lapic_ops) ||
	    armed_tsc[cpu] == 0)
		return 0;
	lost_asked_by[cpu] = 0;
	lost_asked[cpu] = 1;
	(void) ops->arm_until(rdtsc() + 3600 * rate);
	if (lapic_requested(event_vector)) {
		clock_event_lose_undo();
		return 0;
	}
	return 1;
}

unsigned
clock_event_lose_found(unsigned cpu)
{
	return cpu < NCPUS ? lost_asked_by[cpu] : 0;
}

void
clock_event_lose_when_stopped(void)
{
	unsigned	cpu = cpu_number();

	if (cpu >= NCPUS)
		return;
	lost_asked_by[cpu] = 0;
	lose_when_stopped[cpu] = 1;
}

void
clock_event_lose_undo(void)
{
	unsigned	cpu = cpu_number();

	if (cpu >= NCPUS)
		return;
	lose_when_stopped[cpu] = 0;
	if (!lost_asked[cpu])
		return;
	lost_asked[cpu] = 0;
	/* for the deadline it was armed for: gone by, it fires at once */
	(void) ops->arm_until(armed_tsc[cpu]);
}

/*
 * #1061: the census's numbers -- the interrupts `cpu''s timer lost so far,
 * and the latest one came after its deadline, in microseconds.
 */
uint32_t
clock_event_lost_so_far(unsigned cpu)
{
	return cpu < NCPUS ? lost_count[cpu] : 0;
}

uint64_t
clock_event_latest_us(unsigned cpu)
{
	uint64_t	mhz = tsc_hz() / 1000000;

	return cpu < NCPUS && mhz != 0 ? lost_latest[cpu] / mhz : 0;
}

/*
 * #1025: the callout queues' clock (<kern/callout.h>) -- the timebase's time
 * since its start and one count of its source (#318), through the floor that
 * URMACH_MONOTONIC_CLOCK and REALTIME_CLOCK are read through (clock_dev.c's
 * urmach_monotonic_ns()): the clock a program reads, so that no wait ends
 * before its time by that clock where the processors' counters differ a
 * little.  Read here and only here: callout_when() and urmach_wait_until()
 * take a wait's deadline from it, the clock's interrupts run the queue by it,
 * and callout_ns_to_tsc() arms a deadline from it.
 */
uint64_t
machine_callout_now(void)
{
	return urmach_monotonic_ns();
}

uint64_t
machine_callout_resolution(void)
{
	return timebase_resolution_ns();
}

/*
 * `cpu''s queue wants an interrupt by `latest' (FreeBSD's cpu_new_callout()),
 * under that queue's lock: its timer armed for it now if this is `cpu' and
 * not inside its clock's handler, which arms it when it is done; told by
 * IPI_VECTOR_CALLOUT if it is another processor.  At FreeBSD's end of the
 * window, `latest', where the deadlines and the precisions that the queue's
 * look joined end; UINT64_MAX is never, nothing waits (#1026).  `earliest' is
 * asked by no timer here: FreeBSD's gives it to the hardware that can choose.
 *
 * ⚠️ On the HPET's broadcast, or with no TSC rate, nothing is armed: the
 * queue runs at its processor's tick, as on a machine with no timebase.
 */
/*
 * Whether the callout queues run at the tick, no processor arming its timer
 * for its queue: a callout then runs at its processor's first tick at or past
 * its deadline.  So with the HPET's broadcast, whose comparators no processor
 * arms for itself; with no TSC rate to arm a deadline by; and on a timebase
 * that counts ticks (timebase=tick), which reads a deadline between two ticks
 * only at the second -- a timer armed between them came, found nothing due by
 * the tick the timebase still read, and was armed again as far past it: 68
 * interrupts for nothing in callout_test [2]'s eight sleeps of 1 ms at entry
 * 79, each sleep ending at a tick all the same (#1025, decided 13/12).
 */
static int
clock_event_queue_at_the_tick(void)
{
	return ops == 0 || ops->arm_until == 0 || tsc_hz() == 0 ||
	       timebase_resolution_ns() >= tick_ns;
}

boolean_t
machine_callout_at_the_tick(void)
{
	return clock_event_queue_at_the_tick();
}

void
machine_callout_new(int cpu, uint64_t latest, uint64_t earliest)
{
	uint64_t	t;

	(void) earliest;
	if (cpu < 0 || cpu >= NCPUS)
		return;
	if (clock_event_queue_at_the_tick()) {
		callout_due_tsc[cpu] = 0;	/* nor a message to arm one */
		return;
	}
	if (latest == UINT64_MAX) {
		callout_due_tsc[cpu] = 0;
		return;
	}
	t = callout_ns_to_tsc(latest);
	if (t == 0)
		return;
	callout_due_tsc[cpu] = t;
	if ((unsigned) cpu == (unsigned) cpu_number()) {
		if (!in_clock_handler[cpu])
			clock_event_callout_arm((unsigned) cpu);
	} else if (machine_slot[cpu].running) {
		__sync_synchronize();	/* the deadline before the message */
		lapic_send_ipi(cpu_to_apic((unsigned) cpu),
			       IPI_VECTOR_CALLOUT);
	}
}
