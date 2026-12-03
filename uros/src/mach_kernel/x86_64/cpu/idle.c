/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What a processor with nothing to do does (#461).
 *
 * Until this file the answer was "spin".  <x86_64/power_save.h> answered
 * POWER_SAVE 0, which was the honest answer while there was no idle path here
 * at all -- and the header said so, and said it would flip in the same change
 * that gave the target one.  This is that change: the application processors
 * are in the scheduler now, and three of them turning a `pause' loop at full
 * rate is not a machine at rest.
 *
 * ── THE ONE THING THAT CAN GO WRONG ──────────────────────────────────
 *
 * A halted processor wakes for an interrupt and for nothing else, so the
 * scheduler has to knock when it gives one work.  Between the knock and the
 * halt there is a window: the idle loop finds nothing to run, the dispatcher
 * publishes a thread and knocks, the interrupt is taken and returns, and only
 * then does the processor halt -- against a doorbell that has already rung.
 * It sleeps until something else happens to it, which on an otherwise idle
 * machine may be never.
 *
 * Two halves close it, and they are the two halves of a Dekker pair:
 *
 *   this side	 raises `halted', fences, and only then re-reads the places
 *		 work can appear.  The re-read is the point: if the dispatcher
 *		 published before the fence, this sees it and does not halt.
 *
 *   that side	 publishes the work, fences, and only then reads `halted'.  If
 *		 it publishes after this side's re-read, then this side has
 *		 already raised the flag, so the knock is sent.
 *
 * The fence is a real one.  x86 keeps stores in order and loads in order, and
 * it does NOT keep a store ahead of a later load -- which is exactly the
 * ordering both halves depend on, and the only case on this architecture
 * where a barrier instruction is actually required rather than decorative.
 *
 * And the halt itself is `sti; hlt' as one step, because x86 does not
 * recognise an interrupt between those two instructions.  Enabling and then
 * halting as two statements would reopen the window inside the code that
 * exists to close it.
 */

#include <stdint.h>

#include <kern/ast.h>			/* need_ast */
#include <kern/cpu_number.h>
#include <kern/processor.h>
#include <kern/thread.h>		/* THREAD_NULL */
#include <cpu/quiet_census.h>		/* #476: who never ran */
#include <mach/machine.h>		/* machine_info.avail_cpus */

#include <cpu/ipi.h>
#include <cpu/regs.h>
#include <time/clock_event.h>	/* #461: say what the ticks recorded */
#include <cpu/smp.h>			/* real_ncpus */
#include <power_save.h>
#include <sync/barrier.h>
#include <cpu/percpu.h>		/* #526: raised_by, raised_on */
#include <cpu/spl.h>			/* #526: splget */
#include <ddb/ksym.h>			/* #526: the raise, by name */
#include <kern/misc_protos.h>		/* printf */
#include <trap/trap.h>			/* #617: thread_return_ast_report */

/*
 * How many fruitless passes of the idle loop before halting.
 *
 * Not zero, because entering and leaving a halt is not free and a processor
 * that is about to be given work would pay it for nothing.  Not large, because
 * every pass is a processor kept awake for a thread that is not coming.  The
 * number is a spin length, not a duration: what it buys is the case where work
 * arrives within a few microseconds of the last thread blocking, which is the
 * common shape in a microkernel where a server replies almost immediately.
 */
#define IDLE_HLT_GRACE		64

/*
 * Cache-line apart, and per processor by index rather than through %gs.
 *
 * The per-CPU block would be the natural home for everything else here, and is
 * the wrong home for this: `halted' is read by OTHER processors, which reach a
 * block only through their own segment base.  State that crosses processors
 * lives where every processor can address it.
 *
 * Padded because the dispatcher writes one line while the halting processor
 * writes another, and two of them in one line would trade a wake-up for an
 * invalidation on every pass.
 */
struct idle_state {
	volatile uint32_t	halted;
	uint32_t		dry;
	uint64_t		naps;		/* times this one halted */
	uint32_t		said_level;	/* #526: said once */
	uint32_t		found_level;	/* #526: the first level found */
	uint64_t		found_by;	/* ... the raise that left it */
	void			*found_on;	/* ... and on which thread */
	uint32_t		levels_found;	/* #526: how many times */
	uint8_t			pad[64 - 44];
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct idle_state) == 64,
	       "struct idle_state is one cache line");

static struct idle_state idle_state[NCPUS];

/*
 * What a processor's wakeups of idle processors found (#738): an IPI because
 * the target was halted, none because it was still polling, none because it
 * was the waker's own.  Written only by the waker, on a line of its own, so
 * that counting writes nothing to the line of the target's `halted', which
 * every waker of that target reads.
 */
struct idle_wakes {
	uint64_t	knocks;		/* an IPI: the target was halted */
	uint64_t	awake;		/* none: the target was still polling */
	uint64_t	own;		/* none: the target was this processor */
	uint8_t		pad[64 - 24];
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct idle_wakes) == 64,
	       "struct idle_wakes is one cache line");

static struct idle_wakes idle_wakes[NCPUS];

/*
 * 🔴 An idle processor whose level was above zero (#526).
 *
 * The idle loop used to restore the level it found -- `s = splsched(); ...
 * splx(s)' -- and a raised one was held for ever: each pass sampled it again
 * and restored it again.  At SPLHI that defers the processor's own tick, and
 * when that processor is the master, timeout_tick() never runs again and every
 * timed wait in the machine sleeps for good.  That is how #526's boots stopped,
 * read on a live kernel: processor 0 idle at 14, `s' = 14 in the idle loop's
 * frame, the tick pending, timeout_ticks frozen.
 *
 * The loop now waits at zero (kern/sched_prim.c).  What it found is still a
 * defect -- somebody left a level raised that the idle thread then inherited --
 * so it is recorded here with the raise from zero that splx() kept, and said
 * once by machine_idle(), at level zero.  Said, then mended: a mend alone would
 * let the boot go on and leave the path unknown.
 */
void
machine_idle_found_level(unsigned level)
{
	int			mycpu = cpu_number();
	struct idle_state	*st;
	struct percpu		*p = percpu();

	if (level == SPL0 || mycpu < 0 || mycpu >= NCPUS)
		return;

	st = &idle_state[mycpu];
	st->levels_found++;
	if (st->found_level != 0)
		return;				/* the first one is the one said */
	st->found_level = level;
	st->found_by = p->raised_by;
	st->found_on = p->raised_on;
}

static void
idle_say_level(int mycpu, struct idle_state *st)
{
	const char	*nm;
	uint64_t	off = 0;

	if (st->found_level == 0 || st->said_level)
		return;
	st->said_level = 1;

	nm = ksym_lookup_call(st->found_by, &off);
	if (nm != 0)
		printf("idle: processor %d went to wait at level %u, %u time(s) "
		       "so far -- WRONG; it was raised from zero by %s+0x%lx on "
		       "thread %p and never lowered (#526)\n", mycpu,
		       st->found_level, st->levels_found, nm,
		       (unsigned long) off, st->found_on);
	else
		printf("idle: processor %d went to wait at level %u, %u time(s) "
		       "so far -- WRONG; it was raised from zero at %p on thread "
		       "%p and never lowered (#526)\n", mycpu, st->found_level,
		       st->levels_found, (void *)(uintptr_t) st->found_by,
		       st->found_on);
}

void
machine_idle(int mycpu)
{
	struct idle_state	*st;
	processor_t		me;

	if (mycpu < 0 || mycpu >= NCPUS)
		return;

	st = &idle_state[mycpu];

	/*
	 * A processor with nothing to do is the right place to say what its
	 * clock has been recording (#461).  Thread context, interrupts on, and
	 * every processor passes through here -- which is exactly what the tick
	 * handler is not and cannot do.
	 */
	clock_event_drain_reports();

	/*
	 * And, for the same reason, what every thread in the system is doing
	 * once nothing is doing anything (#476).  Prints once, after a long
	 * stretch of quiet; see kern/quiet_census.c for why this is not a gdb
	 * script.
	 */
	quiet_census_pass(mycpu);

	/* #526: and whether the idle loop found this processor's level raised. */
	idle_say_level(mycpu, st);

	/* #617: and whether a return to ring 3 left with an AST pending. */
	thread_return_ast_report();

	/*
	 * #599: refusals an engine recorded are no longer read here.  A
	 * processor spinning in a driver never comes here, so a refusal
	 * nobody asked about waited for the spin to end, and on a
	 * uniprocessor it could wait for ever; the fault log has a thread of
	 * its own (x86_64/cpu/iommu_fault.c).
	 */

	/*
	 * Never while processors are still arriving.  Bring-up runs with
	 * interrupt routing that is only partly built, and a boot that hangs is
	 * far easier to read as a spin than as a halt -- a halted processor and
	 * a wedged one look identical from outside.  The same gate the
	 * scheduler's own hand-off uses.
	 */
	if (machine_info.avail_cpus < real_ncpus)
		return;

	if (++st->dry < IDLE_HLT_GRACE)
		return;

	me = current_processor();

	/*
	 * From here to the halt, closed.  Anything that arrives is held
	 * pending and ends the halt itself rather than being consumed before
	 * it.
	 */
	interrupts_disable();

	st->halted = 1;
	smp_mb();

	/*
	 * Every place work can appear, re-read after the flag is up.  Not just
	 * next_thread: a thread may have been queued on this processor's own
	 * run queue or on the set's without anyone going through the
	 * dispatch-to-an-idle-processor path at all, and an AST may be pending
	 * against this processor for something that is not scheduling.
	 */
	if (me->next_thread == THREAD_NULL &&
	    me->runq.count == 0 &&
	    me->processor_set->runq.count == 0 &&
	    (need_ast[mycpu] & ~AST_SCHEDULING) == 0) {
		st->naps++;
		__asm__ __volatile__("sti; hlt" : : : "memory");
	} else
		interrupts_enable();

	st->halted = 0;
}

void
machine_idle_exit(int mycpu)
{
	if (mycpu < 0 || mycpu >= NCPUS)
		return;

	idle_state[mycpu].dry = 0;
	idle_state[mycpu].halted = 0;

	/*
	 * #599: the quiet census no longer counts this as work -- it asks
	 * whether a user task's thread ran (cpu/quiet_census.c).
	 */
}

void
machine_idle_wake(int cpu)
{
	if (cpu < 0 || cpu >= NCPUS)
		return;

	/*
	 * Not the processor this runs on (#787).  Its `halted' is set only
	 * from machine_idle()'s check with interrupts off to the end of its
	 * `sti; hlt', so if it is set here, this is an interrupt that ended
	 * the halt, and machine_idle() returns after it to an idle loop that
	 * reads next_thread.  The knock was an IPI to itself, on every wakeup
	 * from idle at one processor.
	 */
	if (cpu == cpu_number()) {
		idle_wakes[cpu].own++;			/* #738 */
		return;
	}

	/*
	 * The other half of the pair.  The caller has already published the
	 * thread and the DISPATCHING state; this fence is what puts those
	 * stores ahead of the load below, and without it a processor that
	 * raised `halted' after this read would sleep on work already given to
	 * it.
	 */
	smp_mb();

	if (idle_state[cpu].halted == 0) {
		idle_wakes[cpu_number()].awake++;	/* #738: still polling */
		return;
	}

	idle_wakes[cpu_number()].knocks++;

	/*
	 * The AST vector.  The whole requirement is the interrupt: the
	 * processor has to wake up and re-read a word in memory, and taking an
	 * interrupt and returning from it is how it gets back to the top of its
	 * idle loop to do so.  Its handler runs ast_check() (#603), which on an
	 * idle processor has its idle thread to look at (#748).
	 */
	ipi_ast_check((uint32_t) cpu);
}

/*
 * #738: the machine's wakeups of idle processors so far, by what each found,
 * and its halts -- for host_info(HOST_IDLE_WAKE_INFO), which a benchmark reads
 * before and after what it measures.  Each count has one writer; the sum is a
 * snapshot, and exact once the processors it counts are quiet.
 */
void
machine_idle_wake_counts(uint64_t *knocks, uint64_t *awake, uint64_t *own,
			 uint64_t *naps)
{
	int	cpu;

	*knocks = *awake = *own = *naps = 0;
	for (cpu = 0; cpu < NCPUS; cpu++) {
		*knocks += idle_wakes[cpu].knocks;
		*awake += idle_wakes[cpu].awake;
		*own += idle_wakes[cpu].own;
		*naps += idle_state[cpu].naps;
	}
}
