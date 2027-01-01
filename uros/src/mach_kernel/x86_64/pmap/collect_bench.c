/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What concurrency does to a pmap that has no locking (#455).
 *
 * ── Why this exists ──────────────────────────────────────────────────
 *
 * #455 asks for pmap_collect(), and the walk it needs is only safe under a
 * locking discipline this pmap does not have -- pv.c says so outright: "this
 * pmap having no locking yet".  The issue also asks that the granularity be
 * "decided with a number in front of it at NCPUS=64, not inherited", i386's
 * answer being #338's per-table locks, arrived at on eight processors.
 *
 * A number requires a load that actually contends.  This is that load, and it
 * is built to make the cheapest possible answer -- one lock per pmap -- look
 * as bad as it can: every worker maps into its OWN leaf table, so they never
 * touch the same page-table entry, and share the PDPT and PD above it.  Under
 * a per-pmap lock they serialise completely; under #338's granularity they
 * would not.  If a single lock is enough here, it is enough anywhere.
 *
 * ⚠️ THE FAILURE DETECTOR IS THE FRAME COUNT, NOT A CRASH.
 *
 * Two processors descending into the same missing table both call
 * pmap_table_frame(), both write their own frame into the parent entry, and
 * one write lands second.  The loser's table is still allocated and now
 * unreachable: nothing faults, nothing panics, and the space quietly holds a
 * page nobody can find.  pmap_table_frames_live counts exactly that, so a run
 * that ends above where it started has lost tables to a race -- which is the
 * same defect pmap_collect() would have to walk into.
 *
 * The threads are bound BEFORE they can run, and that is not a detail:
 * preempt_test.c documents what happens otherwise -- kernel_thread() sets
 * TH_RUN and calls thread_setrun() itself, so a bind that follows arrives
 * after the race it was meant to prevent, and a verdict about N processors
 * gets produced by threads that were on other ones.
 */

#include <stdint.h>

#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/lock.h>			/* tick_pause (#455, #1025) */
#include <kern/processor.h>
#include <kern/task.h>
#include <kern/thread_swap.h>		/* thread_swappable */
#include <kern/cpu_number.h>
#include <kern/misc_protos.h>
#include <x86_64/cpu/spl.h>
#include <mach/vm_prot.h>
#include <time/tsc.h>			/* rdtsc, for the two arms (#455) */

#include <vm/pmap.h>			/* pmap_collect (#455) */
#include <vm/vm_page.h>			/* vm_page_free_count (#455) */
#include <trap/trap.h>			/* the store that may fault (#811) */

#include <cpu/percpu.h>			/* percpu_intr_disable (#604) */
#include <pmap/pmap.h>
#include <pmap/map.h>
#include <pmap/layout.h>
#include <pmap/pte.h>
#include <pmap/pv.h>			/* pv_count (#558) */
#include <pmap/walk.h>

/*
 * One PML4 slot, one PDPT entry, one PD entry -- so every worker shares the
 * whole descent above its own leaf table, and differs only in which leaf it
 * builds.  That is the arrangement a per-table lock is for.
 */
#define BENCH_PML4_SLOT		9
/*
 * ⚠️ It was 2000, and the collector's arm is what changed it.  Eight workers
 * times two thousand map/unmap pairs takes about thirty seconds on its own and
 * nearly four minutes with a collector meeting them; a thousand keeps eight
 * thousand pairs -- far more than enough for the frame count to catch a lost
 * table, which it counts exactly rather than as a rate -- and brings the run
 * back inside a sensible watchdog.
 *
 * 🔴 AND NO FEWER THAN THE COLLECTOR NEEDS (#1122).  Four hundred pairs came to
 * be over within the tick that the collector sleeps between two passes: it had
 * made one, as the workers began, and had taken nothing.  In fifty boots of
 * fifty the arm said that the two had never raced.  So this many at the least,
 * and then as many as it takes until bench_collected.
 */
#define BENCH_ITERATIONS	400

/*
 * How many collections race the workers before the collector stands down.
 *
 * ⚠️ A bound, and it is a measured one.  A collection that takes anything costs
 * two grace periods and a shootdown to every processor, and with one running
 * per clock tick for the whole run the workers went FIFTEEN TIMES slower --
 * 600 iterations in two hundred seconds against 1600 in thirty.  The bench
 * would then have been measuring the collector's price rather than its safety.
 *
 * A hundred is enough because bench_va() makes the meeting deterministic
 * rather than lucky: every worker leaves one of its two leaf tables empty for
 * sixty-four iterations at a time, so a collection that runs at all finds
 * something to take.
 *
 * Stopping early is sound for what this arm asks.  A mapping lost to a
 * collector is lost permanently, so the witnesses and the resident count at the
 * end still answer the question; what the collector has to do is meet the
 * workers at all, and bench_taken reports whether it did.
 */
#define BENCH_COLLECTIONS	60

static pmap_t		bench_pmap;
/*
 * ⚠️ One slot per worker, not a shared counter.
 *
 * It WAS `bench_workers_done++' from every processor, and at -smp 8 the bench
 * reported "only 3 of 8 workers finished" -- five increments lost to exactly
 * the read-modify-write race this bench exists to detect.  A harness that
 * loses updates while measuring lost updates reports its own defect as the
 * subject's.  A slot each is written by one processor and read by one, so
 * there is nothing to lose.
 */
static volatile int	bench_done[NCPUS];
/* The collector has made its passes, and the workers may end (#1122). */
static volatile int	bench_collected;
static volatile int	bench_start;
static unsigned		bench_frames_at_start;

/*
 * The frame each worker maps, kept so the witness below can be checked against
 * the right one -- every worker grabs its own, so "a mapping is there" is a
 * weaker claim than "the right mapping is there" (#455).
 */
static uint64_t		bench_pa[NCPUS];
/*
 * How far each worker has got.  Written by its own processor and read only
 * when the wait gives up, so there is nothing to lose.
 *
 * ⚠️ Not decoration.  A wait that expires can mean a deadlock or merely a
 * budget that is too small, and those want opposite responses; without this
 * the bench said "only 4 of 8 workers finished" and left the difference to be
 * guessed at.  With it the same run said `iteration 1604 of 2000' and the
 * answer was the budget.
 */
static volatile int	bench_iter[NCPUS];

/*
 * What the cost measurement times, and it is timed BY THE WORKER.
 *
 * ⚠️ The first version took the clock in the waiting thread, around the whole
 * phase.  That thread notices the workers have finished by polling once a
 * clock tick, so ten milliseconds of quantisation sat on top of a loop that
 * takes microseconds: it reported 37000 cycles for a mapping that costs a
 * couple of hundred, and the two arms came out within half a per cent of each
 * other because neither of them was what was being measured.
 */
static volatile uint64_t bench_cycles[NCPUS];

/*
 * #615: the slot a worker writes is the one it was given at creation -- the
 * processor bench_thread_bound() bound it to -- and not the processor it
 * reads.  The two are one while the binding holds.  When they were not, two
 * workers wrote one slot, and the bench said "only 3 of 4 workers finished"
 * about four workers that had all finished and terminated.  So the slot comes
 * from the binding, and a cpu_number() that disagrees with it, at the
 * worker's first line or its last, is kept (plus one, so 0 is "agreed") and
 * said after the wait: the bench names where the worker ran instead of
 * miscounting it.
 */
static volatile int	bench_ran_first[NCPUS];
static volatile int	bench_ran_last[NCPUS];
static unsigned int	bench_displaced_at_start;	/* sched_bound_displaced */

static int bench_slot(void)
{
	processor_t	bound = current_thread()->bound_processor;
	int		here = cpu_number();
	int		slot = bound != PROCESSOR_NULL ? bound->slot_num : here;

	if (here != slot)
		bench_ran_first[slot] = here + 1;
	return slot;
}

static void bench_slot_last(int slot)
{
	int	here = cpu_number();

	if (here != slot)
		bench_ran_last[slot] = here + 1;
}

/* arm < 0 is the race, which has no arm number. */
static void bench_said_where(int arm)
{
	unsigned int	moved = sched_bound_displaced - bench_displaced_at_start;
	int		i;

	/*
	 * #615: the scheduler's own count, beside the workers' -- a bound thread
	 * put where any processor may take it is the defect whether or not the
	 * worker it happened to was then taken by the wrong one.
	 */
	if (moved != 0 && arm < 0)
		printf("pmap_bench: the race: the scheduler queued %u bound "
		       "thread(s) on a run queue not their processor's, the "
		       "last bound to processor %d -- WRONG (#615)\n", moved,
		       sched_bound_displaced_slot);
	else if (moved != 0)
		printf("pmap_bench: arm %d: the scheduler queued %u bound "
		       "thread(s) on a run queue not their processor's, the "
		       "last bound to processor %d -- WRONG (#615)\n", arm, moved,
		       sched_bound_displaced_slot);

	for (i = 0; i < NCPUS; i++) {
		int	first, last;

		if (bench_ran_first[i] == 0 && bench_ran_last[i] == 0)
			continue;
		first = bench_ran_first[i] ? bench_ran_first[i] - 1 : i;
		last = bench_ran_last[i] ? bench_ran_last[i] - 1 : i;
		if (arm < 0)
			printf("pmap_bench: the race: the worker bound to "
			       "processor %d read cpu_number() %d at its first "
			       "line and %d at its last -- WRONG (#615)\n",
			       i, first, last);
		else
			printf("pmap_bench: arm %d: the worker bound to "
			       "processor %d read cpu_number() %d at its first "
			       "line and %d at its last -- WRONG (#615)\n",
			       arm, i, first, last);
	}
}

/*
 * Mappings per worker in the cost arm, and eight leaf tables to put them in.
 *
 * Bigger than the safety arm's loop on purpose: what is being priced is a few
 * hundred cycles, so the loop has to be long enough to stand above the cost of
 * starting the threads.  Eight page-directory slots each, 512 entries apiece,
 * and nothing is ever unmapped -- so no entry is ever replaced and no shootdown
 * is ever sent.
 */
#define BENCH_COST_MAPS		4096
#define BENCH_COST_SLOTS	8

/*
 * What the collector actually managed to do while the workers ran.
 *
 * ⚠️ Reported, and not as a statistic.  Everything this arm concludes is of
 * the form "nothing was lost", and a run in which the collector never took a
 * table out from under anybody would conclude exactly the same thing while
 * having tested nothing.  The presence has to be visible for the absence to
 * mean anything.
 */
static unsigned		bench_collections;
static unsigned		bench_taken;

static uint64_t bench_va(int worker, int i)
{
	/*
	 * Worker w owns PD slots w and w + NCPUS, so its leaf tables are its
	 * own; the PML4 and PDPT entries above are shared by every worker.
	 * `i' moves within the leaf, which is the part that is never contended.
	 *
	 * 🔥 TWO SLOTS, ALTERNATING EVERY 64 ITERATIONS, and that is what turns
	 * the collector's arm from a lottery into a test.  With one slot a leaf
	 * table is empty only in the instant between a pmap_remove and the next
	 * pmap_enter, so a collection almost never finds one: 758 attempts took
	 * 8 tables.  Alternating leaves the OTHER table empty for sixty-four
	 * iterations at a stretch, so the collector reliably takes a table the
	 * worker is about to come back and use -- which is the case that
	 * matters, and the one a probabilistic arm might never produce.
	 */
	int slot = worker + (((i / 64) & 1) ? NCPUS : 0);

	return ((uint64_t) BENCH_PML4_SLOT << PML4_SHIFT)
	     | ((uint64_t) slot << PD_SHIFT)
	     | ((uint64_t) (i % 64) << PT_SHIFT);
}

/*
 * The one mapping a worker leaves behind, outside the range its loop uses.
 *
 * ⚠️ This is what makes the concurrent-collector arm a test rather than a
 * demonstration.  A collector racing a worker can only be shown harmless by
 * something that would notice harm, and "the machine did not crash" is not
 * that: a table unlinked while a mapping was going into it loses the mapping
 * SILENTLY and pmap_enter still answers success (#455).  So each worker
 * installs one mapping it never removes, and the run ends by asking whether
 * every one of them is still there and still names the right frame.
 */
static uint64_t bench_witness_va(int worker)
{
	/*
	 * ⚠️ A PAGE DIRECTORY SLOT OF ITS OWN, not a spare index in the leaf the
	 * loop uses.  It was written that way first, and it quietly disarmed the
	 * whole arm: a leaf table holding the witness is never empty, so
	 * pmap_collect() could never consider it and the collector and the
	 * workers never met at all.  The witness has to be somewhere the loop's
	 * table can still go empty between two iterations.
	 */
	return ((uint64_t) BENCH_PML4_SLOT << PML4_SHIFT)
	     | ((uint64_t) (worker + 256) << PD_SHIFT);
}

static void bench_worker(void)
{
	int	 me = bench_slot();		/* #615 */
	uint64_t pa;
	int	 i;

	/*
	 * ⚠️ ONE frame, taken once and mapped over and over.
	 *
	 * The first version of this took a fresh one per iteration and never
	 * gave it back: at 64 workers that is tens of thousands of pages
	 * against the 29776 this machine has free, so every worker blocked in
	 * VM_PAGE_WAIT and none of the 64 ever finished.  The bench reported
	 * "only 0 of 64 workers finished" rather than hanging, which is the
	 * whole reason the wait is bounded -- a test that stops the boot when
	 * it is wrong about itself costs a run to find out.
	 *
	 * What is being measured is the page-table descent, not the page
	 * supply, so the same frame is the right subject anyway.
	 */
	pa = pmap_table_frame();
	if (pa == 0) {
		bench_done[me] = 1;
		thread_terminate_self();
	}
	bench_pa[me] = pa;

	while (bench_start == 0)
		/* spin: the point is to start together, not to be polite */;

	/*
	 * The witness first, so that it is in place for the whole run and every
	 * moment of the collector's racing with this worker is a moment it
	 * could have lost it.
	 */
	(void) pmap_enter(bench_pmap, bench_witness_va(me), pa, VM_PROT_READ,
			  FALSE);

	for (i = 0; i < BENCH_ITERATIONS || !bench_collected; i++) {
		uint64_t va = bench_va(me, i);

		bench_iter[me] = i;
		(void) pmap_enter(bench_pmap, va, pa, VM_PROT_READ, FALSE);
		pmap_remove(bench_pmap, va, va + PAGE_SIZE_4K);
	}

	bench_slot_last(me);
	bench_done[me] = 1;
	thread_terminate_self();
}

/* A kernel thread bound before it can run, as preempt_test.c's are. */
static thread_t bench_thread_bound(void (*fn)(void), processor_t target)
{
	thread_t	th;

	if (thread_create_at(kernel_task, &th, fn) != KERN_SUCCESS)
		return THREAD_NULL;

	thread_swappable(th, FALSE);

	kernel_thread_start(th, BASEPRI_SYSTEM, target);

	return th;
}

/*
 * The measurement the issue asks for, with nothing else running: a space that
 * maps a wide sparse range and unmaps it, and the count of frames it holds
 * before and after -- reported rather than asserted.
 *
 * Sparse on purpose, one page per page directory slot, so every page needs a
 * page table of its own and unmapping leaves that table empty.  That is the
 * behaviour the issue describes -- "a server doing mmap/munmap across
 * scattered addresses builds tables all over the lower half" -- and on a
 * 64-bit space it is the ordinary case rather than a contrived one.
 */
#define BENCH_SPARSE_PAGES	40
#define BENCH_SPARSE_SLOT	11

static uint64_t bench_sparse_va(int i)
{
	return ((uint64_t) BENCH_SPARSE_SLOT << PML4_SHIFT)
	     | ((uint64_t) i << PD_SHIFT);
}

/*
 * The page-directory entry above `va', which is the entry pmap_collect()
 * examines when it decides about the page table below it.
 *
 * Written out here rather than borrowed from pmap_walk(), which answers with
 * the LEAF and so cannot name the thing under test.
 */
static pt_entry_t *bench_pd_entry(pmap_t p, uint64_t va)
{
	pt_entry_t	*table;
	pt_entry_t	 e;

	table = (pt_entry_t *)(uintptr_t)phys_to_direct(p->root_pa);
	e = table[pml4_index(va)];
	if (!pte_is_valid(e) || pte_is_leaf(e))
		return PT_ENTRY_NULL;

	table = (pt_entry_t *)(uintptr_t)phys_to_direct(pte_to_pa(e));
	e = table[pdpt_index(va)];
	if (!pte_is_valid(e) || pte_is_leaf(e))
		return PT_ENTRY_NULL;

	table = (pt_entry_t *)(uintptr_t)phys_to_direct(pte_to_pa(e));
	if (!pte_is_valid(table[pd_index(va)]))
		return PT_ENTRY_NULL;

	return &table[pd_index(va)];
}

/* Collect until a call gives nothing back.  Answers how many tables went. */
static unsigned bench_collect_all(pmap_t p, int *rounds_out)
{
	unsigned	start = pmap_table_frames_live;
	int		rounds;

	/*
	 * Bounded: one call takes at most a batch, so a loop is needed, and a
	 * loop that cannot stop would turn a wrong answer into a hang.
	 */
	for (rounds = 0; rounds < 64; rounds++) {
		unsigned before = pmap_table_frames_live;

		pmap_collect(p);
		if (pmap_table_frames_live == before)
			break;
	}

	if (rounds_out)
		*rounds_out = rounds + 1;

	return start - pmap_table_frames_live;
}

static void bench_collect_quiet(void)
{
	pmap_t		p = pmap_create(0);
	uint64_t	pa;
	unsigned	held, freed, refused, armed = 0;
	unsigned	free_before, free_after;
	int		i, rounds;

	if (p == PMAP_NULL) {
		printf("pmap_bench: no pmap for the quiet measurement -- WRONG\n");
		return;
	}

	pa = pmap_table_frame();
	if (pa == 0) {
		printf("pmap_bench: no frame for the quiet measurement -- WRONG\n");
		pmap_destroy(p);
		return;
	}

	for (i = 0; i < BENCH_SPARSE_PAGES; i++)
		(void) pmap_enter(p, bench_sparse_va(i), pa, VM_PROT_READ,
				  FALSE);

	held = pmap_table_frames_live;
	free_before = vm_page_free_count;

	for (i = 0; i < BENCH_SPARSE_PAGES; i++)
		pmap_remove(p, bench_sparse_va(i),
			    bench_sparse_va(i) + PAGE_SIZE_4K);

	/*
	 * ── The reference-bit hint, with a control ───────────────────────
	 *
	 * ⚠️ The hardware cannot arm it here, and that is a property of the
	 * experiment rather than of the hint.  ACCESSED is set when the
	 * processor WALKS an entry, and this space has never been in CR3:
	 * nothing has ever translated an address through these tables, so
	 * every parent entry is cold whatever the space did.
	 *
	 * So it is armed by hand, which turns "the hint exists" into a
	 * measurement with two sides: with the bit set on every parent, a
	 * collection must give back NOTHING and clear the bits; the next one
	 * must give back everything.  A hint that is only described is a hint
	 * that has never been shown to refuse anything.
	 */
	for (i = 0; i < BENCH_SPARSE_PAGES; i++) {
		pt_entry_t *pde = bench_pd_entry(p, bench_sparse_va(i));

		if (pde != PT_ENTRY_NULL) {
			*pde |= INTEL_PTE_REF;
			armed++;
		}
	}

	refused = bench_collect_all(p, &rounds);
	printf("pmap_bench: %u parents marked referenced by hand; a full "
	       "collection gave back %u tables (%s)\n",
	       armed, refused,
	       refused == 0
	       ? "the second chance refused every one"
	       : "THE REFERENCE BIT DID NOT REFUSE -- WRONG");

	freed = bench_collect_all(p, &rounds);
	free_after = vm_page_free_count;

	printf("pmap_bench: %d sparse pages held %u interior tables; after "
	       "unmapping and a second pass, %u came back in %d rounds, "
	       "leaving %u\n",
	       BENCH_SPARSE_PAGES, held, freed, rounds,
	       pmap_table_frames_live);

	printf("pmap_bench: free pages %u -> %u, so %d went back to the VM "
	       "rather than onto a list nobody pops -- %s\n",
	       free_before, free_after, (int) free_after - (int) free_before,
	       free_after > free_before
	       ? "the pageout daemon gets something for asking"
	       : "NOTHING WAS RECLAIMED -- WRONG (#455)");

	pmap_table_frame_free(pa);
	pmap_destroy(p);
}

/*
 * The worker of the cost measurement: mappings only, into addresses of its own,
 * and never removed.
 *
 * ⚠️ Not the same loop as the safety arm, and the difference is the point.  A
 * map/unmap pair costs a TLB shootdown to every other processor and WAITS for
 * it -- measured at some 57000 cycles a pair, which is twenty microseconds of
 * inter-processor round trip with the exclusion somewhere inside it.  Anything
 * measured that way is a measurement of #439's shootdown.
 *
 * Mapping into an empty slot revokes nothing, so pmap_map_page() sends no
 * message (map.c says why), and what is left in the loop is the descent, the
 * leaf write and the exclusion -- which is the common path the two arms differ
 * on.  Four hundred addresses fit in one leaf table, so the tables are built
 * once and the rest of the run is pure descent.
 */
static void bench_cost_worker(void)
{
	int	 me = bench_slot();		/* #615 */
	uint64_t pa;
	int	 i;

	pa = pmap_table_frame();
	if (pa == 0) {
		bench_done[me] = 1;
		thread_terminate_self();
	}
	bench_pa[me] = pa;

	while (bench_start == 0)
		/* spin: the point is to start together, not to be polite */;

	bench_cycles[me] = rdtsc();

	for (i = 0; i < BENCH_COST_MAPS; i++) {
		uint64_t slot = (uint64_t) me * BENCH_COST_SLOTS
			      + (uint64_t) (i / PTES_PER_TABLE);
		uint64_t va = ((uint64_t) BENCH_PML4_SLOT << PML4_SHIFT)
			    | (slot << PD_SHIFT)
			    | ((uint64_t) (i % PTES_PER_TABLE) << PT_SHIFT);

		bench_iter[me] = i;

		/*
		 * ⚠️ pmap_map_page() and not pmap_enter(), because the two arms
		 * differ INSIDE this function and nowhere else.  Going through
		 * pmap_enter() would add pmap_forget()'s two walks and a
		 * physical-index insertion to every iteration -- work both arms
		 * pay equally, which does not cancel out of a ratio, it dilutes
		 * it.  It also grew the pv list of the one frame every worker
		 * maps to four hundred entries and wedged the run.
		 */
		(void) pmap_map_page(bench_pmap, va, pa,
				     INTEL_PTE_USER,
				     &bench_pmap->collect_lock);
	}

	bench_cycles[me] = rdtsc() - bench_cycles[me];

	bench_slot_last(me);
	bench_done[me] = 1;
	thread_terminate_self();
}

/*
 * ══ The number the issue asks for ═════════════════════════════════════
 *
 * "Whether that discipline is #338's granularity or a different one is decided
 * with a number in front of it at NCPUS=64, not inherited."
 *
 * The two arms run BACK TO BACK IN ONE BOOT, on one binary, and that is not a
 * convenience: a rate measured in one build and a rate measured in another
 * differ by everything the compiler did differently, so what would be compared
 * is the builds.  Same kernel, same processors, same workload, one branch on a
 * global apart.
 *
 * The load is the one this file was built for: every worker maps into its own
 * leaf table, so they never touch the same page-table entry and a per-table
 * lock would let them all run.  Under ONE lock for the address space they
 * serialise completely.  That is deliberately the worst case for the lock arm
 * -- if a single lock is cheap enough here it is cheap enough anywhere, and if
 * it is not, the answer is #338's granularity rather than none.
 *
 * ⚠️ No collector runs during this.  What is being priced is what the WRITER
 * pays for the exclusion to exist, which it pays on every mapping whether a
 * collection ever happens or not.  The collector's own cost is the other half
 * of the trade and it is measured where it happens, in the arm below.
 */
static uint64_t bench_arm_cost(int arm, int *want_out)
{
	int	 want = 0, i;

	pmap_writer_arm = arm;

	bench_pmap = pmap_create(0);
	if (bench_pmap == PMAP_NULL) {
		*want_out = 0;
		return 0;
	}

	for (i = 0; i < NCPUS; i++) {
		bench_done[i] = 0;
		bench_iter[i] = 0;
		bench_pa[i] = 0;
		bench_cycles[i] = 0;
		bench_ran_first[i] = 0;
		bench_ran_last[i] = 0;
	}
	bench_displaced_at_start = sched_bound_displaced;
	bench_start = 0;

	for (i = 0; i < NCPUS; i++) {
		processor_t p = cpu_to_processor(i);

		if (p == PROCESSOR_NULL || p->state == PROCESSOR_OFF_LINE)
			continue;
		if (bench_thread_bound(bench_cost_worker, p) == THREAD_NULL)
			continue;
		want++;
	}

	bench_start = 1;

	{
		int done = 0, waits;

		for (waits = 0; waits < 1500 && done < want; waits++) {
			int k;

			tick_pause();
			done = 0;
			for (k = 0; k < NCPUS; k++)
				done += bench_done[k];
		}

		if (done < want) {
			printf("pmap_bench: arm %d: only %d of %d workers "
			       "finished -- the number below is WRONG\n",
			       arm, done, want);
			for (i = 0; i < NCPUS; i++)
				if (bench_pa[i] != 0)
					printf("    cpu %d at %d of %d\n", i,
					       bench_iter[i],
					       BENCH_COST_MAPS);
		}
		bench_said_where(arm);		/* #615 */
	}

	/*
	 * The mean of what each worker measured for itself, which is what a
	 * mapping costs A PROCESSOR while `want' of them are mapping at once --
	 * exactly the quantity a shared lock changes and a bit does not.
	 */
	{
		uint64_t total = 0;

		for (i = 0; i < NCPUS; i++)
			total += bench_cycles[i];

		pmap_destroy(bench_pmap);
		bench_pmap = PMAP_NULL;
		pmap_writer_arm = PMAP_ARM_COLLECT_BIT;

		*want_out = want;
		return want ? total / ((uint64_t) want * BENCH_COST_MAPS) : 0;
	}
}

/* The middle of five, by insertion -- five numbers do not need a real sort. */
static uint64_t bench_median5(uint64_t *v)
{
	uint64_t a[5];
	int	 i, j;

	for (i = 0; i < 5; i++)
		a[i] = v[i];

	for (i = 1; i < 5; i++) {
		uint64_t k = a[i];

		for (j = i; j > 0 && a[j - 1] > k; j--)
			a[j] = a[j - 1];
		a[j] = k;
	}

	return a[2];
}

static void bench_compare_arms(void)
{
	uint64_t bit[5], lock[5];
	uint64_t warm;
	int	 want = 0, w, r;

	/*
	 * ⚠️ FIVE SAMPLES OF EACH, ALTERNATING, AND A DISCARDED FIRST RUN.
	 *
	 * One sample of each answered that the LOCK was nearly twice as FAST as
	 * the bit, which is not a result: the first arm to run builds its page
	 * tables out of pages the VM has never handed out and the second reuses
	 * the ones the first gave back.  Five alternating samples make the
	 * warm-up one point instead of one arm, and the median is what gets
	 * compared.
	 *
	 * The spread of the five is printed with them, because a difference
	 * smaller than the spread is not a difference -- at two processors it
	 * is exactly that, and saying so is the honest half of the answer.
	 */
	warm = bench_arm_cost(PMAP_ARM_COLLECT_BIT, &want);

	for (r = 0; r < 5; r++) {
		bit[r]  = bench_arm_cost(PMAP_ARM_COLLECT_BIT, &w);
		if (w != want)
			want = 0;
		lock[r] = bench_arm_cost(PMAP_ARM_PMAP_LOCK, &w);
		if (w != want)
			want = 0;
	}

	if (want == 0) {
		printf("pmap_bench: the arms did not run the same load "
		       "-- WRONG\n");
		return;
	}

	printf("pmap_bench: %d mappings on %d processors, cycles each\n",
	       BENCH_COST_MAPS * want, want);
	printf("  collect bit:      %llu %llu %llu %llu %llu (median %llu, "
	       "warm-up %llu)\n",
	       (unsigned long long) bit[0], (unsigned long long) bit[1],
	       (unsigned long long) bit[2], (unsigned long long) bit[3],
	       (unsigned long long) bit[4],
	       (unsigned long long) bench_median5(bit),
	       (unsigned long long) warm);
	printf("  one lock a space: %llu %llu %llu %llu %llu (median %llu)\n",
	       (unsigned long long) lock[0], (unsigned long long) lock[1],
	       (unsigned long long) lock[2], (unsigned long long) lock[3],
	       (unsigned long long) lock[4],
	       (unsigned long long) bench_median5(lock));
	/*
	 * ⚠️ The one thing a reader has to know to use these numbers.
	 *
	 * The lock arm spins, and a spinning guest processor under pure
	 * emulation holds the emulator's own thread for a whole scheduling
	 * quantum while the holder waits its turn -- so an unaccelerated run
	 * prices QEMU rather than the design.  The safety arm below is the
	 * opposite: it wants emulation, because that is where the interleavings
	 * it hunts are widest.  Two questions, two instruments.
	 *
	 * #661: "!!" and not the warning sign, which the console's font has
	 * no glyph for -- on a screen this line began with two replacements.
	 */
	printf("  !! only meaningful accelerated or on iron: a spin lock under "
	       "pure emulation measures the emulator\n");
	printf("  the lock costs %llu per mille of the bit\n",
	       (unsigned long long) (bench_median5(bit)
				     ? (bench_median5(lock) * 1000ULL)
					/ bench_median5(bit)
				     : 0));
}

/*
 * ── Two removers, one entry (#604) ─────────────────────────────────────
 *
 * pmap_forget() removes a mapping from its address and the removal loop of
 * pmap_page_protect() from its page.  #558's page lock does not keep them
 * apart -- the loop holds it while it clears, pmap_forget() takes it only
 * afterwards -- so both can be in pmap_unmap_page_noflush() for the same entry
 * at once.  The unmap walked to a valid entry and then stored zero, and both
 * could get past the walk before either stored: each would answer that it had
 * removed the mapping, and each would drop the resident count.
 *
 * So two processors unmap one entry, round after round, and each round is
 * counted by who removed it.  Exactly one is the property; BOTH is the defect.
 * The split between the two sides is what says they met at all: a side that
 * always wins is a side that always went first, and then "never both" would
 * test nothing.
 *
 * The side that opens a round waits a little longer each round before its
 * own call -- up to RACE_SKEW turns of an empty loop -- so the two calls slide
 * across each other instead of meeting at one fixed offset that might never
 * fall inside the window.
 */
#define RACE_ROUNDS	50000
#define RACE_SKEW	1024
#define RACE_VA		((uint64_t) 13 << PML4_SHIFT)

static pmap_t		race_pmap;
static uint64_t		race_pa;
static volatile int	race_go;	/* the round the opening side opened */
static volatile int	race_back;	/* the round the other side finished */
static volatile int	race_other_won;
static volatile int	race_done;
static unsigned		race_rounds, race_first, race_second;
static unsigned		race_both, race_none;

static void race_second_side(void)
{
	int r;

	for (r = 1; r <= RACE_ROUNDS; r++) {
		while (race_go != r && !race_done)
			cpu_pause();
		if (race_done)
			break;

		race_other_won =
			pmap_unmap_page_noflush(race_pmap, RACE_VA, 0) != 0;
		race_back = r;
	}

	thread_terminate_self();
}

static void race_first_side(void)
{
	int r;

	for (r = 1; r <= RACE_ROUNDS; r++) {
		volatile unsigned k;
		int		  mine;

		if (pmap_map_page(race_pmap, RACE_VA, race_pa, INTEL_PTE_NX,
				  &race_pmap->collect_lock) != PMAP_MAP_OK)
			break;

		race_go = r;
		for (k = 0; k < (unsigned) r % RACE_SKEW; k++)
			;
		mine = pmap_unmap_page_noflush(race_pmap, RACE_VA, 0) != 0;

		while (race_back != r)
			cpu_pause();

		race_rounds++;
		if (mine && race_other_won)
			race_both++;
		else if (mine)
			race_first++;
		else if (race_other_won)
			race_second++;
		else
			race_none++;
	}

	race_done = 1;
	thread_terminate_self();
}

static void bench_remove_race(void)
{
	processor_t	on[2];
	int		n = 0, i, waits;

	for (i = 0; i < NCPUS && n < 2; i++) {
		processor_t p = cpu_to_processor(i);

		if (p != PROCESSOR_NULL && p->state != PROCESSOR_OFF_LINE)
			on[n++] = p;
	}

	/*
	 * One processor is not a failure to race: a removal holds preemption
	 * off inside its read section, so on one processor two removals never
	 * overlap -- which is the uniprocessor's own answer, not a gap.
	 */
	if (n < 2) {
		printf("pmap_bench: two removers on one entry -- one processor, "
		       "so the two cannot overlap, nothing to race\n");
		return;
	}

	race_pmap = pmap_create(0);
	race_pa = pmap_table_frame();
	if (race_pmap == PMAP_NULL || race_pa == 0) {
		printf("pmap_bench: two removers on one entry -- no pmap or no "
		       "frame to race on -- WRONG\n");
		return;
	}

	race_go = race_back = race_other_won = race_done = 0;
	race_rounds = race_first = race_second = race_both = race_none = 0;

	if (bench_thread_bound(race_second_side, on[1]) == THREAD_NULL) {
		printf("pmap_bench: two removers on one entry -- no thread -- "
		       "WRONG\n");
		return;
	}
	if (bench_thread_bound(race_first_side, on[0]) == THREAD_NULL) {
		race_done = 1;
		printf("pmap_bench: two removers on one entry -- no thread -- "
		       "WRONG\n");
		return;
	}

	for (waits = 0; waits < 20000 && !race_done; waits++)
		tick_pause();

	/*
	 * ⚠️ Not finished is not destroyed: the two threads may still be inside
	 * this pmap, so it is left to leak rather than freed under them.
	 */
	if (!race_done) {
		printf("pmap_bench: two removers on one entry -- not finished "
		       "after %d waits, %u rounds -- WRONG\n", waits,
		       race_rounds);
		return;
	}

	printf("pmap_bench: two removers on one entry, %u rounds: the one "
	       "that opened removed it %u times, the other %u, both %u, "
	       "neither %u -- %s\n",
	       race_rounds, race_first, race_second, race_both, race_none,
	       race_both != 0
	       ? "BOTH REMOVED ONE ENTRY -- WRONG"
	       : race_none != 0 || race_rounds != RACE_ROUNDS
	       ? "A MAPPING THAT WAS THERE WAS NOT REMOVED -- WRONG"
	       : race_first == 0 || race_second == 0
	       ? "one remover each time, but one side always won: "
		 "IT NEVER RACED, this tests nothing -- NOT ASKED"
	       : "one remover each time, and either side could win");

	pmap_destroy(race_pmap);
	pmap_table_frame_free(race_pa);
}

/*
 * ── A remover that loses the race still flushes (#811) ────────────────────
 *
 * pmap_page_protect() removes a page's mappings through its pv list, and
 * pmap_remove() can clear the same entry first, from the address.  The winner
 * flushes only after it has left its read section, so for a while the entry
 * is gone from the tables and still in a TLB; pmap_page_protect() skipped an
 * entry it found cleared, and could return -- the page about to be freed --
 * while another processor could still write it.
 *
 * Three processors.  C holds the space and stores to the page, so its TLB has
 * the entry.  A removes the mapping with pmap_remove().  B waits until the
 * entry is gone from the tables and calls pmap_page_protect(VM_PROT_NONE); the
 * moment that returns, C stores again, under an expected fault.  A store that
 * goes through is a translation that outlived the call that said there was
 * none.
 *
 * The window ends with A's flush, before pmap_remove() returns: a round has met
 * it if B's call began with A's not back yet (#1122).  Every round used to be
 * counted, as the entry is gone from the tables in each of them by the time
 * that B calls, whether A had flushed it by then or not.  ablations/
 * 811-widen-flush.patch holds the winner between its exchange and its flush for
 * long enough that B lands in it every round.
 *
 * C takes the space once a round and checks after each store that it still
 * holds it.  A thread switched out comes back on its task's space, and its
 * stores would then fault for a reason that has nothing to do with this
 * question, so such a round is counted void and not judged.  Preemption stays
 * on: the store C expects to fault goes through vm_fault() on kernel_map,
 * which may block.  And the space is not taken again within a round, because
 * with PCID a space taken again may bring back its own stale entries.
 */
#define LOST_ROUNDS	2000
#define LOST_SPIN	200000
#define LOST_VA		((uint64_t) 14 << PML4_SHIFT)

static pmap_t		lost_pmap;
static uint64_t		lost_pa;
static volatile int	lost_round;	/* the round A has mapped */
static volatile int	lost_loaded;	/* the round C holds the entry for */
static volatile int	lost_removed;	/* the round A's removal is over */
static volatile int	lost_returned;	/* the round B's call has returned */
static volatile int	lost_probed;	/* the round C stored again */
static volatile int	lost_done;
static volatile unsigned lost_rounds, lost_raced, lost_unloaded, lost_void;
static volatile unsigned lost_stale_none, lost_stale_read;

/*
 * Odd rounds remove the page's mappings, even rounds make them read-only:
 * pmap_page_protect() takes the two through different loops, and both had the
 * same hole.  C's second store must fault after either.
 */
#define LOST_PROT(r)	(((r) & 1) ? VM_PROT_NONE : VM_PROT_READ)

/* Whether this processor still translates through lost_pmap. */
static int lost_on_the_space(void)
{
	return (read_cr3() & INTEL_PTE_PFN) == lost_pmap->root_pa;
}

/*
 * A store to LOST_VA from C: 0 if it went through, 1 if it faulted.  Quiet:
 * the fault is the right answer in every round, and its line in every round
 * was 2000 lines a boot, written a byte at a time into clock_event's.
 */
static int lost_store(void)
{
	int faulted;

	pmap_user_access_begin();
	trap_expect_quiet(T_PAGE_FAULT, (uint64_t)(uintptr_t) trap_probe_faulted);
	faulted = trap_probe_write((volatile void *)(uintptr_t) LOST_VA);
	trap_expect_cancel();
	pmap_user_access_end();
	return faulted;
}

static void lost_holder(void)		/* C */
{
	int r;

	for (r = 1; r <= LOST_ROUNDS; r++) {
		while (lost_round != r && !lost_done)
			cpu_pause();
		if (lost_done)
			break;

		int loaded, faulted;

		pmap_activate(lost_pmap);
		loaded = lost_store() == 0 && lost_on_the_space();
		lost_loaded = r;

		while (lost_returned != r && !lost_done)
			cpu_pause();
		faulted = lost_store();

		if (!lost_on_the_space())
			lost_void++;		/* switched out: no answer */
		else if (!loaded)
			lost_unloaded++;
		else if (!faulted && LOST_PROT(r) == VM_PROT_NONE)
			lost_stale_none++;
		else if (!faulted)
			lost_stale_read++;
		pmap_activate(pmap_kernel());
		lost_probed = r;
	}
	thread_terminate_self();
}

static void lost_protector(void)	/* B */
{
	int r, k;

	for (r = 1; r <= LOST_ROUNDS; r++) {
		while (lost_loaded != r && !lost_done)
			cpu_pause();
		if (lost_done)
			break;

		for (k = 0; k < LOST_SPIN && pmap_extract(lost_pmap, LOST_VA) != 0;
		     k++)
			cpu_pause();
		if (pmap_extract(lost_pmap, LOST_VA) == 0 && lost_removed != r)
			lost_raced++;
		pmap_page_protect(lost_pa, LOST_PROT(r));
		lost_returned = r;
	}
	thread_terminate_self();
}

static void lost_remover(void)		/* A */
{
	int r;

	for (r = 1; r <= LOST_ROUNDS; r++) {
		if (pmap_enter(lost_pmap, LOST_VA, lost_pa,
			       VM_PROT_READ | VM_PROT_WRITE, FALSE) != PMAP_MAP_OK)
			break;
		lost_round = r;
		while (lost_loaded != r)
			cpu_pause();
		pmap_remove(lost_pmap, LOST_VA, LOST_VA + PAGE_SIZE_4K);
		lost_removed = r;
		while (lost_probed != r)
			cpu_pause();
		lost_rounds++;
	}
	lost_done = 1;
	thread_terminate_self();
}

static void bench_lost_race_flushes(void)
{
	processor_t	on[3];
	int		n = 0, i, waits;

	for (i = 0; i < NCPUS && n < 3; i++) {
		processor_t p = cpu_to_processor(i);

		if (p != PROCESSOR_NULL && p->state != PROCESSOR_OFF_LINE)
			on[n++] = p;
	}
	if (n < 3) {
		printf("pmap_bench: a remover that lost the race -- %d "
		       "processor%s, and it takes three to hold, remove and "
		       "protect at once\n", n, n == 1 ? "" : "s");
		return;
	}

	lost_pmap = pmap_create(0);
	lost_pa = pmap_table_frame();
	if (lost_pmap == PMAP_NULL || lost_pa == 0) {
		printf("pmap_bench: a remover that lost the race -- no pmap or "
		       "no frame -- WRONG\n");
		return;
	}
	lost_round = lost_loaded = lost_removed = lost_returned = 0;
	lost_probed = lost_done = 0;
	lost_rounds = lost_raced = lost_unloaded = lost_void = 0;
	lost_stale_none = lost_stale_read = 0;

	if (bench_thread_bound(lost_holder, on[2]) == THREAD_NULL
	    || bench_thread_bound(lost_protector, on[1]) == THREAD_NULL
	    || bench_thread_bound(lost_remover, on[0]) == THREAD_NULL) {
		lost_done = 1;
		printf("pmap_bench: a remover that lost the race -- no thread "
		       "-- WRONG\n");
		return;
	}

	for (waits = 0; waits < 20000 && !lost_done; waits++)
		tick_pause();

	/* As above: not finished is not destroyed. */
	if (!lost_done) {
		printf("pmap_bench: a remover that lost the race -- not finished "
		       "after %d waits, %u rounds -- WRONG\n", waits,
		       lost_rounds);
		return;
	}

	printf("pmap_bench: a remover that lost the race, %u rounds on three "
	       "processors: %u met the winner before its flush, void %u, a "
	       "store after "
	       "pmap_page_protect() returned went through %u times after "
	       "VM_PROT_NONE and %u after VM_PROT_READ, the entry not loaded "
	       "%u -- %s\n",
	       lost_rounds, lost_raced, lost_void, lost_stale_none,
	       lost_stale_read, lost_unloaded,
	       lost_stale_none + lost_stale_read != 0
	       ? "A TRANSLATION OUTLIVED THE CALL THAT TOOK IT AWAY -- WRONG"
	       : lost_unloaded != 0 || lost_rounds != LOST_ROUNDS
	       ? "the holder could not hold the entry -- WRONG"
	       : lost_void == lost_rounds
	       ? "the holder was switched out of every round: no answer, "
		 "this tests nothing -- WRONG"
	       : lost_raced == 0
	       ? "it never raced: the window is a few instructions, and this "
		 "tests nothing -- NOT ASKED"
	       : "no translation outlived the call");

	pmap_destroy(lost_pmap);
	pmap_table_frame_free(lost_pa);
}

/*
 * ── A walk of a page's mappings as one of them goes (#558) ────────────────
 *
 * pmap_page_protect() goes along a page's pv list, and a removal on another
 * processor takes an entry out of it.  To take the head out is to copy the
 * next entry up into it, so a walk that stands on the head as that is done
 * goes past the mapping that has moved there: the call returns, and the page
 * it was to make read-only is written through that one, or the page it was to
 * unmap is mapped there still.  The page's lock holds the list as it is for as
 * long as a walk lasts.
 *
 * The page is mapped at two addresses.  In each round one processor removes
 * the mapping that the head names and another protects the page, and once both
 * have returned the other mapping must be as the call asked.  The one that
 * protects waits a little longer each round before its call, as in the arm of
 * the two removers, so that its walk slides across the other's removal.
 *
 * The rounds that make the page read-only come first, and the arm ends after
 * them if one has missed the mapping: a walk there changes no list, so that a
 * kernel without the lock can still say so.  Where the page is unmapped both
 * sides change it, and with no lock what they leave can stop the machine.
 */
#define WALK_ROUNDS	20000		/* of each of the two */
#define WALK_SKEW	1024
#define WALK_HEAD	((uint64_t) 15 << PML4_SHIFT)
#define WALK_OTHER	(WALK_HEAD + PAGE_SIZE_4K)
#define WALK_PROT(r)	((r) <= WALK_ROUNDS ? VM_PROT_READ : VM_PROT_NONE)

static pmap_t		walk_pmap;
static uint64_t		walk_pa;
static volatile int	walk_go;	/* the round whose mappings are made */
static volatile int	walk_back;	/* the round whose walk has returned */
static volatile int	walk_done;
static volatile uint32_t walk_walks;	/* whether each side is in its call */
static volatile uint32_t walk_removes;
static volatile unsigned walk_rounds, walk_met;
static volatile unsigned walk_writable, walk_mapped, walk_left;

/* Whether WALK_OTHER still allows what a call with PROT was to take away. */
static int walk_missed(vm_prot_t prot)
{
	boolean_t	held = pmap_read_enter_for(WALK_OTHER);
	uint64_t	size = 0;
	pt_entry_t	*entry = pmap_walk(walk_pmap->root_pa, WALK_OTHER,
					   &size);
	int		missed = entry != PT_ENTRY_NULL
				 && (prot == VM_PROT_NONE
				     || (*entry & INTEL_PTE_WRITE) != 0);

	pmap_read_leave(held);
	return missed;
}

static void walk_protector(void)
{
	int r;

	for (r = 1; r <= 2 * WALK_ROUNDS; r++) {
		volatile unsigned k;

		while (walk_go != r && !walk_done)
			cpu_pause();
		if (walk_done)
			break;
		for (k = 0; k < (unsigned) r % WALK_SKEW; k++)
			;

		(void) atomic_swap32(&walk_walks, 1);
		if (walk_removes != 0)
			walk_met++;
		pmap_page_protect(walk_pa, WALK_PROT(r));
		(void) atomic_swap32(&walk_walks, 0);
		walk_back = r;
	}
	thread_terminate_self();
}

static void walk_remover(void)
{
	const vm_prot_t	rw = VM_PROT_READ | VM_PROT_WRITE;
	int		r;

	for (r = 1; r <= 2 * WALK_ROUNDS; r++) {
		int met;

		if (r == WALK_ROUNDS + 1 && walk_writable != 0)
			break;
		/* The first that is made is the one that the head names. */
		if (pmap_enter(walk_pmap, WALK_HEAD, walk_pa, rw, FALSE)
		    != PMAP_MAP_OK
		    || pmap_enter(walk_pmap, WALK_OTHER, walk_pa, rw, FALSE)
		       != PMAP_MAP_OK)
			break;

		walk_go = r;
		(void) atomic_swap32(&walk_removes, 1);
		met = walk_walks != 0;
		pmap_remove(walk_pmap, WALK_HEAD, WALK_HEAD + PAGE_SIZE_4K);
		(void) atomic_swap32(&walk_removes, 0);
		while (walk_back != r)
			cpu_pause();

		walk_rounds++;
		walk_met += met;
		if (walk_missed(WALK_PROT(r))) {
			if (WALK_PROT(r) == VM_PROT_NONE)
				walk_mapped++;
			else
				walk_writable++;
		}
		pmap_remove(walk_pmap, WALK_OTHER, WALK_OTHER + PAGE_SIZE_4K);
		if (pv_count(walk_pa) != 0)
			walk_left++;
	}
	walk_done = 1;
	thread_terminate_self();
}

static void bench_walk_meets_a_removal(void)
{
	processor_t	on[2];
	int		n = 0, i, waits;

	for (i = 0; i < NCPUS && n < 2; i++) {
		processor_t p = cpu_to_processor(i);

		if (p != PROCESSOR_NULL && p->state != PROCESSOR_OFF_LINE)
			on[n++] = p;
	}
	/* A walk is not preempted, so on one processor nothing meets it. */
	if (n < 2) {
		printf("pmap_bench: a walk of a page's mappings as one goes -- "
		       "one processor, so the two cannot overlap, nothing to "
		       "race\n");
		return;
	}

	walk_pmap = pmap_create(0);
	walk_pa = pmap_table_frame();
	if (walk_pmap == PMAP_NULL || walk_pa == 0) {
		printf("pmap_bench: a walk of a page's mappings as one goes -- "
		       "no pmap or no frame -- WRONG\n");
		return;
	}
	walk_go = walk_back = walk_done = 0;
	walk_walks = walk_removes = 0;
	walk_rounds = walk_met = walk_writable = walk_mapped = walk_left = 0;

	if (bench_thread_bound(walk_protector, on[1]) == THREAD_NULL
	    || bench_thread_bound(walk_remover, on[0]) == THREAD_NULL) {
		walk_done = 1;
		printf("pmap_bench: a walk of a page's mappings as one goes -- "
		       "no thread -- WRONG\n");
		return;
	}

	for (waits = 0; waits < 20000 && !walk_done; waits++)
		tick_pause();

	/* As above: not finished is not destroyed. */
	if (!walk_done) {
		printf("pmap_bench: a walk of a page's mappings as one goes -- "
		       "not finished after %d waits, %u rounds -- WRONG\n",
		       waits, walk_rounds);
		return;
	}

	printf("pmap_bench: a walk of a page's mappings as one goes, "
	       "%u rounds, in %u the two were at it together: the other "
	       "mapping was left writable %u times, mapped %u, an entry left "
	       "%u -- %s\n",
	       walk_rounds, walk_met, walk_writable, walk_mapped, walk_left,
	       walk_writable + walk_mapped + walk_left != 0
	       ? "A WALK MISSED A MAPPING -- WRONG"
	       : walk_rounds != 2 * WALK_ROUNDS
	       ? "a mapping could not be made -- WRONG"
	       : walk_met == 0
	       ? "they never met, this tests nothing -- NOT ASKED"
	       : "every one was as the call asked");

	pmap_destroy(walk_pmap);
	pmap_table_frame_free(walk_pa);
}

void
pmap_collect_bench(void)
{
	int	 want = 0;
	int	 i;
	unsigned expect;

	/*
	 * The quiet measurement first, while nothing else is building tables:
	 * it reads a global count, so anything running beside it would be
	 * measuring the neighbour.
	 */
	bench_collect_quiet();

	/*
	 * Then the price of each arm on the common path, before the arm that
	 * decides whether the chosen one is SAFE.  Order matters only in that
	 * both want a quiet machine.
	 */
	bench_compare_arms();

	bench_pmap = pmap_create(0);
	if (bench_pmap == PMAP_NULL) {
		printf("pmap_bench: no pmap -- WRONG\n");
		return;
	}

	bench_frames_at_start = pmap_table_frames_live;
	for (i = 0; i < NCPUS; i++) {
		bench_done[i] = 0;
		bench_ran_first[i] = 0;
		bench_ran_last[i] = 0;
	}
	bench_displaced_at_start = sched_bound_displaced;
	bench_start = 0;

	for (i = 0; i < NCPUS; i++) {
		processor_t p = cpu_to_processor(i);

		if (p == PROCESSOR_NULL || p->state == PROCESSOR_OFF_LINE)
			continue;
		if (bench_thread_bound(bench_worker, p) == THREAD_NULL)
			continue;
		want++;
	}

	printf("pmap_bench: %d workers, %d iterations each and as many as the "
	       "collector's %d passes take, one leaf table apiece under a "
	       "shared PDPT and PD\n", want, BENCH_ITERATIONS,
	       BENCH_COLLECTIONS);

	bench_collections = 0;
	bench_taken = 0;
	bench_collected = 0;

	bench_start = 1;

	/*
	 * ⚠️ A bounded wait, and it reports a timeout rather than hanging.  A
	 * bench that stops the boot when a worker never starts costs a whole
	 * run to find out; one that says how many finished names the failure.
	 */
	{
		/*
		 * ⚠️ THE WAIT YIELDS, IT DOES NOT SPIN, AND THAT IS THE WHOLE
		 * DIFFERENCE BETWEEN A RACE AND A FAMINE.
		 *
		 * This was a busy loop with a spin budget, and the budget kept
		 * becoming the verdict: three runs reported "only 1 of 8
		 * workers finished -- WRONG" with the workers at iteration
		 * 1604, then 721, then 576 of 2000 and still climbing.  Raising
		 * the budget tenfold made it WORSE, which is the clue -- the
		 * spinner is a ninth runnable thread on eight processors, and
		 * every processor it holds is one a BOUND worker cannot run on
		 * at all.  The instrument was eating the subject.
		 *
		 * tick_pause() gives the processor up for a tick instead (#1025:
		 * mutex_pause() did, until its millisecond became one).  The
		 * collector then runs about once per tick for the whole run,
		 * which is frequent enough to meet the workers and cheap enough
		 * to leave them the machine.
		 */
		int done = 0, waits;

		for (waits = 0; waits < 20000 && done < want; waits++) {
			int	 k;
			unsigned was = pmap_table_frames_live;

			/*
			 * 🔥 THE COLLECTOR RUNS HERE, against them: eight
			 * workers building and tearing down leaf tables while
			 * pmap_collect() tries to take the empty ones away.
			 *
			 * ⚠️ A collection that finds anything to take costs TWO
			 * GRACE PERIODS, and a grace period ends only when
			 * every processor has passed through depth zero -- so
			 * its latency is set by how often the readers are
			 * OUTSIDE a read section.  These workers are inside one
			 * much of the time, so one collection can cost several
			 * clock ticks.  That cost is real, it is paid by the
			 * rare operation exactly as intended, and it is why
			 * this cannot be run in a tight loop.
			 */
			if (bench_collections < BENCH_COLLECTIONS) {
				pmap_collect(bench_pmap);
				bench_collections++;
				if (pmap_table_frames_live < was)
					bench_taken += was
						     - pmap_table_frames_live;
			} else
				bench_collected = 1;

			tick_pause();

			done = 0;
			for (k = 0; k < NCPUS; k++)
				done += bench_done[k];
		}

		bench_collected = 1;		/* and after a timeout too */
		bench_said_where(-1);		/* #615 */
		if (done < want) {
			/*
			 * ⚠️ How far each one got, not just how many finished.
			 * That is what tells a wedged run from a slow one, and
			 * without it three separate runs were reported as
			 * failures of the pmap when they were failures of the
			 * budget.
			 */
			printf("pmap_bench: only %d of %d workers finished "
			       "after %d waits, %u collections, %u tables "
			       "taken -- WRONG\n",
			       done, want, waits, bench_collections,
			       bench_taken);
			for (i = 0; i < NCPUS; i++)
				if (bench_pa[i] != 0)
					printf("  cpu %d reached iteration "
					       "%d of %d\n", i,
					       bench_iter[i],
					       BENCH_ITERATIONS);
			return;
		}
	}

	/*
	 * Every witness, and the frame it names.
	 *
	 * This is the check that a concurrent collector loses nothing.  A table
	 * unlinked while a mapping was being written into it takes the mapping
	 * with it and pmap_enter still answers success, so nothing else in this
	 * run would notice.
	 */
	{
		int lost = 0, wrong = 0;

		for (i = 0; i < NCPUS; i++) {
			uint64_t got;

			if (bench_done[i] == 0 || bench_pa[i] == 0)
				continue;

			got = pmap_extract(bench_pmap, bench_witness_va(i));
			if (got == 0)
				lost++;
			else if (got != bench_pa[i])
				wrong++;
		}

		/*
		 * ⚠️ One processor is not a failure to race, it is a
		 * configuration in which there is no race to have: the
		 * collector runs on the same processor as the worker, so the
		 * two can never be inside the tables at the same instant.
		 * Saying "IT NEVER RACED" there would put an alarm on the
		 * uniprocessor for behaving exactly as it must.
		 *
		 * With more, a collector that took nothing in all its passes
		 * is WRONG: the workers go on until it has made them (#1122).
		 */
		printf("pmap_bench: the collector ran %u times during the run "
		       "and took %u tables out from under the workers -- %s\n",
		       bench_collections, bench_taken,
		       want <= 1
		       ? "one processor, so there was no overlap to have -- "
			 "what follows is the uniprocessor's own answer"
		       : bench_taken > 0
		       ? "the race happened"
		       : "IT NEVER RACED, and what follows tests nothing -- "
			 "WRONG");

		printf("pmap_bench: %d witness mappings across a running "
		       "collector: %d lost, %d naming the wrong frame (%s)\n",
		       want, lost, wrong,
		       (lost == 0 && wrong == 0)
		       ? "every mapping survived the race"
		       : "A MAPPING WAS LOST TO pmap_collect -- WRONG");

		/*
		 * And the count, which catches what the witnesses cannot.
		 *
		 * A mapping written into a table the collector had just
		 * unlinked is not lost to the caller -- pmap_enter answers
		 * success -- and the following pmap_remove then finds nothing
		 * to remove, so the space is left believing it holds one more
		 * page than it does.  Each worker ends with exactly its
		 * witness, so the count is answerable to the last unit.
		 */
		printf("pmap_bench: resident pages %d, expected %d (%s)\n",
		       pmap_resident_count(bench_pmap), want,
		       pmap_resident_count(bench_pmap) == want
		       ? "every map/unmap pair balanced across the collector"
		       : "A MAPPING WENT INTO AN UNLINKED TABLE -- WRONG");
	}

	/*
	 * Now collect what the run left behind, with nothing else running.
	 *
	 * Each worker's loop table is empty at this point -- its last act was a
	 * pmap_remove -- so a collection to exhaustion must take every one of
	 * them and leave exactly the witnesses' tables plus the page directory
	 * and PDPT they share.  Which is the same expectation the run already
	 * had, arrived at through the collector rather than around it.
	 */
	{
		int	 rounds;
		unsigned reclaimed = bench_collect_all(bench_pmap, &rounds);

		printf("pmap_bench: a final collection took %u empty leaf "
		       "tables in %d rounds\n", reclaimed, rounds);
	}

	/*
	 * ⚠️ want + 2, and the two are the point of the arrangement.
	 *
	 * Every worker builds its own LEAF, and they all share one PDPT and one
	 * PD above it -- which also have to be created, once, by whichever
	 * worker gets there first.  The first version of this expected `want'
	 * and reported a race on a run that had none: an expectation that
	 * forgets part of what it asked for reads a correct result as a defect,
	 * which is the same way round as a check that cannot fail.
	 */
	expect = bench_frames_at_start + (unsigned) want + 2;

	printf("pmap_bench: %d workers done, interior tables %u -> %u, "
	       "expected %u (%s)\n",
	       want, bench_frames_at_start, pmap_table_frames_live, expect,
	       pmap_table_frames_live == expect
	       ? "one witness leaf each plus the shared PD and PDPT, "
		 "nothing lost"
	       : "TABLES LOST TO A RACE -- WRONG, the pmap needs a lock (#455)");

	/*
	 * And then destroy the space, which is the question a lock does not
	 * answer: pmap_destroy() reclaims by WALKING THE TREE, and a table lost
	 * to the race is linked to nothing -- it is not in the tree to be
	 * found.  So whatever is left standing here is leaked for the lifetime
	 * of the machine, and no collector that walks can ever see it.
	 */
	pmap_destroy(bench_pmap);
	printf("pmap_bench: after pmap_destroy, interior tables %u (started at "
	       "%u) -- %s\n",
	       pmap_table_frames_live, bench_frames_at_start,
	       pmap_table_frames_live == bench_frames_at_start
	       ? "every table came back"
	       : "the lost ones are UNREACHABLE: a walk cannot find them -- WRONG");

	bench_remove_race();
	bench_lost_race_flushes();
	bench_walk_meets_a_removal();
}
