/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * x86-64 pmap: the machine-dependent physical map (#407, MD contract 2/6).
 */

#include <stdint.h>


#include <cpu/regs.h>
#include <boot/bootarg.h>	/* #412: boot_flag */
#include <cpu/percpu.h>		/* which space this processor has loaded (#439) */
#include <pmap/bootmem.h>
#include <pmap/layout.h>
#include <pmap/map.h>
#include <pmap/pmap.h>
#include <pmap/pte.h>
#include <pmap/pv.h>
#include <pmap/tlb.h>
#include <pmap/walk.h>
#include <trap/trap.h>

#include <pmap/direct.h>
#include <vm/vm_page.h>
#include <vm/vm_object.h>	/* #455: the object a table frame is findable in */
#include <kern/thread.h>	/* #459: current_thread */	/* vm_page_grab / vm_page_wire (#458) */
#include <sync/atomic.h>		/* atomic_cmpxchg64 (#455) */
#include <kern/zalloc.h>	/* #456: the pmap zone, once there is one */

/*
 * The kernel pmap is a single object, not allocated: it has to exist before
 * any allocator does, and it lives as long as the kernel.  Its tables are
 * the ones boot.S and the direct map already built.
 */
struct pmap kernel_pmap_store;

void pmap_bootstrap(void)
{
	kernel_pmap_store.root_pa = read_cr3() & INTEL_PTE_PFN;
	kernel_pmap_store.ref_count = 1;
}

/*
 * Where the pmaps themselves come from (#456).
 *
 * TWO allocators, and which one a given pmap came from has to be answerable
 * for the lifetime of the system rather than during boot:
 *
 *   - before pmap_init(), a fixed pool, because there is no allocator yet.
 *     A slot with no references is free, so a destroyed space's slot comes
 *     back -- unlike its frames;
 *   - after it, a zone, and no ceiling.
 *
 * ⚠️ The pool does NOT go away when the zone appears.  Spaces made before
 * pmap_init() outlive the boot, so pmap_free() has to recognise a slot and
 * must never hand one to zfree(): that writes a pointer into static storage
 * onto the zone's free list, and the fault surfaces at some unrelated
 * allocation, arbitrarily far from here.  The address range answers it, and
 * the array is the only thing that can.
 */
/*
 * 🔑 FOUR, and the number is a measurement.  The boot reports its own high
 * water mark from pmap_init() -- "pmap: N of M boot pool slots used before the
 * zone existed" -- and N is ONE: the space the machine-dependent self-tests
 * build and tear down before the VM is up.  Sixteen was never a count of
 * anything; it was what somebody wrote when nothing could be allocated.
 *
 * Four rather than one because the pool costs a few bytes of BSS a slot and a
 * self-test that wants two spaces at once should not have to come back here.
 * And if it ever does run out, pmap_alloc() now says so by name and by number
 * instead of returning PMAP_NULL into a resource error that mentions neither.
 *
 * ⚠️ Six, and it did come back here (#412).  What counts is the spaces alive
 * at once: while the boot runs on one processor a destroyed space gives its
 * slot back on the spot, since urmach_call_rcu() runs the callback at once
 * when no other processor is running (kern/rcu.c, since #566).  The PCID
 * test's first version wanted nine spaces together and ran out; today's holds
 * three (S1, S2 and the third its [1]'s control remaps in), which with the
 * space that straddles the boundary brings the boot to four of six -- the line
 * pmap_init() prints, under KVM on OMEGA on 13/10/2026, three before S3.
 */
#define PMAP_BOOT_MAX	6

static struct pmap	pmap_pool[PMAP_BOOT_MAX];
static zone_t		pmap_zone;		/* ZONE_NULL until pmap_init() */

/*
 * The high-water mark of the pool, so its size can be a measurement rather
 * than a number somebody once wrote.  Reported by pmap_init(), which is the
 * moment the pool stops growing.
 */
static unsigned		pmap_pool_high_water;

/*
 * The case the two-allocator split lives or dies on (#456): a space made from
 * the pool, still alive when the zone appears, destroyed afterwards.  A test
 * written after the boot cannot construct it -- by then pmap_alloc() only
 * hands out zone elements -- so it is armed from the machine-dependent
 * self-tests and collected by pmap_init().
 */
static pmap_t		pmap_boundary_probe = PMAP_NULL;
static unsigned		pmap_pool_frees;
static pmap_t	pmap_boundary_slot = PMAP_NULL;	/* #1122: once destroyed */

static boolean_t	pmap_from_pool(pmap_t pmap);

/*
 * Page-table frames alive right now (#455).
 *
 * The interior tables only -- the leaves name pages owned by VM objects and
 * are not this layer's.  Incremented where a table is created (map.c's
 * next_table) and decremented where one is released, so the difference across
 * a map/unmap pair is what pmap_collect() would have to give back.
 *
 * ⚠️ Maintained atomically, because the whole point of it is to be exact.  It
 * was a plain unsigned under a comment saying that was deliberate -- true
 * while it was only ever touched from a boot self-test, and false the moment
 * eight processors build tables at once, which is precisely the run it exists
 * to judge.  A counter of lost updates that itself loses updates reports the
 * instrument instead of the subject, and this bench has already made that
 * mistake once with its own workers-done tally.
 */
unsigned	pmap_table_frames_live;
/*
 * Has pmap_init() run?  It is what pmap_table_frame() below asks, and the
 * whole reason this variable exists (#458).
 */
int	pmap_initialized = 0;

/*
 * Which arm of the writer-writer exclusion is in force (#455).  The bit, until
 * collect_bench.c asks for the other one to measure it.
 */
int	pmap_writer_arm = PMAP_ARM_COLLECT_BIT;

/*
 * The object every page-table frame taken from the VM is registered in (#455).
 *
 * 🔑 It exists so that a frame can be GIVEN BACK.  vm_page_grab() answers with
 * a vm_page_t and the pmap keeps only the physical address out of it; nothing
 * in the machine-independent tree maps a physical address back to its page, so
 * without a record of our own a table frame could be allocated and never
 * released.  That is not a theoretical gap: before this, freeing a table called
 * boot_frame_free(), which after vm_page_bootstrap() threads the frame onto a
 * list that nothing pops from -- so every table pmap_destroy() "reclaimed"
 * after the VM came up was lost to both allocators.  A pmap_collect() built on
 * that would have given the pageout daemon nothing, which is the complaint #455
 * was opened about.
 *
 * The offset is the physical address, so vm_page_lookup() is the reverse map.
 * i386 does the same thing under the name pmap_object.
 *
 * ⚠️ STATIC STORAGE, like kernel_pmap_store at the top of this file and for the
 * same reason: it has to exist before the allocator that would allocate it.
 * vm_object_allocate() was tried first and the boot said no --
 *
 *   panic(cpu 0): zalloc: recursive grow on zone "non-kernel map entries"
 *                 before scheduler is up
 *   ... zalloc <- vm_map_find_space <- kernel_memory_allocate <- zalloc
 *       <- vm_object_allocate <- pmap_init
 *
 * -- because pmap_init() runs three lines before zone_init(), so growing a zone
 * there goes to kernel_memory_allocate() and back into the pmap.  i386 dodges
 * this by creating its object lazily at the first table growth, which merely
 * moves the recursion somewhere less predictable; _vm_object_allocate() removes
 * it, because storage the caller owns needs no allocator at all.
 */
static struct vm_object	pmap_table_object_store;
static vm_object_t	pmap_table_object = VM_OBJECT_NULL;

/*
 * The second half of pmap initialisation, run by the machine-independent
 * startup once the virtual memory system is up.
 *
 * It flips one flag, and that flag is load-bearing: it is the moment this
 * pmap stops taking physical frames from the boot allocator and starts taking
 * them from the VM.  See pmap_table_frame().
 *
 * And it creates the zone that removes the sixteen-space ceiling (#456).
 *
 * ⚠️ zinit() before zone_init(), which is three lines further down in
 * vm_mem_bootstrap().  That is not an oversight to tidy up: vm_map_init()
 * creates four zones from the line above this call, so a zone made here is as
 * ready as those are.  zone_init() gives the zones their backing map; zinit()
 * only describes one.
 */
void
pmap_init(void)
{
	pmap_zone = zinit((vm_size_t) sizeof(struct pmap),
			  512 * (vm_size_t) sizeof(struct pmap),
			  (vm_size_t) PAGE_SIZE,
			  "physical maps");

	/*
	 * And the object that makes a table frame findable again (#455).
	 *
	 * Its size bounds the offsets it will be asked about, and the offsets
	 * are physical addresses: direct_map_covered is where the boot
	 * allocator stops handing out frames, so it is exactly the bound and
	 * not a guess.  vm_page_insert() asserts against it.
	 */
	_vm_object_allocate((vm_size_t) direct_map_covered,
			    &pmap_table_object_store);
	pmap_table_object = &pmap_table_object_store;

	/*
	 * What the boot actually needed, said out loud once, so the pool's size
	 * is answerable.  The number is the thing #456 asked to be measured
	 * rather than assumed, and this is the only moment it is final.
	 */
	printf("pmap: %u of %u boot pool slots used before the zone existed\n",
	       pmap_pool_high_water, (unsigned) PMAP_BOOT_MAX);

	/*
	 * And the space that straddles the boundary, destroyed here -- with the
	 * zone open, so pmap_free() has a wrong answer available to give.
	 * ⚠️ Before pmap_initialized is set: pmap_destroy() releases page-table
	 * frames, and until that flag flips they go back to the allocator they
	 * came from.
	 */
	if (pmap_boundary_probe != PMAP_NULL) {
		pmap_t	 probe = pmap_boundary_probe;

		/*
		 * ⚠️ THE FREE IS NO LONGER SYNCHRONOUS (#566): pmap_destroy()
		 * queues the struct and returns, and pmap_free() runs from the
		 * callback, after a grace period and once there is an idle loop
		 * or a tick to run it in, neither of which exists yet.  So
		 * which allocator the space goes back to is asked later, once
		 * it has gone (pmap_boundary_probe_report()).  It was answered
		 * here from the probe's address, before the destroy: "pool",
		 * whatever pmap_free() did with it (#1122).
		 */
		pmap_boundary_slot = probe;
		pmap_boundary_probe = PMAP_NULL;
		pmap_destroy(probe);
	}

	pmap_initialized = 1;
}

/*
 * Keep one pool pmap alive past pmap_init(), so the boundary case above has a
 * subject.  Called from the machine-dependent self-tests, which are the only
 * code that runs while the pool is the only allocator.
 */
void
pmap_boundary_probe_arm(void)
{
	if (pmap_boundary_probe == PMAP_NULL)
		pmap_boundary_probe = pmap_create(0);
}

/*
 * #1122: where it went.  pmap_destroy() leaves a slot's count at -1 and
 * pmap_free() writes 0 in it, in the pool's branch alone, and nobody is given a
 * slot once the zone is open.  Thread context, with the processors up: its
 * grace period ends then, in far less than the two seconds given to it.
 */
void
pmap_boundary_probe_report(void)
{
	volatile int	*count;
	int		waits;

	if (pmap_boundary_slot == PMAP_NULL)
		return;			/* none was made */
	count = (volatile int *) &pmap_boundary_slot->ref_count;
	for (waits = 0; waits < 200 && *count != 0; waits++)
		tick_pause();
	printf("pmap: a space made before the zone and freed once it was open "
	       "%s, %u of the pool's freed so far (#456)\n", *count == 0 ?
	       "went back to the pool" : "never went back to the pool that it "
	       "came from -- WRONG", pmap_pool_frees);
}

/*
 * A zeroed physical frame to hold a page table (#458).
 *
 * ⚠️ The two eras, and why this cannot be one call.
 *
 * Before the virtual memory system exists, physical memory belongs to
 * x86_64/pmap/bootmem.c and boot_frame_alloc() is the only way to get any.
 *
 * After it exists, that allocator is EMPTY -- and not by accident.  The VM
 * takes every remaining physical page during vm_page_bootstrap(), one at a
 * time, through pmap_next_page(), and pmap_next_page() on this machine *is*
 * boot_frame_alloc().  So the moment the VM has finished counting memory, the
 * boot allocator has none left to give, forever.
 *
 * That is exactly the bug this function was written for.  next_table() called
 * boot_frame_alloc() unconditionally, so the first mapping that needed a new
 * page table after the VM came up got PMAP_MAP_NO_FRAME -- and the machine-
 * independent PMAP_ENTER() macro DISCARDS pmap_enter's return value, so
 * nothing noticed.  kmem_alloc() reported success, handed back an address
 * with no physical page behind it, and the kernel died on the first byte it
 * wrote there, three subsystems later, in ipc_hash_init().
 *
 * i386 has the same two eras and the same flag; it calls vm_page_grab() in
 * pmap_expand() once pmap_initialized is set.
 */
uint64_t
pmap_table_frame(void)
{
	vm_page_t	m;
	uint64_t	pa;
	volatile uint64_t *frame;
	if (!pmap_initialized)
		return boot_frame_alloc();

	/*
	 * Wait for a page rather than fail, now that there is something to
	 * wait on (#459).
	 *
	 * #458 left a panic here, under a comment saying waiting was the right
	 * answer for a running system and would arrive with preemption.  It
	 * has: the clock ticks, quanta expire, and a thread that blocks is
	 * resumed.  So this is the loop i386 has always had.
	 *
	 * ⚠️ Gated on there being a thread to block, not on pmap_initialized.
	 * Those are different moments: the pmap is initialised well before the
	 * first thread runs, and VM_PAGE_WAIT() in that window would block a
	 * boot path no scheduler will ever come back to -- a hang with no
	 * message, which is worse than the panic it replaces.  Before there is
	 * a thread, saying so and stopping is still the only honest answer.
	 */
	while ((m = vm_page_grab()) == VM_PAGE_NULL) {
		if (current_thread() == THREAD_NULL)
			panic("pmap_table_frame: out of physical memory for a "
			      "page table, and no thread yet to wait on one "
			      "(#459)");
		VM_PAGE_WAIT();
	}

	pa = (uint64_t) m->phys_addr;

	/*
	 * Wired, so the pageout daemon never takes back a page that a page
	 * table is living in -- and registered, so that this page can be found
	 * again from its physical address when the table it holds is released
	 * (#455).  The registration is the half that was missing: the wire is
	 * what keeps the page, the object is what lets it go.
	 */
	vm_object_lock(pmap_table_object);
	vm_page_insert(m, pmap_table_object, (vm_offset_t) pa);
	vm_page_lock_queues();
	vm_page_wire(m);
	vm_page_unlock_queues();
	vm_object_unlock(pmap_table_object);

	/*
	 * Zeroed, because a page table built on whatever the previous owner
	 * left walks into memory nobody accounted for.  Through the direct
	 * map: every physical page is already addressable there, so this needs
	 * no temporary mapping -- which is fortunate, since making one is what
	 * we are in the middle of.
	 */
	frame = (volatile uint64_t *) (uintptr_t) phys_to_direct(pa);
	for (unsigned i = 0; i < PAGE_SIZE_4K / sizeof(uint64_t); i++)
		frame[i] = 0;

	return pa;
}

/*
 * Give a page-table frame back to whichever allocator it came from (#455).
 *
 * The two eras of pmap_table_frame(), read in the other direction -- and the
 * era cannot be read off pmap_initialized here, because a frame taken before
 * the flag flipped is very often released after it.  The frame's own
 * membership answers instead: a page taken from the VM is registered in
 * pmap_table_object, a boot frame is not, so the lookup IS the question.
 * That is the same shape #456 uses to tell a pool pmap from a zone element,
 * and for the same reason -- the boundary outlives the boot.
 *
 * ⚠️ It can block: vm_page_lookup() takes a bucket mutex and the queues lock is
 * a mutex too.  So it must not be called from inside an RCU read section, which
 * is why map.c hoists the frame it has to hand back out past pmap_read_leave()
 * and why pmap_collect() frees only after its grace period has ended.
 */
void
pmap_table_frame_free(uint64_t pa)
{
	vm_page_t	m = VM_PAGE_NULL;

	if (pmap_table_object != VM_OBJECT_NULL) {
		vm_object_lock(pmap_table_object);
		m = vm_page_lookup(pmap_table_object, (vm_offset_t) pa);
		if (m != VM_PAGE_NULL) {
			/*
			 * vm_page_free() unwires it, takes it out of the
			 * object, and puts it on the free list -- the whole
			 * point of the exercise, and the reason the pageout
			 * daemon gets something back for asking.
			 */
			vm_page_lock_queues();
			vm_page_free(m);
			vm_page_unlock_queues();
		}
		vm_object_unlock(pmap_table_object);
	}

	if (m == VM_PAGE_NULL)
		boot_frame_free(pa);
}

/* Is this pmap one of the boot pool's slots, rather than a zone element? */
static boolean_t pmap_from_pool(pmap_t pmap)
{
	return pmap >= &pmap_pool[0] && pmap < &pmap_pool[PMAP_BOOT_MAX];
}

static pmap_t pmap_alloc(void)
{
	unsigned i;

	if (pmap_zone != ZONE_NULL)
		return (pmap_t) zalloc(pmap_zone);

	for (i = 0; i < PMAP_BOOT_MAX; i++)
		if (pmap_pool[i].ref_count == 0) {
			if (i + 1 > pmap_pool_high_water)
				pmap_pool_high_water = i + 1;
			return &pmap_pool[i];
		}

	/*
	 * ⚠️ The limit, by name and by number.
	 *
	 * Returning PMAP_NULL here becomes a task_create that fails with a
	 * resource error, and nothing between the two mentions a pool or a
	 * count -- so the report names neither the thing that ran out nor how
	 * much of it there was.  That is the shape #456 was opened about, and
	 * it costs one line to not have.
	 */
	printf("pmap_alloc: the boot pool of %u address spaces is full, and "
	       "pmap_init() has not run yet to open the zone\n",
	       (unsigned) PMAP_BOOT_MAX);
	return PMAP_NULL;
}

static void pmap_free(pmap_t pmap)
{
	/*
	 * A pool slot is freed by having no references -- there is nowhere to
	 * return it to.  pmap_destroy() leaves the count at -1, for the grace
	 * period that comes before this (#566), and pmap_create()'s error path
	 * frees a pmap it never finished, with whatever the slot had.
	 */
	if (pmap_from_pool(pmap)) {
		pmap->ref_count = 0;
		pmap_pool_frees++;
		return;
	}

	zfree(pmap_zone, (vm_offset_t) pmap);
}


/*
 * The first PML4 slot of the kernel half.  Entries from here up are the
 * kernel's and are shared into every space; everything below is the space's
 * own.  Deriving it from the layout keeps the split in one place: five-level
 * paging moves the boundary along with KERNEL_HALF_BASE.
 */
#define KERNEL_PML4_FIRST	pml4_index(KERNEL_HALF_BASE)

_Static_assert(KERNEL_PML4_FIRST == 256, "the halves are not evenly split");

/* #412: ctx_id 0 is the kernel's, and never a slot's owner. */
static volatile uint64_t pmap_ctx_next = 1;

pmap_t pmap_create(uint64_t size)
{
	const pt_entry_t *kroot;
	pt_entry_t *root;
	uint64_t root_pa;
	pmap_t pmap = PMAP_NULL;

	/*
	 * A non-zero size asks for a map covering part of a space rather than
	 * a space, which this backend does not build — the same answer the
	 * i386 one gives, and for the same reason: refusing lets the caller
	 * treat the map as software-only, while handing back a full address
	 * space would have it believe it got what it asked for and pay a root
	 * frame for something it will never translate through.
	 */
	if (size != 0)
		return PMAP_NULL;

	pmap = pmap_alloc();
	if (pmap == PMAP_NULL)
		return PMAP_NULL;

	pmap->resident_count = 0;
	/*
	 * ⚠️ And the lock, because zalloc() does not zero.  A zone element
	 * arrives holding whatever the previous owner left, so a field added to
	 * this struct is uninitialised until somebody writes it -- and a spin
	 * lock that arrives already taken is never released by anybody (#455).
	 */
	pmap->collect_lock = 0;

	/*
	 * 🔥 And the processor set, for exactly the reason the paragraph above
	 * gives -- which was written for #455 and then did not stop #439 making
	 * the same mistake three lines later.
	 *
	 * A new space is loaded on nobody.  Left uninitialised it arrives
	 * holding the zone's poison, and the first shootdown reads that as the
	 * set of processors to interrupt: `ipi: a processor in a targeted
	 * cross-call never answered (mask 0xf5eef5eef5eef5ee, 48 expected, 6
	 * arrived)'.  The mask in that message is what made it one look instead
	 * of an afternoon, which is the argument for putting the value in a
	 * panic rather than the fact of it.
	 */
	pmap->cpus_using = 0;

	/*
	 * #412: a name no slot on any processor can already hold, so the first
	 * switch into the space misses and discards what its PCID held before:
	 * pmap_cr3_for() finds a slot by ctx_id alone, and the generation's
	 * starting value plays no part in it.
	 */
	pmap->ctx_id = atomic_add64(&pmap_ctx_next, 1);
	pmap->tlb_gen = 1;

	/*
	 * 🔥 pmap_table_frame() and not boot_frame_alloc(), which is what this
	 * said and is the same defect #458 fixed one function away (#422).
	 *
	 * The boot allocator is EMPTY after vm_page_bootstrap() -- the VM takes
	 * every remaining page through pmap_next_page(), which on this machine
	 * *is* boot_frame_alloc().  So this worked for every space created
	 * during bring-up and for none created afterwards, which means every
	 * task: the bootstrap task got a map with no address space at all,
	 * silently, and ran on the kernel's page tables.
	 *
	 * ⚠️ The comment above pmap_table_frame() describes this failure exactly
	 * and was written for a different caller.  Correcting a defect by
	 * reading closes the one you are looking at and not the one beside it;
	 * the class here is "asks the boot allocator for a frame after the VM
	 * has taken it over", and its members are this, the large-page split in
	 * map.c, and pv_alloc() in pv.c.  pmap_next_page() is the fourth and is
	 * correct: it is the transfer itself.
	 */
	root_pa = pmap_table_frame();		/* arrives zeroed */
	if (root_pa == 0) {
		/*
		 * ⚠️ Said out loud, and it was not (#422).
		 *
		 * A PMAP_NULL here becomes a task with a map and no address
		 * space: vm_map_create() accepts it, task_create_local() returns
		 * success, and pmap_activate() is then handed a null and does
		 * nothing -- so the task runs on whatever tables the processor
		 * already had.  Its own.  The kernel's.
		 *
		 * The symptom is not an allocation failure anywhere.  It is a
		 * user thread taking an instruction fetch refused at an address
		 * that IS mapped -- by the low identity mapping left over from
		 * early boot -- three layers from the allocator that answered
		 * no.  Everything in between reported success.
		 */
		printf("pmap_create: no frame for a page-table root -- this "
		       "task would have no address space at all\n");
		/*
		 * ⚠️ pmap_free() and not `ref_count = 0'.  Zeroing the count is
		 * how a POOL slot is returned, and it was the whole of this path
		 * while the pool was the only allocator; on a zone element it
		 * returns nothing and leaks one pmap per failure (#456).
		 */
		pmap_free(pmap);
		return PMAP_NULL;
	}

	/*
	 * Share the kernel half by pointing at the same next-level tables, not
	 * by copying them: a mapping the kernel changes later is then seen by
	 * every space at once, because they are all reading the one table.
	 * Only these top-level entries are duplicated.
	 */
	root = (pt_entry_t *)(uintptr_t)phys_to_direct(root_pa);
	kroot = (const pt_entry_t *)(uintptr_t)
		phys_to_direct(kernel_pmap_store.root_pa);

	for (unsigned i = KERNEL_PML4_FIRST; i < PTES_PER_TABLE; i++)
		root[i] = kroot[i];

	pmap->root_pa = root_pa;
	pmap->ref_count = 1;
	return pmap;
}

/*
 * ⚠️ Atomic, and this one decides whether an address space is torn down while
 * somebody still holds it (#455).
 *
 * Two processors taking a reference at once with `count++' lose one of the
 * two increments, and the loss does not show up here -- it shows up as the
 * last pmap_destroy() finding a count of zero one release too early and
 * freeing the tables under whoever still had the map.  The same class as
 * resident_count above, with a much worse failure at the end of it.
 */
void pmap_reference(pmap_t pmap)
{
	if (pmap != PMAP_NULL)
		atomic_add32((volatile uint32_t *) &pmap->ref_count, 1);
}

/* The index shift of each paging level, deepest first. */
static const unsigned level_shift[] = {
	PT_SHIFT, PD_SHIFT, PDPT_SHIFT, PML4_SHIFT
};

/*
 * Give back every table below `table_pa`, and the table itself.
 *
 * What is freed is the space's own scaffolding, never what it was pointing
 * at: a leaf names a page belonging to some VM object, which outlives the
 * mapping and is not this layer's to reclaim.  Leaves are visited only to
 * strike them from the physical index — an entry naming a pmap that no
 * longer exists would be followed by the next pmap_page_protect on that
 * page, into a root that has since been handed to someone else.
 *
 * `level` counts up from 1 at the page table, so it indexes level_shift
 * directly and the recursion is at most four deep.
 */
static void pmap_free_tables(uint64_t table_pa, unsigned level,
			     uint64_t va_base, pmap_t pmap)
{
	const pt_entry_t *table =
		(const pt_entry_t *)(uintptr_t)phys_to_direct(table_pa);

	for (unsigned i = 0; i < PTES_PER_TABLE; i++) {
		pt_entry_t e = table[i];
		uint64_t va;

		if (!pte_is_valid(e))
			continue;

		va = va_base + ((uint64_t)i << level_shift[level - 1]);

		if (level == 1) {
			pv_remove(pte_to_pa(e), pmap, va);
			continue;
		}

		/* A large page is a leaf too: no table under it to free. */
		if (pte_is_leaf(e))
			continue;

		pmap_free_tables(pte_to_pa(e), level - 1, va, pmap);
	}

	pmap_table_frame_free(table_pa);
	atomic_add32((volatile uint32_t *) &pmap_table_frames_live,
		     (uint32_t) -1);
}

/*
 * 🔴 THE STRUCT GETS THE GRACE PERIOD THE TABLES HAVE ALWAYS HAD (#558).
 *
 * That asymmetry is what made the fault possible.  vminit.c gives a page table
 * two waits before it is freed, one for writers and one for READERS -- "the
 * callers of pmap_walk(), which hold a pointer into the table after the walk
 * returns" -- and the pmap struct, which those same readers hold a pointer to,
 * got none.  A walk of a page's pv list dereferences `pv->pmap', and a struct
 * handed back to its zone and reissued is a `->root_pa' holding whatever now
 * lives at that offset: a page-table walk whose frame is a kernel pointer,
 * which is the crash this issue was opened for.
 *
 * 🔑 THE ARGUMENT IS LOCAL, AND THAT IS THE POINT.  A reader holds a pmap read
 * section across both the load of `pv->pmap' and its use; this waits for every
 * such section to end before the struct is freed.  Nothing in it depends on
 * who calls pmap_destroy(), or on what vm_map_destroy() did first, or on the
 * page lock -- which is still taken, for the LIST, and is a different question
 * from the STRUCT's lifetime.
 *
 * ⚠️ An earlier version of this fix rested on an order instead: the only caller
 * empties the map first, so every pv_remove() has already run.  True today, and
 * the reason it is not enough is that it stops being true silently -- a second
 * caller, or a teardown that does not empty first, and the defect returns with
 * nothing in this file to say so.  A fix that needs a paragraph about a
 * different file to be correct is a fix waiting to be broken.
 */
/*
 * What a grace period hands back (#566).  The head is inside the struct being
 * freed, so the struct is found by stepping back from it -- and nothing may
 * touch that struct between the call and this, which is the contract
 * urmach_call_rcu() states.
 */
static void pmap_free_rcu(struct urmach_rcu_head *h)
{
	pmap_free((pmap_t) ((char *) h - __builtin_offsetof(struct pmap,
							    rcu_head)));
}

void pmap_destroy(pmap_t pmap)
{
	const pt_entry_t *root;

	if (pmap == PMAP_NULL || pmap == pmap_kernel())
		return;

	/*
	 * The release, and it is the same operation as the acquire read the
	 * other way: what the exchange answers is what the count held at the
	 * instant it subtracted.  One means this call took the last reference
	 * away; anything greater means somebody else still holds one.
	 */
	if (atomic_add32((volatile uint32_t *) &pmap->ref_count,
			 (uint32_t) -1) != 1)
		return;

	root = (const pt_entry_t *)(uintptr_t)phys_to_direct(pmap->root_pa);

	/*
	 * The lower half only.  Everything from KERNEL_PML4_FIRST up points at
	 * tables the kernel owns and every other space is still using — freeing
	 * those would hand the kernel's own page tables to the next caller who
	 * asked for a frame, and the damage would surface anywhere but here.
	 */
	for (unsigned i = 0; i < KERNEL_PML4_FIRST; i++)
		if (pte_is_valid(root[i]))
			pmap_free_tables(pte_to_pa(root[i]), 3,
					 (uint64_t)i << PML4_SHIFT, pmap);

	pmap_table_frame_free(pmap->root_pa);
	pmap->root_pa = 0;

	/*
	 * ⚠️ AFTER root_pa is cleared and before the struct is handed back --
	 * and QUEUED rather than waited for (#566).
	 *
	 * A reader that entered before this point may be standing on a
	 * `pv->pmap' that names this space; when this returns, every one of
	 * them has left its section.  What it finds meanwhile is root_pa zero,
	 * which pmap_walk() answers with PT_ENTRY_NULL rather than a fault --
	 * the mapping is gone, which is the truth.  ⚠️ That answer is a guard
	 * added with this, in walk.c: without it a zero root is read as physical
	 * page zero through the direct map, which does not fault either.
	 *
	 * 🔴 IT USED TO BLOCK HERE, and that is what #566 measured: a processor
	 * is counted quiescent when it is idle, when it context-switches, or
	 * when its TICK fires, so a peer busy in the kernel keeps the destroyer
	 * spinning for up to a whole tick.  Two hundred terminations while
	 * another task enumerated PCI cost 31 035 741 cycles each; with the
	 * wait removed, 2 309.  No other system blocks the destroyer -- Linux
	 * queues with call_rcu(), FreeBSD with epoch_call(), and XNU frees the
	 * pmap from a deferred list -- and now neither does this one.
	 *
	 * The guarantee is unchanged: the callback runs only after a grace
	 * period that BEGAN AFTER this call has ended, which is what makes the
	 * struct safe to reuse.  What changed is who waits for it: nobody.
	 *
	 * ⚠️ And it is safe at BOOTSTRAP, where pmap_init() destroys the
	 * boundary probe: queueing cannot fail and cannot block, so a boot with
	 * one processor and no clock yet simply reclaims that pmap later, when
	 * there is an idle loop to reclaim it in.
	 */
	/*
	 * 🔴 AND THE SLOT IS MARKED IN FLIGHT BEFORE IT IS QUEUED.
	 *
	 * pmap_pool_alloc() calls a slot free when its ref_count is zero, and
	 * the exchange above left it exactly there.  Queue without this and the
	 * pool hands the slot to the next pmap_create() while the callback is
	 * still pending -- then the callback runs and writes zero over a live
	 * space's reference count.  That is not theory: the first version of
	 * this deferral booted as far as bootstrap and never started a single
	 * server.
	 *
	 * -1 is a value the allocator's test does not accept and nothing else
	 * reads, and pmap_free() sets it back to zero when the callback runs,
	 * which is the moment the slot really is free.
	 */
	pmap->ref_count = -1;

	urmach_call_rcu(&pmap->rcu_head, pmap_free_rcu);
}

void pmap_activate_boot(pmap_t pmap)
{
	if (pmap != PMAP_NULL)
		write_cr3(pmap->root_pa);
}

/*
 * The CR3 that loads `pmap' on this processor (#412).  Called with interrupts
 * off and after this processor has joined pmap->cpus_using; see pmap.h's
 * tlb_gen for why that order.
 *
 * Without PCID, and for the kernel's own space, PCID 0 and no keeping:
 * exactly the load this kernel always did.  Otherwise the space's slot:
 *
 *   found, and its generation is the space's -> keep (CR3_NOFLUSH): every
 *	change since this processor last flushed it has reached it;
 *   found, but behind -> load without keeping, which discards this PCID's
 *	entries, and the slot is current again;
 *   not found -> the next slot round the ring changes hands, and the load
 *	discards whatever the previous owner left under that PCID.
 *
 * A PCID therefore changes owner only here, on this processor, with its
 * entries discarded in the same instruction -- there is no path by which one
 * space's entries reach another, and none that needs every processor's
 * agreement.  ablations/412-gen-check.patch keeps a found slot's entries
 * whatever its generation says, and ablations/412-reuse-keeps.patch keeps the
 * previous owner's entries when a slot changes hands.
 */
static uint64_t pmap_cr3_for(struct percpu *pc, pmap_t pmap)
{
	uint64_t gen;
	unsigned s;

	if (pmap_pcid_mode == PMAP_PCID_OFF || pmap == pmap_kernel())
		return pmap->root_pa;

	gen = atomic_load64(&pmap->tlb_gen);
	for (s = 0; s < PCID_SLOTS; s++)
		if (pc->pcid_slot[s].ctx_id == pmap->ctx_id)
			break;

	if (s == PCID_SLOTS) {
		s = pc->pcid_victim;
		pc->pcid_victim = (s + 1) % PCID_SLOTS;
		pc->pcid_slot[s].ctx_id = pmap->ctx_id;
		pc->pcid_slot[s].gen = gen;
		return pmap->root_pa | (s + 1);
	}

	if (pc->pcid_slot[s].gen >= gen)
		return pmap->root_pa | (s + 1) | CR3_NOFLUSH;

	pc->pcid_slot[s].gen = gen;
	return pmap->root_pa | (s + 1);
}

void pmap_activate(pmap_t pmap)
{
	struct percpu	*pc;
	pmap_t		 old;
	unsigned	 bit;
	int		 was;

	if (pmap == PMAP_NULL)
		return;

	pc  = percpu();
	old = (pmap_t) pc->loaded_pmap;

	if (old == pmap) {
		/*
		 * Already here.  Not an optimisation but a correctness branch:
		 * going on, the last store below, with old == pmap, would take
		 * this processor out of the set of the very space it has
		 * loaded, and every shootdown of that space would pass it by
		 * (tlb_flush_range() reads cpus_using) -- a stale translation,
		 * a freed frame still reachable.  The reload itself would also
		 * cost something without PCID, every non-global translation
		 * this processor has; with PCID pmap_cr3_for() would load with
		 * NOFLUSH, the slot being in step, and discard nothing -- which
		 * is no reason to drop this test.
		 *
		 * ❌ AND IT DID WRITE IT.  #439 (ae93c506) added this test, this
		 * comment and the `return' AROUND the existing write instead of
		 * in place of it, so the branch that exists to skip the reload
		 * performed it -- the comment was the statement of intent and
		 * the code was its opposite, for four weeks, in eight lines.
		 *
		 * ⚠️ It was nearly reported as the cost of #554's block-and-wake
		 * round trip, and it is NOT: switch_context() calls
		 * PMAP_SWITCH_USER only when the threads' maps DIFFER, so
		 * two threads of one task never arrive here at all.  What
		 * reaches this branch is a thread borrowing a map that
		 * resolves to the pmap already loaded, which is rare.  The fix
		 * is worth making because a comment contradicting its code is a
		 * trap for the next reader; it is not worth a performance claim,
		 * and no measurement here is offered as one.
		 */
		return;
	}

	bit = pc->cpu_id & 63;

	/*
	 * ── The order, which is the whole correctness argument (#439) ──
	 *
	 * Joining the new set BEFORE the switch, and leaving the old one
	 * AFTER, so that at no instant is this processor able to reach a
	 * space whose set does not name it.
	 *
	 * Between the first store and the CR3 write this processor is in
	 * `pmap's set without having it loaded: a shootdown for pmap sends us
	 * an interrupt we did not need.  Without PCID we hold none of pmap's
	 * translations then, and the handler flushes the range in old for
	 * nothing.  With PCID we may hold them under pmap's slot from an
	 * earlier visit, and the handler leaves the request alone, CR3 not
	 * naming pmap: what keeps them from outliving that shootdown is not
	 * this order but pmap's generation, which pmap_cr3_for() reads before
	 * the load.
	 *
	 * Between the CR3 write and the last store it is still in `old's set,
	 * and without PCID holding none of ITS translations either — CR3
	 * discarded them — so again an interrupt for nothing.  With PCID it
	 * may still hold them under old's PCID: the interrupt is still
	 * harmless, because the handler acts only on the PCID CR3 names, and
	 * old's generation covers the rest at the next switch back.
	 *
	 * Both windows cost a wasted interrupt and neither can lose one, which
	 * is the only asymmetry that matters: the opposite order would open a
	 * window in which this processor holds translations nobody knows to
	 * shoot down.
	 */
	(void) atomic_test_and_set_bit(&pmap->cpus_using, bit);

	/*
	 * #412: from reading the space's generation to the CR3 write, with
	 * interrupts off.  A shootdown handler that ran in between would find
	 * CR3 still naming the old space, or the slot already claiming a
	 * generation the load has not yet made true.
	 */
	was = interrupts_enabled();
	interrupts_disable();
	pc->loaded_pmap = pmap;
	write_cr3(pmap_cr3_for(pc, pmap));
	if (was)
		interrupts_enable();

	if (old != PMAP_NULL)
		(void) atomic_test_and_clear_bit(&old->cpus_using, bit);
}

/*
 * One mapping fewer in this space.
 *
 * Its own function because two callers do it now -- pmap_forget() and the
 * removal loop in pmap_page_protect(), which cannot use pmap_forget() because
 * it holds the page's pv lock -- and the panic below has to say the same thing
 * from both.
 */
static void pmap_resident_drop(pmap_t pmap, uint64_t va)
{
	/*
	 * 🔥 ONE COUNTER, EIGHT PROCESSORS, AND `count--' IS THREE
	 * INSTRUCTIONS (#455).
	 *
	 * The same lost update as pmap_protect_page's and next_table's, on a
	 * word the machine-independent tree reads: two processors unmapping at
	 * once each read the same value, each write it back decremented, and
	 * one decrement is gone.  The count then drifts ABOVE the truth and
	 * vm_debug.c sizes an array from it -- and the mirror case, two enters,
	 * drifts it below, which is what the bench found as an underflow after
	 * a few thousand map/unmap pairs at -smp 8.
	 *
	 * ⚠️ The check has to be the SAME operation, not one before it.
	 * Reading zero and then decrementing is a decision taken about a value
	 * that another processor may already have changed; the exchange answers
	 * what was actually there at the instant it subtracted, so the panic
	 * below reports a fact.
	 *
	 * panic() and not assert(), because Assert() lives in kern/debug.c and
	 * the machine-independent tree is not in this kernel yet -- and because
	 * an underflow here means the count has drifted from the tables, which
	 * is not a condition to carry on from.
	 */
	if (atomic_add32((volatile uint32_t *) &pmap->resident_count,
			 (uint32_t) -1) == 0)
		panic("pmap: resident_count underflow at va 0x%lx",
		      (unsigned long) va);
}

/*
 * Drop the mapping at va and forget it in the physical index too.  Returns
 * the size removed, or zero if there was nothing there.
 *
 * The index is only told about pages it tracks: a large mapping is the
 * kernel's own — the direct map, the image — and belongs to no VM object, so
 * nothing will ever ask which pmaps hold it.
 *
 * 🔴 ONE WALK, AND THE FRAME COMES FROM THE ENTRY THAT WENT (#604).  This
 * used to resolve the address first and remove it second: two walks, the
 * first outside any read section -- in the lower half, where pmap_collect()
 * frees tables -- and the frame it handed pv_remove() taken from a different
 * instant than the entry the second one cleared.  The unmap now answers with
 * the entry it removed, inside its own section.
 */

static uint64_t pmap_forget(pmap_t pmap, uint64_t va)
{
	pt_entry_t removed = 0;
	uint64_t pa;
	uint64_t size;

	size = pmap_unmap_page(pmap, va, &removed);
	pa = pte_to_pa(removed);

	if (size == PAGE_SIZE_4K)
		pv_remove(pa, pmap, va);

	if (size != 0)
		pmap_resident_drop(pmap, va);

	return size;
}

int pmap_may_map(pmap_t pmap, uint64_t va)
{
	return !(va_is_user(va) && pmap == pmap_kernel());
}

/*
 * The size of the leaf that maps va, or zero when none does (#807): the walk
 * pmap_extract() makes, in the same read section.
 */
static uint64_t pmap_leaf_size(pmap_t pmap, uint64_t va)
{
	boolean_t   held = pmap_read_enter_for(va);
	uint64_t    size = 0;
	pt_entry_t *entry = pmap_walk(pmap->root_pa, va, &size);

	pmap_read_leave(held);
	return entry != PT_ENTRY_NULL ? size : 0;
}

int pmap_enter(pmap_t pmap, uint64_t va, uint64_t pa, vm_prot_t prot,
	       int wired)
{
	uint64_t flags;
	int rc;

	/*
	 * 🔴 NOT OVER A LARGE PAGE (#807).
	 *
	 * Every caller maps 4 KiB, and a larger leaf is the kernel's own -- the
	 * direct map, the image -- over memory no VM object holds.  Taking it
	 * away for one page unmaps all the rest, and pmap_forget() below would,
	 * since it removes whatever leaf covers the address, of any size: a
	 * fault from ring 3 on the direct map's base took a whole leaf of it,
	 * 1 GiB or 2 MiB as direct_map_init() chose, that way.
	 * So a large leaf is refused before anything is removed, with the
	 * answer pmap_map_page() gives for it -- in both branches, because one
	 * that only removes removes all the same.
	 */
	if (pmap_leaf_size(pmap, va) > PAGE_SIZE_4K)
		return PMAP_MAP_BLOCKED;

	if (prot == VM_PROT_NONE) {
		pmap_forget(pmap, va);
		return PMAP_MAP_OK;
	}

	/*
	 * Whatever was here before is no longer mapped at this address, so the
	 * index must lose that entry before it gains the new one — otherwise
	 * replacing a mapping would leave the old page believing it still had
	 * one, and a later page_protect would walk to an address that no
	 * longer names it.
	 */
	pmap_forget(pmap, va);

	flags = pmap_flags_for_prot(prot);
	if (wired)
		flags |= INTEL_PTE_WIRED;

	/*
	 * Whether ring 3 may reach it follows from the address, not from an
	 * argument.  §11.1 gives the lower half to the address space and the
	 * upper half to the kernel, so the question is already answered by
	 * where the caller asked for the mapping — and a caller that had to
	 * say so as well could say something different, which is a way for a
	 * kernel page to become reachable that no reviewer would spot.
	 *
	 * The 32-bit pmap asks a different question — whether this is the
	 * kernel's map — because its layout has no halves to ask about: the
	 * kernel sits at the top of every address space and the two are told
	 * apart by which map they arrived through.  On this architecture the
	 * address is the stronger answer of the two: it cannot mark a
	 * kernel-half page reachable even if the mapping arrives through a
	 * user's map, which the older test would happily do.
	 *
	 * Both are checked, because they are not the same question and each
	 * catches what the other lets past.  The address decides whether the
	 * bit is set; the map decides whether the mapping is legitimate at
	 * all.  The kernel's own map has no user half — anything appearing
	 * there is a mistake, and one that would otherwise arrive as a page
	 * ring 3 can read.
	 */
	if (!pmap_may_map(pmap, va))
		panic("pmap: the kernel map has no user half to map into");

	if (va_is_user(va))
		flags |= INTEL_PTE_USER;

	rc = pmap_map_page(pmap, va, pa, flags, &pmap->collect_lock);
	if (rc == PMAP_MAP_OK) {
		pv_enter(pa, pmap, va);
		/*
		 * The count the machine-independent tree reads through
		 * pmap_resident_count() (#453).  Kept here, where a mapping is
		 * actually created, rather than by the caller -- a counter
		 * maintained anywhere else drifts the first time somebody adds
		 * a second path in.
		 *
		 * Only on a fresh mapping: pmap_map_page() answers PMAP_MAP_OK
		 * for one that replaces nothing, so re-mapping a page that is
		 * already there does not count twice.
		 *
		 * Atomic for the reason written over the decrement in
		 * pmap_forget(): it is one word and every processor mapping
		 * into this space writes it.
		 */
		atomic_add32((volatile uint32_t *) &pmap->resident_count, 1);
	}

	return rc;
}

/*
 * 🔴 THE VM'S PMAP_ENTER, WHICH HEARS A REFUSAL (#807).
 *
 * vm/pmap.h's PMAP_ENTER calls pmap_enter() and drops the answer.  A large
 * page refused means the VM asked to put one of its pages over the kernel's
 * own mapping, which resolves no fault: taken as mapped, the fault would come
 * back and ask again for ever, with nothing to say why.  So it is said here,
 * and the machine stops.  PMAP_MAP_NO_FRAME is still dropped: that is #838.
 */
void pmap_enter_vm(pmap_t pmap, uint64_t va, uint64_t pa, vm_prot_t prot,
		   int wired)
{
	if (pmap_enter(pmap, va, pa, prot, wired) == PMAP_MAP_BLOCKED)
		panic("PMAP_ENTER: 0x%lx lies under a large page of the kernel's",
		      (unsigned long) va);
}

int pmap_change_wiring(pmap_t pmap, uint64_t va, int wired)
{
	boolean_t held = pmap_read_enter();
	pt_entry_t *entry = pmap_walk(pmap->root_pa, va, 0);

	if (entry == PT_ENTRY_NULL) {
		pmap_read_leave(held);
		return 0;
	}

	/*
	 * No invalidation: the hardware never looks at this bit, so nothing it
	 * has cached can be out of date because of it.
	 *
	 * ⚠️ But it looks at the OTHERS in this word.  `*entry |= WIRED' is a
	 * read-modify-write on a word the processor sets ACCESSED and DIRTY in
	 * without asking, so the plain form discards whatever it recorded in
	 * between -- and losing a dirty bit is losing the fact that a page must
	 * be written back (#455).
	 */
	pmap_pte_update(entry, wired ? INTEL_PTE_WIRED : 0,
			wired ? 0 : INTEL_PTE_WIRED);

	pmap_read_leave(held);
	return 1;
}

int pmap_is_wired(pmap_t pmap, uint64_t va)
{
	boolean_t held = pmap_read_enter();
	pt_entry_t *entry = pmap_walk(pmap->root_pa, va, 0);
	int	    answer = entry != PT_ENTRY_NULL
			     && (*entry & INTEL_PTE_WIRED) != 0;

	pmap_read_leave(held);
	return answer;
}

uint64_t pmap_extract(pmap_t pmap, uint64_t va)
{
	boolean_t held = pmap_read_enter_for(va);
	uint64_t  pa = 0;
	int	  mapped = pmap_resolve(pmap->root_pa, va, &pa, 0);

	pmap_read_leave(held);
	return mapped ? pa : 0;
}

/*
 * Step a range one entry at a time, to the end of what the operation found at
 * the address: the mapping's end, so a large page is one stride instead of its
 * every 4 KiB -- or, where nothing is mapped, the end of the empty entry the
 * walk stopped at.
 *
 * 🔴 NOT 4 KiB WHERE NOTHING IS MAPPED (#847).  The step used to be 4 KiB
 * there, "the step that cannot overshoot a mapping that starts partway
 * through", and an empty PML4 entry -- 512 GiB with nothing under it -- was
 * 134,217,728 walks from the root, each in a read section of its own.
 * vm_map_delete() removes across every entry it deletes, touched or not:
 * #843's test gave back 128 TiB it had never touched, and one processor spent
 * four to five minutes of KVM in this loop, more than a run's 1200 s of TCG.
 * An entry that is not valid maps nothing anywhere in its reach, so the end of
 * that reach, aligned, cannot overshoot a mapping either: the next one is
 * walked again from the root.
 *
 * ⚠️ The END of the entry, not the address plus its size: at an address
 * partway into a large page, the address plus 2 MiB went past the start of the
 * next entry, and whatever was mapped there was never asked about.
 *
 * The hole is read again after the operation found nothing, in a section of
 * its own.  A page entered between the two reads would be an enter racing a
 * removal of the same range -- the 4 KiB step had that window too -- and
 * should it happen, va is found mapped and the stride is the old 4 KiB.
 *
 * 🔴 An end below the start is refused, not walked as nothing (#612).  Four
 * boot self-tests passed PAGE_SIZE_4K where the end belongs; each removed
 * nothing and said nothing, and one of them left a page in the VM's range.
 * An empty range is s == e, so no caller means anything by an end below the
 * start: it can only be a size passed for an end.
 */
static void pmap_range_check(const char *who, uint64_t s, uint64_t e)
{
	if (e < s)
		panic("%s: the end 0x%lx is below the start 0x%lx -- a size "
		      "where the end belongs? (#612)", who, (unsigned long) e,
		      (unsigned long) s);
}

/*
 * Where the stride from s ends: past what the operation found there, size
 * bytes of mapping, or past the hole it found when size is zero.  Zero when
 * the end is past the top of the address space, which the callers stop at.
 */
static uint64_t pmap_stride_end(pmap_t pmap, uint64_t s, uint64_t size)
{
	if (size == 0) {
		boolean_t held = pmap_read_enter_for(s);

		size = pmap_hole(pmap->root_pa, s);
		pmap_read_leave(held);
		if (size == 0)
			size = PAGE_SIZE_4K;
	}
	return (s | (size - 1)) + 1;
}

void pmap_remove(pmap_t pmap, uint64_t s, uint64_t e)
{
	pmap_range_check("pmap_remove", s, e);
	while (s < e) {
		uint64_t next = pmap_stride_end(pmap, s, pmap_forget(pmap, s));

		if (next <= s)
			break;
		s = next;
	}
}

void pmap_protect(pmap_t pmap, uint64_t s, uint64_t e, vm_prot_t prot)
{
	uint64_t flags = pmap_flags_for_prot(prot);

	pmap_range_check("pmap_protect", s, e);
	while (s < e) {
		uint64_t sz, next;

		if (prot == VM_PROT_NONE)
			sz = pmap_forget(pmap, s);
		else
			sz = pmap_protect_page(pmap, s, flags);

		next = pmap_stride_end(pmap, s, sz);
		if (next <= s)
			break;
		s = next;
	}
}

/*
 * Next free address in the device region.  A bump, because nothing is ever
 * returned: see the header.
 */
static uint64_t device_next = DEVICE_MAP_BASE;

/*
 * ── Memory types, and the one entry this target repurposes (#568) ──────
 *
 * IA32_PAT holds eight entries; a page selects one with PAT, PCD and PWT.
 * The architectural defaults are WB, WT, UC-, UC and then the same four
 * again, so the four reachable without bit 7 are WB, WT, UC- and UC -- no
 * write-combining among them, which is why a framebuffer mapped by
 * pmap_map_device() below is uncacheable and costs 128 separate bus
 * transactions a glyph.
 *
 * Entry 1 is taken for write-combining.  See pmap.h for why entry 1 and not
 * the entry i386 took.
 */
#define IA32_PAT_MSR		0x277
#define PAT_ENTRY_WC		0x01ULL		/* the encoding for WC */
#define PAT_WC_SLOT		1		/* selected by PWT alone */

static void pmap_pat_install(uint64_t pat)
{
	uint64_t cr0, cr3, cr4;

	/*
	 * The sequence the SDM gives for changing a memory-type register, and
	 * every step of it is load-bearing.  Caches must not be left holding
	 * lines under the old type while the new one is installed, and the TLB
	 * must not be left holding translations that carry it.
	 *
	 * ⚠️ Interrupts off for the whole of it: this processor is running
	 * with its caches disabled in the middle, and an interrupt handler
	 * that ran there would run at a speed nothing else in the system
	 * expects.
	 */
	__asm__ volatile("cli" : : : "memory");

	cr0 = read_cr0();
	write_cr0((cr0 & ~CR0_NW) | CR0_CD);	/* no-fill cache mode */
	wbinvd();

	/*
	 * ⚠️ The flush the SDM names depends on CR4.PGE (#437).  With global
	 * pages on, a CR3 reload leaves every global entry where it is, carrying
	 * the old memory type: PGE is cleared instead, which discards them all,
	 * and stays clear until the table is in, so that no new global entry is
	 * made in between.  With it off, the reload is the whole flush.
	 */
	cr3 = read_cr3();
	cr4 = read_cr4();
	if (cr4 & CR4_PGE)
		write_cr4(cr4 & ~CR4_PGE);
	else
		write_cr3(cr3);			/* flush the TLB */

	wrmsr(IA32_PAT_MSR, pat);

	wbinvd();
	write_cr3(cr3);				/* PGE clear here: everything */
	write_cr0(cr0);
	if (cr4 & CR4_PGE)
		write_cr4(cr4);

	__asm__ volatile("sti" : : : "memory");
}

void pmap_enable_wc(void)
{
	uint32_t a, b, c, d;
	uint64_t pat;

	cpuid(1, &a, &b, &c, &d);
	if ((d & (1u << 16)) == 0)		/* CPUID.01H:EDX.PAT */
		return;

	pat = rdmsr(IA32_PAT_MSR);
	if (((pat >> (8 * PAT_WC_SLOT)) & 0xFF) == PAT_ENTRY_WC)
		return;				/* already ours */

	pat &= ~(0xFFULL << (8 * PAT_WC_SLOT));
	pat |= PAT_ENTRY_WC << (8 * PAT_WC_SLOT);
	pmap_pat_install(pat);
}

static uint64_t pmap_map_device_flags(uint64_t pa, uint64_t size,
				      uint64_t cache_flags)
{
	uint64_t offset = pa & (PAGE_SIZE_4K - 1);
	uint64_t first = pa - offset;
	uint64_t last = (pa + size + PAGE_SIZE_4K - 1) & ~(PAGE_SIZE_4K - 1);
	uint64_t va = device_next;
	uint64_t flags = INTEL_PTE_WRITE | INTEL_PTE_NX | cache_flags;

	if (size == 0)
		return 0;

	if (va + (last - first) - DEVICE_MAP_BASE > DEVICE_MAP_MAX_SIZE)
		panic("pmap: the device region is full");

	/*
	 * PCD and PWT together are uncacheable in the absence of a page
	 * attribute table.  When PAT is set up these two bits become an index
	 * into it instead, and this is the line that has to change with it —
	 * quietly keeping the old encoding would leave device memory cached
	 * while looking untouched.
	 */
	for (uint64_t p = first; p < last; p += PAGE_SIZE_4K) {
		if (pmap_map_page(&kernel_pmap_store, device_next, p,
				  flags, &kernel_pmap_store.collect_lock)
		    != PMAP_MAP_OK)
			panic("pmap: could not map device registers");
		device_next += PAGE_SIZE_4K;
	}

	return va + offset;
}

uint64_t pmap_map_device(uint64_t pa, uint64_t size)
{
	return pmap_map_device_flags(pa, size,
				     INTEL_PTE_NCACHE | INTEL_PTE_WTHRU);
}

uint64_t pmap_map_device_wc(uint64_t pa, uint64_t size)
{
	/*
	 * PWT alone, which selects PAT entry 1 -- write-combining once
	 * pmap_enable_wc() has run, write-through until then.  Never PCD:
	 * with it the entry selected is 3, which is uncacheable and is the
	 * thing being escaped.
	 */
	return pmap_map_device_flags(pa, size, INTEL_PTE_WTHRU);
}

/*
 * #558: how many mappings of one page the flush batch can name.  Beyond it the
 * fallback is a broadcast flush, so this trades a rare pessimistic flush
 * against stack space on every pmap_page_protect().
 */
#define	PV_FLUSH_BATCH	32

/* ------------------------------------------------------------------ */
/*  Operations that start from a physical page                          */
/* ------------------------------------------------------------------ */

void pmap_page_protect(uint64_t pa, vm_prot_t prot)
{
	uint64_t flags;
	pv_entry_t pv;

	if (prot == VM_PROT_NONE) {
		struct { pmap_t pmap; uint64_t va; uint64_t size; }
			   batch[PV_FLUSH_BATCH];
		unsigned   n = 0;
		unsigned   i;
		boolean_t  overflow = FALSE;
		boolean_t  held;
		pv_entry_t dead = PV_ENTRY_NULL;

		/*
		 * 🔴 THE WALK IS UNDER THE LOCK NOW, AND THAT IS THE #558 FIX.
		 *
		 * It used to take a snapshot instead: lock, copy `pv->pmap' and
		 * `pv->va' out of the head, unlock, and only then use them.
		 * That stopped the pair being TORN -- pv_remove() removing the
		 * head copies the successor's three fields up in three separate
		 * stores, so an unlocked reader could take the pmap of one
		 * entry and the va of another and unmap somebody else's page
		 * without faulting -- but it did nothing about the lifetime.
		 * Between the unlock and the call, pmap_destroy() on another
		 * processor can hand `hpmap' back to its zone, and the next
		 * read of `->root_pa' is whatever now lives at that offset: the
		 * general protection fault this issue is named for, or silent
		 * corruption when the value stays canonical.
		 *
		 * 🔑 TWO DIFFERENT THINGS ARE HELD HERE, FOR TWO DIFFERENT
		 * QUESTIONS, and conflating them is how this took three
		 * attempts.  The page lock holds the LIST still: the pair
		 * cannot tear and an entry cannot be recycled under the walk.
		 * The read section holds the STRUCT alive: it spans the load of
		 * `pv->pmap' and every use of it, and pmap_destroy() waits for
		 * every such section before the struct goes back to its zone.
		 * A lock cannot do the second job -- a pmap is not reached
		 * through this page -- and a grace period cannot do the first.
		 *
		 * What made that impossible before was the call to
		 * pmap_forget(): it takes the same lock through pv_remove() and
		 * this lock is not recursive.  So the body does the three
		 * things pmap_forget() does, in the forms that may be used
		 * under the lock -- an unmap that does not shoot down, a
		 * removal that does not acquire, and the resident count -- and
		 * the shootdowns and the frees happen after the unlock, which
		 * is the shape the protect loop below already had.
		 */
		held = pmap_read_enter();
		pv_lock_page(pa);
		while (1) {
			pmap_t		hpmap;
			uint64_t	hva;
			uint64_t	size;
			pv_entry_t	e;

			/*
			 * The head afresh every time: each removal rewrites the
			 * list, the head especially, whose successor is copied
			 * up into it.
			 */
			pv = pv_head(pa);
			if (pv == PV_ENTRY_NULL || pv->pmap == PMAP_NULL)
				break;
			hpmap = pv->pmap;
			hva = pv->va;

			/*
			 * 🔴 #546: THE SAME INVARIANT i386 HAS ASSERTED
			 * ALL ALONG, AND THIS TARGET DID NOT.
			 *
			 * Removing a wired mapping breaks the promise the
			 * wiring made: the holder may touch that address where
			 * a fault is not allowed to happen.  intel/pmap.c
			 * panics here ("pmap_remove_all removing a wired
			 * page"); this loop just unmapped it, so the same
			 * defect showed as a crash on one target and as
			 * nothing at all on the other -- and nothing at all is
			 * worse, because it surfaces later as a fault on
			 * memory somebody was promised.
			 *
			 * 🔑 It is the VM's job not to get here.  The route
			 * that did was the copy-on-write fault severing a
			 * wired source page (fixed in vm_fault.c); this is the
			 * witness that says so, and without it the next route
			 * would be silent again.
			 */
			if (pmap_is_wired(hpmap, hva))
				panic("pmap_page_protect: removing a wired "
				      "page, va 0x%lx pa 0x%lx",
				      (unsigned long) hva,
				      (unsigned long) pa);

			size = pmap_unmap_page_noflush(hpmap, hva, 0);

			/*
			 * ⚠️ THE ENTRY GOES WHATEVER THE UNMAP ANSWERED, and
			 * that is not sloppiness about a zero -- it is what
			 * makes this loop terminate.  The head is re-read every
			 * turn, so an entry left in place would be read again
			 * for ever.
			 *
			 * 🔑 And a zero here is a legitimate interleaving, not
			 * a corrupt index: pmap_remove() on another processor
			 * clears the entry through its own tables and only
			 * later takes this lock in pv_remove().  Its pv entry
			 * is still on the list while its PTE is already gone.
			 * Removing it here is what that processor was about to
			 * do, and it finds nothing left to remove.
			 */
			e = pv_remove_locked(pa, hpmap, hva);
			if (e != PV_ENTRY_NULL) {
				e->next = dead;
				dead = e;
			}

			/*
			 * 🔴 BUT GONE FROM THE TABLES IS NOT GONE FROM EVERY
			 * TLB (#811).  The remover that won clears the entry,
			 * leaves its read section -- where it can be preempted
			 * -- and only then flushes (pmap_unmap_page()), before
			 * it reaches pv_remove().  Nothing orders that flush
			 * before this return, so another processor may still
			 * translate the address when this function says the
			 * page is mapped nowhere, and the page is freed and
			 * reused under it.  So the address is flushed here as
			 * well, with the rest of the batch: what this returns
			 * is ordered after a flush of every translation the pv
			 * list named, whoever removed it.  The winner's own
			 * flush comes too, and is merely a second one.  A pv
			 * entry is only ever a 4 KiB leaf.
			 */
			if (size == 0) {
				if (n < PV_FLUSH_BATCH) {
					batch[n].pmap = hpmap;
					batch[n].va = hva;
					batch[n].size = PAGE_SIZE_4K;
					n++;
				} else
					overflow = TRUE;
				continue;
			}

			pmap_resident_drop(hpmap, hva);

			if (n < PV_FLUSH_BATCH) {
				batch[n].pmap = hpmap;
				batch[n].va = hva;
				batch[n].size = size;
				n++;
			} else
				overflow = TRUE;
		}
		pv_unlock_page(pa);

		/*
		 * Both of these need the page lock DOWN: pv_free_chain() takes
		 * the free list's, which is never held with it, and a shootdown
		 * cross-calls processors that may be waiting for it.
		 *
		 * ⚠️ AND BOTH ARE STILL INSIDE THE READ SECTION, because the
		 * batch holds `pmap' pointers and tlb_flush_range() reads
		 * `->cpus_using' through them.  Ending the section at the
		 * unlock would put the last dereference of a pmap this path
		 * does not own AFTER the thing that keeps it alive -- the same
		 * defect one step further down the function.
		 */
		pv_free_chain(dead);

		if (overflow)
			tlb_flush_all(PMAP_NULL);
		else
			for (i = 0; i < n; i++)
				tlb_flush_range(batch[i].pmap, batch[i].va,
						batch[i].size);

		pmap_read_leave(held);
		return;
	}

	flags = pmap_flags_for_prot(prot);

	/*
	 * 🔴 HELD ACROSS THE WHOLE WALK (#558), and this is the loop the
	 * crash faulted in.
	 *
	 * Without it, pmap_destroy() on another processor rewrites this list
	 * underneath -- it reaches pv_remove() through its own page tables and
	 * holds no object lock, so the object lock this path came in with
	 * excludes nothing.  What comes back from `pv->pmap' is then a pmap
	 * that has been handed back to its zone, and `->root_pa' is whatever
	 * now lives at that offset: a general protection fault when the value
	 * leaves the canonical range, silent corruption when it does not.
	 *
	 * ⚠️ pmap_protect_page() is allocation-free -- it walks and does a
	 * read-modify-write, while the path that CAN block, pmap_split_page(),
	 * is a different function.  Verified before holding a spin lock across
	 * it, because that is what makes this safe rather than lucky.
	 */
	/*
	 * 🔴 THE ENTRIES CHANGE UNDER THE LOCK; THE SHOOTDOWN HAPPENS AFTER IT
	 * (#558).  Two earlier shapes are ruled out by measurement, not taste:
	 *
	 *  1. A simple_lock round the whole walk panicked on the first boot --
	 *     "ipi: a cross-call with interrupts off would deadlock" -- because
	 *     it masks interrupts (#528) and the shootdown waits for every
	 *     processor to answer.
	 *  2. A lock that does not mask needs every acquirer to have interrupts
	 *     on, and they do not: wiring a kernel stack reaches pv_enter
	 *     already masked, so a waiter could not answer either.  Probed, not
	 *     assumed -- see pv.c.
	 *
	 * What is left is to separate the two, which is Linux's mmu_gather
	 * shape and already this kernel's habit elsewhere (#313).  The
	 * dereference of `pv->pmap' -- the use-after-free this issue is named
	 * for -- stays INSIDE the section.  Only the flush leaves it.
	 *
	 * ⚠️ AND THE BATCH OVERFLOWS SAFELY.  A page with more mappings than
	 * the batch holds cannot be flushed pair by pair afterwards, because
	 * naming the rest would mean walking the list again without the lock.
	 * So the fallback is the pessimistic one that needs no names: a
	 * broadcast flush of everything, on every processor.  It is correct
	 * whatever the list did, and a page mapped more than PV_FLUSH_BATCH
	 * ways is rare enough that its cost is not the interesting number.
	 */
	{
		struct { pmap_t pmap; uint64_t va; uint64_t size; }
			batch[PV_FLUSH_BATCH];
		unsigned  n = 0;
		boolean_t overflow = FALSE;
		boolean_t held;
		unsigned  i;

		/*
		 * 🔴 THE READ SECTION SPANS THE LOAD OF `pv->pmap' AS WELL AS
		 * ITS USE (#558), which is the half a per-call section inside
		 * pmap_protect_page_noflush() could not give: the argument is
		 * evaluated at the call site, BEFORE that function enters
		 * anything.  pmap_destroy() waits for these sections before the
		 * struct goes back to its zone, so between the two the pmap
		 * cannot be reissued under this walk.
		 */
		held = pmap_read_enter();
		pv_lock_page(pa);
		for (pv = pv_head(pa);
		     pv != PV_ENTRY_NULL && pv->pmap != PMAP_NULL;
		     pv = pv->next) {
			uint64_t size = pmap_protect_page_noflush(pv->pmap,
								  pv->va, flags);

			/*
			 * #811, as in the removal loop above: a zero is an entry
			 * another remover has cleared and may not have flushed
			 * yet, and a translation that survives in a TLB still
			 * grants what this call takes away -- a write after the
			 * page was made read-only for a copy or a clean.
			 * Flushed here as well, with the rest.
			 */
			if (size == 0)
				size = PAGE_SIZE_4K;
			if (n < PV_FLUSH_BATCH) {
				batch[n].pmap = pv->pmap;
				batch[n].va = pv->va;
				batch[n].size = size;
				n++;
			} else
				overflow = TRUE;
		}
		pv_unlock_page(pa);

		if (overflow)
			tlb_flush_all(PMAP_NULL);
		else
			for (i = 0; i < n; i++)
				tlb_flush_range(batch[i].pmap, batch[i].va,
						batch[i].size);

		/* After the flushes: the batch dereferences those pmaps. */
		pmap_read_leave(held);
	}
}

/*
 * True if any mapping of the page carries the bits, or any mapping that has
 * gone did (#606).  The hardware sets them in whichever entry it walked, so a
 * page read through one mapping is referenced even though the others say
 * nothing -- and a page written through a mapping since removed is modified
 * even though no mapping is left to say so.
 */
static int pv_test_bits(uint64_t pa, uint64_t bits)
{
	pv_entry_t pv;
	boolean_t  held;

	/*
	 * The two halves the other walks take, for the same two reasons
	 * (#558): the page lock holds the LIST still, and the read section
	 * holds the STRUCT alive across the load of `pv->pmap' and its use.
	 * One section round the walk rather than one per entry, so that the
	 * rule is the same sentence in all four places.
	 */
	held = pmap_read_enter();
	pv_lock_page(pa);
	for (pv = pv_head(pa); pv != PV_ENTRY_NULL && pv->pmap != PMAP_NULL;
	     pv = pv->next) {
		pt_entry_t *e = pmap_walk(pv->pmap->root_pa, pv->va, 0);

		if (e != PT_ENTRY_NULL && (*e & bits) != 0) {
			pv_unlock_page(pa);
			pmap_read_leave(held);
			return 1;
		}
	}
	pv_unlock_page(pa);
	pmap_read_leave(held);

	/*
	 * 🔴 THE RECORD SECOND, AFTER THE LIVE ENTRIES, AND THE ORDER IS THE
	 * POINT (#606).  A removal keeps an entry's bits in the record BEFORE it
	 * clears the entry (pmap_unmap_page_noflush()), and never under this
	 * page's lock -- pmap_forget() takes it only afterwards.  Reading the
	 * entries first and the record second means a bit the walk did not
	 * find, because its entry had already been cleared, was in the record
	 * by then.  The other order could read the record before the keep and
	 * the entry after the clear, and miss it in both.
	 */
	return pv_kept_bits(pa, bits);
}

static void pv_change_bits(uint64_t pa, uint64_t bits, int set)
{
	pv_entry_t pv;
	struct { pmap_t pmap; uint64_t va; } fbatch[PV_FLUSH_BATCH];
	unsigned   nflush = 0;
	boolean_t  foverflow = FALSE;
	boolean_t  held;

	/*
	 * Same shape as the protect loop above (#558): the entries change under
	 * the page lock, the shootdowns happen after it is dropped, and the read
	 * section spans both -- the load of `pv->pmap' here and the dereference
	 * tlb_flush_page() makes of it below, which is outside the page lock but
	 * must not be outside this.
	 */
	held = pmap_read_enter();
	pv_lock_page(pa);
	for (pv = pv_head(pa); pv != PV_ENTRY_NULL && pv->pmap != PMAP_NULL;
	     pv = pv->next) {
		pt_entry_t *e = pmap_walk(pv->pmap->root_pa, pv->va, 0);

		if (e == PT_ENTRY_NULL)
			continue;

		/*
		 * 🔥 THE SHARPEST OF THE READ-MODIFY-WRITES (#455).
		 *
		 * This is pmap_clear_modify's and pmap_clear_reference's path:
		 * it CLEARS the very bits the hardware SETS, on the word the
		 * hardware sets them in.  `*e &= ~bits' reads, clears, writes --
		 * and a processor that dirtied the page in between has its bit
		 * discarded.  The page then goes to the pageout daemon looking
		 * clean and its contents are dropped.
		 */
		pmap_pte_update(e, set ? bits : 0, set ? 0 : bits);

		/*
		 * Dropping the TLB entry is not housekeeping here, it is the
		 * point: the hardware only writes these bits during a page
		 * walk, and a cached translation means no walk.  Clearing
		 * accessed without a flush would leave it clear however often
		 * the page is touched, and the pager would read that as a page
		 * nobody wants.
		 *
		 * On every processor, for the same reason: it is the processor
		 * holding the cached translation that will fail to record the
		 * next touch, and that is exactly the one this did not run on.
		 */
		/*
		 * Batched, not flushed here: see the protect loop.  An
		 * overflow falls back to a broadcast of everything, which
		 * needs no names for what it did not record.
		 */
		if (nflush < PV_FLUSH_BATCH) {
			fbatch[nflush].pmap = pv->pmap;
			fbatch[nflush].va = pv->va;
			nflush++;
		} else
			foverflow = TRUE;
	}

	/*
	 * And the record of what removed mappings saw (#606), after the live
	 * entries: a clear takes away a bit a concurrent removal kept from an
	 * entry this walk had not reached yet, which is what a clear is asked
	 * to do.  A set lands in the record too, so pmap_set_modify() on a page
	 * with no mapping left is not a set of nothing.
	 */
	if (set)
		pv_keep_bits(pa, bits);
	else
		pv_forget_bits(pa, bits);
	pv_unlock_page(pa);

	if (foverflow)
		tlb_flush_all(PMAP_NULL);
	else
		for (unsigned i = 0; i < nflush; i++)
			tlb_flush_page(fbatch[i].pmap, fbatch[i].va);

	pmap_read_leave(held);
}

int pmap_is_referenced(uint64_t pa)
{
	return pv_test_bits(pa, INTEL_PTE_REF);
}

void pmap_clear_reference(uint64_t pa)
{
	pv_change_bits(pa, INTEL_PTE_REF, 0);
}

int pmap_is_modified(uint64_t pa)
{
	return pv_test_bits(pa, INTEL_PTE_MOD);
}

void pmap_clear_modify(uint64_t pa)
{
	pv_change_bits(pa, INTEL_PTE_MOD, 0);
}

void pmap_set_modify(uint64_t pa)
{
	pv_change_bits(pa, INTEL_PTE_MOD, 1);
}

/*
 * Section bounds from the linker (boot.ld), page-aligned so each belongs to
 * exactly one protection.
 */
extern char __ktext_start[], __ktext_end[];
extern char __krodata_start[], __krodata_end[];
extern char __kdata_start[], __kernel_end[];

/*
 * What the boot processor turned on, for every other processor to apply on its
 * own way up: pmap_control_regs_here() (#639, #437).
 */
static int pmap_wp_on;
static uint64_t pmap_cr4_on;

void pmap_protect_kernel(void)
{
	pmap_t k = pmap_kernel();
	uint64_t t0 = (uint64_t)(uintptr_t)__ktext_start;
	uint64_t end = (uint64_t)(uintptr_t)__kernel_end;
	uint64_t va;

	/*
	 * The image rode in on one large writable-and-executable page (a few,
	 * if it ever outgrows 2 MiB).  Break every large page across it to
	 * 4 KiB first, so section boundaries that fall mid-large-page can each
	 * get their own permission.  Splitting an already-small page is a
	 * no-op, so this is safe whatever the page size turns out to be.
	 */
	for (va = t0 & ~(PAGE_SIZE_2M - 1); va < end; va += PAGE_SIZE_2M)
		pmap_split_page(k, va);

	pmap_protect(k, t0, (uint64_t)(uintptr_t)__ktext_end,
		     VM_PROT_READ | VM_PROT_EXECUTE);
	pmap_protect(k, (uint64_t)(uintptr_t)__krodata_start,
		     (uint64_t)(uintptr_t)__krodata_end, VM_PROT_READ);
	pmap_protect(k, (uint64_t)(uintptr_t)__kdata_start, end,
		     VM_PROT_READ | VM_PROT_WRITE);

	/*
	 * Until now the kernel could write a page marked read-only: CR0.WP
	 * makes the read-only bit bind at ring 0 too, which is what turns the
	 * .text and .rodata protections from advisory into real.
	 */
	write_cr0(read_cr0() | CR0_WP);
	pmap_wp_on = 1;
}

/*
 * Whether the bit was actually set, which is not the same as whether the
 * processor has it: a part without SMAP leaves this clear and the access
 * brackets below become nothing, because their instructions would be
 * invalid opcodes.
 */
/*
 * 🔑 NOT static any more, and the brackets are inline in <pmap/pmap.h> (#554).
 *
 * They were two out-of-line calls in this file, reached from x86_64/lib/copy.c
 * -- a different translation unit, so a real call and return around each of
 * two instructions, on every copy the kernel makes across the user boundary.
 * The phase profile put the pair of copyins in the futex round trip at 210
 * cycles for eight bytes, and this is part of why.
 *
 * The header already said what to do: "A branch for now; the day it is on a
 * hot path it becomes patched code, which is what the flag exists to make
 * possible later without changing any caller."  It is on a hot path, and this
 * is the step before that one: the branch stays, the calls go.
 */
int pmap_smap_on;

int pmap_smap_enabled(void)
{
	return pmap_smap_on;
}

uint64_t pmap_enable_smep_smap(void)
{
	uint64_t want = 0;

	if (cpu_has_smep())
		want |= CR4_SMEP;

	/*
	 * That prediction has since come true, which is worth recording
	 * because it is the argument for turning a protection on before there
	 * is anything for it to protect.
	 *
	 * When this was written no page-table entry carried the user bit, so
	 * SMAP policed nothing; the comment said the deliberate accesses would
	 * need stac and clac once such mappings arrived, and would fault
	 * loudly if they forgot.  #411 made lower-half mappings genuinely
	 * user-reachable, and the next boot on a processor that has SMAP
	 * faulted on exactly one line — the one place the kernel reads through
	 * a user address on purpose.  Not on a machine in the field, and not
	 * as a corruption: as a page fault with an address, in a selftest.
	 */
	if (cpu_has_smap()) {
		want |= CR4_SMAP;
		pmap_smap_on = 1;
	}

	pmap_cr4_on |= want;
	if (want)
		write_cr4(read_cr4() | want);

	return want;
}

uint64_t pmap_enable_global_pages(void)
{
	if (!cpu_has_pge())
		return 0;

	pmap_cr4_on |= CR4_PGE;
	write_cr4(read_cr4() | CR4_PGE);
	return CR4_PGE;
}

int pmap_pcid_mode = PMAP_PCID_OFF;

/*
 * 🔴 WHERE INVLPG MISSES THE GLOBAL ENTRIES OF OTHER PCIDs (#412).
 *
 * On Alder Lake and Raptor Lake, INVLPG "may fail to invalidate TLB entries
 * for global pages with PCIDs different from the current PCID value": Intel's
 * errata ADL063 (12th Generation Core Specification Update 682436, rev. 040)
 * and RPL043 (13th Generation, 740518, rev. 031).  There a kernel page removed
 * while one space is loaded stays translated under the PCID of another space
 * that used it, and may survive any switch back into that space: no CR3 load is
 * required to discard a global entry (SDM Vol. 3A 253668-093US 5.10.4.1).  The
 * errata's cures are microcode, which this kernel does not load -- the
 * revision that runs is the firmware's -- or INVPCID type 2 in place of
 * INVLPG, a whole-TLB flush for every kernel page.
 * This turns PCID off instead, below the first revision without the erratum,
 * as Linux does (arch/x86/mm/init.c, invlpg_miss_ids, whose models and
 * revisions Intel gave and this table copies).  That table errs on the safe
 * side: it has Alder Lake N (0xBE), which neither specification update lists;
 * every stepping of 0xBF, though RPL043 marks the 6P+0E die (B06F5h) N/A; and
 * every 0x9A, though the Atom C1100 there counts its revisions from 0x4 and
 * never reaches 0x42c.  Not under a hypervisor: the erratum "does not apply in
 * VMX non-root operation", and a guest would read whatever revision its host
 * chose to show it.
 */
static const struct {
	uint8_t		model;		/* family 6, as the SDM displays it */
	uint32_t	fixed;		/* the first revision without the erratum */
} pcid_invlpg_erratum[] = {
	{ 0x97, 0x2e },		/* Alder Lake */
	{ 0x9a, 0x42c },	/* Alder Lake L */
	{ 0xbe, 0x11 },		/* Alder Lake N */
	{ 0xb7, 0x118 },	/* Raptor Lake */
	{ 0xba, 0x4117 },	/* Raptor Lake P */
	{ 0xbf, 0x2e },		/* Raptor Lake S */
};

int pmap_pcid_erratum(uint32_t *rev, uint32_t *fixed)
{
	unsigned family, model, i;

	if (!cpu_is_intel() || cpu_under_hypervisor())
		return 0;
	cpu_family_model(&family, &model);
	if (family != 6)
		return 0;
	for (i = 0; i < sizeof(pcid_invlpg_erratum) / sizeof(pcid_invlpg_erratum[0]); i++)
		if (pcid_invlpg_erratum[i].model == model) {
			*rev = cpu_microcode_revision();
			*fixed = pcid_invlpg_erratum[i].fixed;
			return *rev < *fixed;
		}
	return 0;
}

int pmap_pcid_why = PMAP_PCID_WHY_NOT_OFFERED;
uint32_t pmap_pcid_erratum_rev, pmap_pcid_erratum_fixed;

uint64_t pmap_enable_pcid(void)
{
	if (!cpu_has_pcid())
		return 0;
	if (boot_flag('n')) {
		pmap_pcid_why = PMAP_PCID_WHY_ASKED_OFF;
		return 0;
	}

	/*
	 * 🔴 NOT WITHOUT GLOBAL PAGES.  With CR4.PGE clear the global bit means
	 * nothing (SDM Vol. 3A 253668-093US 5.10.2.4), so every kernel
	 * translation is cached under whichever PCID was current: a kernel page
	 * removed later is invalidated by invlpg in the current PCID alone, and
	 * a space switched back into with CR3_NOFLUSH still reaches the frame,
	 * freed and handed out again.  Without INVPCID even the whole-TLB flush
	 * is a CR3 reload of one PCID.  Every processor with PCID has PGE; a VM
	 * told to hide PGE is how this arises, and Linux refuses PCID there too
	 * (setup_pcid()).  So does this.
	 */
	if ((pmap_cr4_on & CR4_PGE) == 0) {
		pmap_pcid_why = PMAP_PCID_WHY_NO_GLOBAL_PAGES;
		return 0;
	}
	if (pmap_pcid_erratum(&pmap_pcid_erratum_rev,
			      &pmap_pcid_erratum_fixed)) {
		pmap_pcid_why = PMAP_PCID_WHY_ERRATUM;
		return 0;
	}
	pmap_pcid_why = PMAP_PCID_WHY_ON;

	pmap_pcid_mode = cpu_has_invpcid() && !boot_flag('x')
		       ? PMAP_PCID_INVPCID : PMAP_PCID_NO_INVPCID;

	/*
	 * Allowed only with CR3's low twelve bits zero, which they are: every
	 * root is a page, and nothing has loaded a PCID into CR3 yet.  From here
	 * those bits ARE the PCID: 0 for the kernel's own tables, a slot's
	 * number plus one for a user space (pmap_cr3_for()).
	 */
	pmap_cr4_on |= CR4_PCIDE;
	write_cr4(read_cr4() | CR4_PCIDE);
	return CR4_PCIDE;
}

void pmap_control_regs_here(void)
{
	if (pmap_wp_on)
		write_cr0(read_cr0() | CR0_WP);
	if (pmap_cr4_on != 0)
		write_cr4(read_cr4() | pmap_cr4_on);
}
