/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Pages that lie side by side, and the map that they are found in (#821).
 *
 * Every page of the memory has a structure, in one array that is in the order
 * of the pages' addresses, and a bit in a map that is set while the page is
 * free.  A request for n pages side by side looks for n bits in a row.
 *
 * [run]   The search, over arrays and maps made up here, with holes in them and
 *     a limit, says what one that tries every place in turn says.
 *
 * [map]   The array is in the order of the addresses and each page is found by
 *     its own, the boot image's too; what is free has its bit and nothing else
 *     has; and there are as many bits as pages on the list.
 *
 * [ask]   Requests from one page to CT_MOST.  What comes lies side by side, and
 *     one is refused where no run is that long.  The pages are counted as wired
 *     when they are taken, and no longer when they are given back.
 *
 * [quick] A request does not look at every free page: the quickest of CT_ASKS
 *     takes less than half of the quickest walk of the list.  Each used to put
 *     the list in order, which is three of those walks and more, with whoever
 *     needs a page waiting.  And at its worst, for two pages where every other
 *     one is free, the search takes less than a quarter of that walk.
 *
 * [real]  A fictitious page gives its place in an object to one of the memory,
 *     as the faults that fill a page with zeros have it do, and that one is
 *     there by the structure that is its own.
 *
 * [map] is asked before the others and after them.
 */
#include <uros_development.h>

#if	UROS_DEVELOPMENT

#include <kern/boot_modules.h>
#include <kern/kalloc.h>
#include <kern/misc_protos.h>		/* printf */
#include <kern/tsc.h>
#include <mach/kern_return.h>
#include <mach/vm_param.h>
#include <vm/cpm.h>
#include <vm/free_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>

#define	CT_ARMS		6		/* [map] is asked twice */
#define	CT_COUNT	200		/* pages of a made-up memory */
#define	CT_ROUNDS	150		/* of those memories */
#define	CT_SEARCHES	6		/* in each */
#define	CT_MOST		512
#define	CT_ASKS		16
#define	CT_WALKS	4
#define	CT_OTHERS	64		/* pages that others may wire */

static struct vm_page	ct_pages[CT_COUNT];
static unsigned long	ct_bits[FREE_MAP_WORDS(CT_COUNT)];
static unsigned int	ct_seed = 821;

static unsigned int
ct_random(unsigned int n)
{
	ct_seed = ct_seed * 1103515245 + 12345;
	return (ct_seed >> 16) % n;
}

/* The search as it would be with nothing to make it quick. */
static unsigned int
ct_plain_run(unsigned int npages, vm_offset_t max_pa)
{
	unsigned int	first, k;

	for (first = 0; first + npages <= CT_COUNT; first++) {
		for (k = 0; k < npages; k++)
			if (!free_map_is_set(ct_bits, first + k) ||
			    ct_pages[first + k].phys_addr + (PAGE_SIZE - 1) >
			    max_pa ||
			    ct_pages[first + k].phys_addr !=
			    ct_pages[first].phys_addr + k * PAGE_SIZE)
				break;
		if (k == npages)
			return first;
	}
	return CT_COUNT;
}

static void
ct_make_up_a_memory(void)
{
	vm_offset_t	addr = (1 + ct_random(1000)) * PAGE_SIZE;
	unsigned int	holes = ct_random(8), busy = ct_random(101);
	unsigned int	i, n;
	boolean_t	is_free;

	for (i = 0; i < FREE_MAP_WORDS(CT_COUNT); i++)
		ct_bits[i] = 0;
	for (i = 0; i < CT_COUNT; i++) {
		ct_pages[i].phys_addr = addr;
		addr += PAGE_SIZE;
		if (ct_random(100) < holes)
			addr += (1 + ct_random(300)) * PAGE_SIZE;
	}
	for (i = 0; i < CT_COUNT;) {
		is_free = ct_random(100) >= busy;
		for (n = 1 + ct_random(ct_random(3) ? 12 : 150);
		     n > 0 && i < CT_COUNT; n--, i++)
			if (is_free)
				free_map_set(ct_bits, i);
	}
}

static int
ct_run(void)
{
	static const unsigned int	edges[] = { 1, 2, 31, 32, 33, 63, 64,
						    65, 96, 128 };
	unsigned int	round, k, npages, got, want, found = 0, wrong = 0;
	vm_offset_t	max_pa;

	for (round = 0; round < CT_ROUNDS; round++) {
		ct_make_up_a_memory();
		for (k = 0; k < CT_SEARCHES; k++) {
			npages = ct_random(2) ? 1 + ct_random(40) :
				 edges[ct_random(sizeof edges /
						 sizeof edges[0])];
			/* none, a page's last byte, and the one before it */
			max_pa = ~(vm_offset_t) 0;
			if (ct_random(3))
				max_pa = ct_pages[ct_random(CT_COUNT)].phys_addr
					 + PAGE_SIZE - 1 - ct_random(2);
			got = vm_page_free_run(ct_bits, ct_pages, CT_COUNT,
					       npages, max_pa);
			want = ct_plain_run(npages, max_pa);
			if (want < CT_COUNT)
				found++;
			if (got != want && wrong++ == 0)
				printf("cpm_test: [run] %u pages at or below "
				       "0x%lx, in made-up memory %u: the "
				       "search says %u, and one place after "
				       "the other %u\n", npages,
				       (unsigned long) max_pa, round, got,
				       want);
		}
	}
	printf("cpm_test: [run] %u of %u searches in %u made-up memories say "
	       "what trying every place says, %u of them that there is one%s\n",
	       CT_ROUNDS * CT_SEARCHES - wrong, CT_ROUNDS * CT_SEARCHES,
	       CT_ROUNDS, found, wrong ? " -- WRONG (#821)" : "");
	return wrong == 0;
}

static int
ct_map(const char *when)
{
	struct vm_page_census	c;
	vm_offset_t		image;
	vm_size_t		image_size, off;
	unsigned int		image_pages = 0, without = 0;
	vm_page_t		m;
	int			ok;

	vm_page_census(&c);
	if (machine_boot_module(0, &image, &image_size))
		for (off = 0; off < image_size; off += PAGE_SIZE) {
			image_pages++;
			m = vm_page_at(image + off);
			if (m == VM_PAGE_NULL || m->free)
				without++;
		}
	ok = c.astray == 0 && c.differ == 0 && without == 0 &&
	     c.bits == c.listed && c.bits == c.counted;
	printf("cpm_test: [map] %s: %u pages, %u not in the order of their "
	       "addresses or not found by them, %u free with no bit or not "
	       "free with one (the first at 0x%lx), %u bits, %u on the list, "
	       "%u counted\n", when, c.pages, c.astray, c.differ,
	       (unsigned long) c.where, c.bits, c.listed, c.counted);
	printf("cpm_test: [map] and %u of the boot image, %u with no structure "
	       "of their own%s\n", image_pages, without,
	       ok ? "" : " -- WRONG (#821)");
	return ok;
}

/*
 * One request of `npages', and all of them given back.  False if it answers
 * what it should not: *off is by how many pages the count of the wired ones is
 * off, when they are taken or when they are back.
 */
static int
ct_ask_for(unsigned int npages, boolean_t wire, int *off)
{
	struct vm_page_census	c;
	vm_page_t		list = VM_PAGE_NULL, m, next;
	unsigned int		n = 0, wrong = 0;
	kern_return_t		kr;
	int			before = vm_page_wire_count, taken, back;

	kr = cpm_allocate((vm_size_t) npages * PAGE_SIZE, &list, wire);
	if (kr != KERN_SUCCESS) {
		vm_page_census(&c);
		*off = 0;
		printf("cpm_test: [ask] %u pages: refused, kr=%d, and the "
		       "longest run is of %u%s\n", npages, kr, c.longest,
		       c.longest >= npages ? " -- WRONG (#821)" : "");
		return c.longest < npages;
	}

	taken = vm_page_wire_count - before - (int) npages;
	vm_page_lock_queues();
	for (m = list; m != VM_PAGE_NULL; m = next) {
		next = (vm_page_t) m->pageq.next;
		if (m->phys_addr != list->phys_addr + n * PAGE_SIZE ||
		    m->free || m->gobbled == wire || vm_page_at(m->phys_addr)
		    != m)
			wrong++;
		n++;
	}
	for (m = list; m != VM_PAGE_NULL; m = next) {
		next = (vm_page_t) m->pageq.next;
		vm_page_free(m);
	}
	vm_page_unlock_queues();
	back = vm_page_wire_count - before;

	*off = back < -CT_OTHERS || back > CT_OTHERS ? back : taken;
	if (wrong != 0 || n != npages)
		printf("cpm_test: [ask] %u pages: %u came, %u of them not side "
		       "by side, or not taken as they should be -- WRONG "
		       "(#821)\n", npages, n, wrong);
	return wrong == 0 && n == npages;
}

static int
ct_ask(void)
{
	static const unsigned int	sizes[] = { 1, 2, 3, 16, 63, 64, 65,
						    128, CT_MOST };
	unsigned int	i, good = 0, asked = 0;
	int		off, worst = 0, wire;

	for (wire = 0; wire < 2; wire++)
		for (i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
			asked++;
			good += ct_ask_for(sizes[i], wire, &off);
			if (off > worst)
				worst = off;
			if (-off > worst)
				worst = -off;
		}
	printf("cpm_test: [ask] %u of %u requests, of 1 to %u pages, answered "
	       "as they should be, and the count of the wired pages %d off at "
	       "most%s\n", good, asked, CT_MOST, worst,
	       good != asked || worst > CT_OTHERS ? " -- WRONG (#821)" : "");
	return good == asked && worst <= CT_OTHERS;
}

/*
 * The quickest of CT_ASKS searches for two pages side by side, where every
 * other one of the memory's is free: 0 if one says that there are two.
 */
static uint64_t
ct_worst(const struct vm_page_census *c)
{
	vm_size_t	size = FREE_MAP_WORDS(c->pages) * sizeof(long);
	unsigned long	*map = (unsigned long *) kalloc(size);
	uint64_t	start, took, least = ~0ULL;
	unsigned int	i, got;

	if (map == 0)
		return 0;
	for (i = 0; i < FREE_MAP_WORDS(c->pages); i++)
		map[i] = ~0UL / 3;
	for (i = 0; i < CT_ASKS && least != 0; i++) {
		start = urmach_tsc();
		got = vm_page_free_run(map, c->array, c->pages, 2,
				       ~(vm_offset_t) 0);
		took = urmach_tsc() - start;
		if (got != c->pages)
			least = 0;
		else if (took < least)
			least = took;
	}
	kfree((vm_offset_t) map, size);
	return least;
}

static int
ct_quick(void)
{
	struct vm_page_census	c;
	uint64_t		start, took, ask = ~0ULL, walk = ~0ULL, worst;
	vm_page_t		m;
	unsigned int		i;
	int			slow;

	for (i = 0; i < CT_ASKS; i++) {
		start = urmach_tsc();
		if (cpm_allocate(PAGE_SIZE, &m, FALSE) != KERN_SUCCESS) {
			printf("cpm_test: [quick] one page is refused -- WRONG "
			       "(#821)\n");
			return 0;
		}
		took = urmach_tsc() - start;
		if (took < ask)
			ask = took;
		vm_page_lock_queues();
		vm_page_free(m);
		vm_page_unlock_queues();
	}
	for (i = 0; i < CT_WALKS; i++) {
		vm_page_census(&c);
		if (c.walk < walk)
			walk = c.walk;
	}
	printf("cpm_test: [quick] a request for a page takes %llu cycles, the "
	       "quickest of %u, and a walk of the %u free ones %llu%s\n",
	       (unsigned long long) ask, CT_ASKS, c.listed,
	       (unsigned long long) walk,
	       ask >= walk / 2 ? " -- WRONG: it looks at all of them (#821)" :
				 "");
	worst = ct_worst(&c);
	slow = worst == 0 || worst >= walk / 4;
	printf("cpm_test: [quick] and one for 2, where every other page is "
	       "free, %llu%s\n", (unsigned long long) worst,
	       slow ? " -- WRONG: it looks at each of them (#821)" : "");
	return ask < walk / 2 && !slow;
}

static int
ct_real(void)
{
	vm_object_t	object = vm_object_allocate(PAGE_SIZE);
	vm_offset_t	where = 0;
	vm_page_t	m, real_m;
	int		ok = 0;

	VM_PAGE_GRAB_FICTITIOUS(m);
	vm_object_lock(object);
	vm_page_insert(m, object, 0);
	real_m = vm_page_make_real(m);
	if (real_m != VM_PAGE_NULL) {
		where = real_m->phys_addr;
		ok = !real_m->fictitious && vm_page_at(where) == real_m &&
		     vm_page_lookup(object, 0) == real_m;
		m = real_m;
	}
	printf("cpm_test: [real] a fictitious page gave its place in an object "
	       "to page 0x%lx, which is there by %s\n", (unsigned long) where,
	       ok ? "its own structure" :
		    "a structure that is not its own -- WRONG (#821)");
	VM_PAGE_FREE(m);
	vm_object_unlock(object);
	vm_object_deallocate(object);
	return ok;
}

void
cpm_test(void)
{
	int	passed = 0;

	printf("cpm_test: starting\n");
	passed += ct_run();
	passed += ct_map("before");
	passed += ct_ask();
	passed += ct_quick();
	passed += ct_real();
	passed += ct_map("after");
	printf("cpm_test: %d of %d arms passed%s\n", passed, CT_ARMS,
	       passed == CT_ARMS ? "" : " -- WRONG");
}

#endif	/* UROS_DEVELOPMENT */
