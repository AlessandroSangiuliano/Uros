/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Copy-on-write, asked of a real task (#407).
 *
 * #407's done-when has five clauses and four of them already have something
 * that exercises them: the VM boots, faults have fault_test, the shootdown has
 * tlb_shootdown_selftest(), and the pmap test paths are eighteen self-tests in
 * boot_c.c.  The fifth is "forks with COW", and nothing on this target has ever
 * gone near it.
 *
 * pmap_protect() exists and protect_unmap_selftest() exercises it, but that is
 * not the same claim.  A fork with copy-on-write puts four mechanisms in a row
 * -- vm_map_fork building the shadow objects, pmap_protect downgrading the
 * parent's mappings, the shootdown that makes the downgrade real on every
 * processor, and vm_fault walking the shadow chain to make the private copy --
 * and the value of asking for it here is that a break anywhere along that row
 * shows up as one wrong number.
 *
 * ⚠️ No fork(2) and no exec.  Neither exists on this target and neither is
 * needed: a fork IS task_create with inherit_memory, and a task with no thread
 * in it is the cleanest possible subject, because nothing inside it can move
 * while it is being read.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/vm_prot.h>
#include <mach/vm_inherit.h>
#include <mach/host_info.h>		/* HOST_VM_INFO, arm six (#699) */
#include <mach/mach_host.h>		/* host_statistics() user stub (#699) */
#include <mach/bootstrap.h>		/* the privileged host port it takes */
#include <mach/mach_interface.h>
#include <mach/mach_syscalls.h>
#include <mach/memory_entry.h>	/* arms nine to fourteen (#911) */
#include <mach_debug/mach_debug.h>	/* host_zone_info(), arm twelve */

#include <stdio.h>

/*
 * Eight pages for the copied region, one for the shared control.
 *
 * Eight rather than one because arm four times each first store separately and
 * prints all eight: the first is a warm-up whatever the mechanism costs, and an
 * average would hide that instead of showing it.
 */
#define COW_PAGES	8

/*
 * How many times arm five forks, and therefore how deep it drives the chain.
 *
 * Six is chosen against the page budget rather than for a round number: the
 * arm needs one virgin page per level twice over -- once with the children
 * alive and once after they are gone -- so it costs 2 * DEPTH_STEPS pages, and
 * every one of them must be a page no earlier level has already copied.
 */
#define DEPTH_STEPS	6

/*
 * The mirror the child is read into, sized for the largest page this target
 * can have rather than for the page it does have.  main() refuses to run if
 * vm_page_size exceeds it, which is a check and not a comment: a bigger page
 * would silently write past this array.
 */
#define MIRROR_PAGE_MAX	4096

/*
 * A pattern per page, not one pattern for the region.
 *
 * Two pages that both hold the same witness cannot tell a copy that worked from
 * a copy that duplicated the wrong page eight times, and the second is exactly
 * what a shadow chain walked from the wrong offset would produce.  The page
 * index in the low byte means every page names itself.
 */
#define PAT_A(i)	(0xA0A0A0A0A0A00000ULL + (unsigned long long) (i))
#define PAT_B(i)	(0xB0B0B0B0B0B00000ULL + (unsigned long long) (i))

#define SHARE_A		0x5A5A5A5A5A5A0001ULL
#define SHARE_B		0x5B5B5B5B5B5B0001ULL

/*
 * The last word of every page carries the complement of the first.
 *
 * A copy that runs out early leaves a page whose head is new and whose tail is
 * old, which is a defect with no symptom if only the head is read -- and the
 * head is the word every naive test reads.
 */
#define TAIL(v)		(~(unsigned long long) (v))

typedef volatile unsigned long long	*word_t;

static vm_address_t	cow_region;
static vm_address_t	share_region;
static vm_size_t	cow_size;
static mach_port_t	child = MACH_PORT_NULL;

static unsigned char	mirror[COW_PAGES * MIRROR_PAGE_MAX];

static unsigned long long fault_cycles[COW_PAGES];
static unsigned long long copy_cycles;

/*
 * ⚠️ rdtsc and not a clock call.  What is being timed is one store, and any
 * measurement that costs a message is larger than its own subject.
 *
 * lfence first because the counter must not be read before the store ahead of
 * it has issued.  This does not make rdtsc exact -- nothing does -- but the
 * quantity being measured here is a page fault, which is thousands of cycles,
 * and the slop is tens.
 */
static inline unsigned long long
cycles(void)
{
	unsigned int lo, hi;

	__asm__ __volatile__("lfence; rdtsc" : "=a" (lo), "=d" (hi) :: "memory");
	return ((unsigned long long) hi << 32) | lo;
}

static word_t
head_of(vm_address_t base, int page)
{
	return (word_t) (base + (unsigned long) page * vm_page_size);
}

static word_t
tail_of(vm_address_t base, int page)
{
	return (word_t) (base + (unsigned long) (page + 1) * vm_page_size
			      - sizeof(unsigned long long));
}

static unsigned long long
mirror_head(int page)
{
	unsigned long long v;

	__builtin_memcpy(&v, mirror + (unsigned long) page * vm_page_size,
			 sizeof v);
	return v;
}

static unsigned long long
mirror_tail(int page)
{
	unsigned long long v;

	__builtin_memcpy(&v, mirror + (unsigned long) (page + 1) * vm_page_size
			       - sizeof v, sizeof v);
	return v;
}

/*
 * Reading the child.
 *
 * ⚠️ read-overwrite and NOT vm_read, and the reason is that this test would
 * otherwise measure itself.  vm_read hands its answer back as out-of-line
 * memory, and out-of-line memory in Mach is delivered by the very copy-on-write
 * machinery under examination: a broken COW would break the instrument and the
 * test would report a wrong value for the subject when the fault was in the
 * ruler.  The overwrite form writes into a buffer this task already owns and
 * has already touched, so nothing is mapped and nothing is copied on write.
 *
 * ⚠️ Writing this test is what found that vm_read_overwrite had no definition
 * on either target, despite <mach.h> having declared it all along: libmach
 * drops the ms_*.c wrappers because the MIG stubs supply their public names
 * instead, and this call is in no .defs at all, so nothing supplied it.  It
 * exists now, in libmach/syscall_wrappers.c, and this is its first caller --
 * which is the only reason to prefer it here over the raw trap it wraps.  A
 * wrapper nothing calls is a wrapper nothing has tested.
 */
static int
read_child(vm_address_t addr, vm_size_t size)
{
	vm_size_t	got = 0;
	kern_return_t	kr;

	kr = vm_read_overwrite(child, addr, size, (vm_address_t) mirror, &got);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: vm_read_overwrite(0x%lx) failed (%d) — WRONG\n",
		       (unsigned long) addr, kr);
		return 0;
	}
	if (got != size) {
		printf("cow_test: asked the child for %lu bytes and got %lu "
		       "— WRONG\n", (unsigned long) size, (unsigned long) got);
		return 0;
	}
	return 1;
}

/*
 * The baseline arm four compares the fault against.
 *
 * Returns cycles per page, or zero if it could not be measured -- and zero is
 * reported as "not measured" rather than folded into the ratio, because a
 * break-even computed from a missing denominator is a number that looks like
 * an answer.
 */
static unsigned long long
measure_page_copy(void)
{
	vm_address_t		scratch = 0;
	unsigned long long	*src, *dst;
	unsigned long long	t0, t1;
	unsigned		w, words;
	int			i;
	kern_return_t		kr;

	kr = vm_allocate(mach_task_self(), &scratch, 2 * vm_page_size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [4] no scratch for the copy baseline (%d)"
		       " — WRONG, the cost is not reported\n", kr);
		return 0;
	}

	src = (unsigned long long *) scratch;
	dst = (unsigned long long *) (scratch + vm_page_size);
	words = (unsigned) (vm_page_size / sizeof(unsigned long long));

	/*
	 * Touch both first.  A fault taken inside the baseline would put the
	 * thing being compared into the comparison.
	 */
	for (w = 0; w < words; w++) {
		src[w] = 0x1111111111111111ULL + w;
		dst[w] = 0;
	}

	t0 = cycles();
	for (i = 0; i < COW_PAGES; i++)
		for (w = 0; w < words; w++)
			dst[w] = src[w];
	t1 = cycles();

	(void) vm_deallocate(mach_task_self(), scratch, 2 * vm_page_size);
	return (t1 - t0) / COW_PAGES;
}

/*
 * Print a label and a row of cycle counts as ONE printf (#578).
 *
 * These rows used to be a printf per number, so each line reached the console
 * as nine writes, and on more than one processor another task's line landed
 * between two of them: `children alive: 4719bootstrap: ...'.  134 of the glued
 * lines in two days of boots were these three rows.
 */
/* The longest row printed: fault_cycles has COW_PAGES, the depth rows
 * DEPTH_STEPS; the buffer is sized from whichever is larger, so no value is
 * ever dropped to make a row fit. */
#define	ROW_MAX	(COW_PAGES > DEPTH_STEPS ? COW_PAGES : DEPTH_STEPS)

static void
print_cycles_row(const char *label, const unsigned long long *v, int n)
{
	char	line[128 + 21 * ROW_MAX];	/* label + " %llu" x ROW_MAX */
	size_t	len;
	int	i;

	/*
	 * ⚠️ strlen() and not sprintf()'s return value: libmach's sprintf is
	 * defined void, whatever the prototype in <stdio.h> says, so what it
	 * "returns" is whatever was in the register.  Found by review.
	 */
	sprintf(line, "%s", label);
	len = strlen(line);
	for (i = 0; i < n; i++) {
		sprintf(line + len, " %llu", v[i]);
		len += strlen(line + len);
	}
	printf("%s\n", line);
}


/*
 * ── Arm five: what a shadow chain costs, one level at a time ─────────────
 *
 * Mach's copy-on-write is not one indirection, it is a CHAIN.  Every fork of an
 * address space that has already been forked stacks another shadow object over
 * the last, and a fault on a page none of them has copied yet has to walk down
 * the whole stack to find where the page really lives.  vm_object_collapse()
 * exists to fold those away again, and the historic complaint about Mach's VM
 * is precisely that the chain outruns the collapse.
 *
 * 🔑 The children have to be kept ALIVE for the chain to exist at all.  A
 * shadow whose only other reference has gone is exactly what collapse is
 * allowed to fold, so a version of this arm that tidied up after each fork
 * would measure a chain of depth one, six times, and report a flat line as
 * evidence that there is no problem.
 *
 * Which is also what makes the second half a real control rather than a
 * postscript: the same measurement is taken again on fresh pages once all but
 * one of the children are gone.  If the first half climbs and the second is
 * flat, the climb was the chain and collapse works.  If the second half climbs
 * too, the chain is not being folded, and that is a finding rather than a slow
 * test.
 *
 * ⚠️ All but ONE, and the survivor is load-bearing -- see the comment at the
 * termination below.  With nobody left the second half stops being a
 * copy-on-write fault at all, and comparing it to the first would be comparing
 * two different events.
 */
static void
measure_chain_depth(void)
{
	static mach_port_t	kids[DEPTH_STEPS];
	static unsigned long long deep[DEPTH_STEPS];
	static unsigned long long shallow[DEPTH_STEPS];
	vm_address_t		region = 0;
	vm_size_t		size;
	unsigned long long	t0, t1;
	kern_return_t		kr;
	int			i;
	int			forked = 0;

	size = (vm_size_t) (2 * DEPTH_STEPS) * vm_page_size;
	kr = vm_allocate(mach_task_self(), &region, size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [5] vm_allocate of the depth region failed "
		       "(%d) — the chain is not measured\n", kr);
		return;
	}

	/*
	 * Every page touched before the first fork, for the reason arm four
	 * needed the same thing: an untouched page faults because it is not
	 * resident, which is a different fault at a different price, and the
	 * difference would be read as depth.
	 */
	for (i = 0; i < 2 * DEPTH_STEPS; i++)
		*head_of(region, i) = PAT_A(i);

	for (i = 0; i < DEPTH_STEPS; i++) {
		mach_port_t	kid = MACH_PORT_NULL;
		word_t		p;

		kr = task_create(mach_task_self(), (ledger_port_array_t) 0, 0,
				 TRUE, &kid);
		if (kr != KERN_SUCCESS) {
			printf("cow_test: [5] fork %d failed (%d) — the depths "
			       "past here are not measured\n", i + 1, kr);
			break;
		}
		kids[forked++] = kid;

		p = head_of(region, i);
		t0 = cycles();
		*p = PAT_B(i);
		t1 = cycles();
		deep[i] = t1 - t0;
	}

	print_cycles_row("cow_test: [5] fault cycles by chain depth, children alive:",
			 deep, forked);

	/*
	 * And now take the references away -- all but ONE.
	 *
	 * 🔑 Keeping the first child alive is what makes the two halves
	 * comparable, and the first version of this arm got it wrong by
	 * terminating every one of them.  With no child left at all, the
	 * collapse is free to fold the whole chain away, and a write to a page
	 * afterwards need not copy anything: it can be a plain protection
	 * upgrade.  That is a DIFFERENT EVENT, not the same event made faster,
	 * so the two halves would have been measuring two things and the
	 * difference between them would have looked like a speed-up.
	 *
	 * One survivor forces at least one shadow to stay, so the second half
	 * is still a genuine copy-on-write fault and the only thing that has
	 * changed between the halves is how deep the chain is.
	 *
	 * Nothing here waits for the collapse -- there is nothing to wait on --
	 * so what the second half measures is whatever the kernel has managed
	 * by the time the next fault asks, which is the honest question anyway.
	 */
	for (i = 1; i < forked; i++)
		(void) task_terminate(kids[i]);

	for (i = 0; i < forked; i++) {
		word_t	p = head_of(region, DEPTH_STEPS + i);

		t0 = cycles();
		*p = PAT_B(DEPTH_STEPS + i);
		t1 = cycles();
		shallow[i] = t1 - t0;
	}

	print_cycles_row("cow_test: [5] the same pages with one child left, chain shallow:",
			 shallow, forked);

	if (forked > 0)
		(void) task_terminate(kids[0]);

	(void) vm_deallocate(mach_task_self(), region, size);
}

/*
 * Arm six (#699): what reading a parent's pages costs after a fork.
 *
 * A fork protects the parent's writable pages read-only, through
 * pmap_protect(), so that its next write faults and copies.  A read must not
 * fault: the page is still the parent's and still readable from ring 3.  It
 * did, every one, while a protect took U/S away along with WRITE -- the read
 * was a protection fault, and vm_fault mapped the page again.  So: READ_PAGES
 * pages touched, a fork, each page read once, and the system's fault count
 * (HOST_VM_INFO) around the reads.  The count is the whole machine's, and other
 * tasks fault in the same window, so READ_PAGES is large enough that one fault
 * per page stands out; the number is printed and not judged, as arm five's
 * are, since no threshold here is this test's to choose.
 *
 * host_statistics() takes the privileged host port (mach_host.defs:
 * host_priv_t), and refuses mach_host_self()'s name port with
 * KERN_INVALID_HOST; bootstrap hands the privileged one out, as it does to
 * act_test's arm nine.
 */
#define READ_PAGES	256

static void
read_after_fork(mach_port_t host_priv)
{
	mach_port_t		kid = MACH_PORT_NULL;
	vm_statistics_data_t	before, after;
	mach_msg_type_number_t	n;
	vm_address_t		region = 0;
	vm_size_t		size = (vm_size_t) READ_PAGES * vm_page_size;
	unsigned long long	sum = 0;
	kern_return_t		kr, kb, ka;
	int			i;

	kr = vm_allocate(mach_task_self(), &region, size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [6] vm_allocate of %d pages failed (%d) — "
		       "not measured\n", READ_PAGES, kr);
		return;
	}
	/* Resident and writable before the fork, so that the fork protects. */
	for (i = 0; i < READ_PAGES; i++)
		*(volatile unsigned long long *)
			(region + (vm_offset_t) i * vm_page_size) = (unsigned) i;

	kr = task_create(mach_task_self(), (ledger_port_array_t) 0, 0, TRUE,
			 &kid);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [6] fork failed (%d) — not measured\n", kr);
		(void) vm_deallocate(mach_task_self(), region, size);
		return;
	}

	n = HOST_VM_INFO_COUNT;
	kb = host_statistics(host_priv, HOST_VM_INFO, (host_info_t) &before,
			     &n);
	for (i = 0; i < READ_PAGES; i++)
		sum += *(volatile unsigned long long *)
			(region + (vm_offset_t) i * vm_page_size);
	n = HOST_VM_INFO_COUNT;
	ka = host_statistics(host_priv, HOST_VM_INFO, (host_info_t) &after,
			     &n);

	if (kb != KERN_SUCCESS || ka != KERN_SUCCESS)
		printf("cow_test: [6] host_statistics refused (%d, %d) — "
		       "not measured\n", kb, ka);
	else
		printf("cow_test: [6] %d pages read after a fork: %d faults in "
		       "the whole system meanwhile, %d of them copy-on-write "
		       "(read back %llu) (#699)\n", READ_PAGES,
		       (int) (after.faults - before.faults),
		       (int) (after.cow_faults - before.cow_faults), sum);

	(void) task_terminate(kid);
	(void) mach_port_deallocate(mach_task_self(), kid);
	(void) vm_deallocate(mach_task_self(), region, size);
}

/*
 * Arm seven (#699): does the fault count see a fault that vm_fault()'s fast
 * path resolves?  Arm six's number is HOST_VM_INFO's faults, and the count
 * used to be taken in vm_fault_page(), which the fast path never calls: a
 * fault on a resident page went uncounted, and arm six read 0 with the fix it
 * measures and without it.  So: FAST_PAGES pages touched, protected to nothing
 * -- which takes them out of the pmap while their object keeps them -- and
 * back to read and write, then each read once: FAST_PAGES faults, every one on
 * a resident page, and the count must rise by at least that.
 *
 * Other tasks' faults in the same window can only add, and in one boot of sixty
 * they were enough to make up for the reads that a kernel did not count
 * (#1124).  So it is asked FAST_ROUNDS times, and one round that falls short is
 * the kernel's.
 */
#define FAST_PAGES	64
#define FAST_ROUNDS	8

/* One round: what the count rose by, or -1 with the failure said. */
static int
fast_round(mach_port_t host_priv)
{
	vm_statistics_data_t	before, after;
	mach_msg_type_number_t	n;
	vm_address_t		region = 0;
	vm_size_t		size = (vm_size_t) FAST_PAGES * vm_page_size;
	unsigned long long	sum = 0;
	kern_return_t		kr, kb, ka;
	int			i;

	kr = vm_allocate(mach_task_self(), &region, size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [7] vm_allocate of %d pages failed (%d) — "
		       "WRONG\n", FAST_PAGES, kr);
		return -1;
	}
	for (i = 0; i < FAST_PAGES; i++)
		*(volatile unsigned long long *)
			(region + (vm_offset_t) i * vm_page_size) = (unsigned) i;

	kr = vm_protect(mach_task_self(), region, size, FALSE, VM_PROT_NONE);
	if (kr == KERN_SUCCESS)
		kr = vm_protect(mach_task_self(), region, size, FALSE,
				VM_PROT_READ | VM_PROT_WRITE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [7] vm_protect failed (%d) — WRONG\n", kr);
		(void) vm_deallocate(mach_task_self(), region, size);
		return -1;
	}

	n = HOST_VM_INFO_COUNT;
	kb = host_statistics(host_priv, HOST_VM_INFO, (host_info_t) &before,
			     &n);
	for (i = 0; i < FAST_PAGES; i++)
		sum += *(volatile unsigned long long *)
			(region + (vm_offset_t) i * vm_page_size);
	n = HOST_VM_INFO_COUNT;
	ka = host_statistics(host_priv, HOST_VM_INFO, (host_info_t) &after,
			     &n);
	(void) vm_deallocate(mach_task_self(), region, size);

	if (kb != KERN_SUCCESS || ka != KERN_SUCCESS) {
		printf("cow_test: [7] host_statistics refused (%d, %d) — "
		       "WRONG\n", kb, ka);
		return -1;
	}
	if (sum != (unsigned long long) FAST_PAGES * (FAST_PAGES - 1) / 2) {
		printf("cow_test: [7] the pages read back %llu — WRONG, not "
		       "what was written in them\n", sum);
		return -1;
	}
	return (int) (after.faults - before.faults);
}

static int
count_fast_faults(mach_port_t host_priv)
{
	int	i, n, counted = -1;

	for (i = 0; i < FAST_ROUNDS; i++) {
		n = fast_round(host_priv);
		if (n < 0)
			return 0;
		if (counted < 0 || n < counted)
			counted = n;
	}
	if (counted < FAST_PAGES) {
		printf("cow_test: [7] %d reads of pages the pmap had dropped "
		       "and their object kept: the fault count rose by %d, "
		       "wanted at least %d — WRONG, a fault the fast path "
		       "resolves is not counted (#699)\n", FAST_PAGES, counted,
		       FAST_PAGES);
		return 0;
	}
	printf("cow_test: [7] %d reads of pages the pmap had dropped and their "
	       "object kept: the fault count rose by %d or more in each of %d "
	       "rounds, at least one a read — PASS (#699)\n", FAST_PAGES,
	       counted, FAST_ROUNDS);
	return 1;
}

/*
 * Arms six and seven ask host_statistics(), and every port bootstrap_ports()
 * hands out goes back, used or not.  Returns arm seven's verdict: six has none.
 */
static int
ask_the_fault_count(void)
{
	mach_port_t	host_priv = MACH_PORT_NULL, device = MACH_PORT_NULL;
	mach_port_t	lw = MACH_PORT_NULL, lp = MACH_PORT_NULL;
	mach_port_t	sec = MACH_PORT_NULL;
	kern_return_t	kr;
	int		verdict = 0;

	kr = bootstrap_ports(bootstrap_port, &host_priv, &device, &lw, &lp,
			     &sec);
	if (kr != KERN_SUCCESS)
		printf("cow_test: [6] and [7] no privileged host port from "
		       "bootstrap (%d) — WRONG\n", kr);
	else {
		read_after_fork(host_priv);
		verdict = count_fast_faults(host_priv);
	}

	if (host_priv != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), host_priv);
	if (device != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), device);
	if (lw != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), lw);
	if (lp != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), lp);
	if (sec != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), sec);

	return verdict;
}

/*
 * Arm eight (#699): does copy-on-write survive a protect to read-only and
 * back?  vm_map_protect() raises a protection by calling pmap_protect() with
 * it, and leaves the rise to the next fault, which is where a page still
 * shared copy-on-write gets copied; a pmap that gave WRITE back made such a
 * page writable in place, and the parent's writes reached its child.  So: a
 * fork, the parent protects its pages read-only and back to read-write,
 * writes every one, and the child's copy is read, which must hold what it
 * held at the fork in every page.  The control is the same without the two
 * protects, and must hold too.
 *
 * Returns how many of the child's pages changed, or -1 if a call failed.
 */
static int
child_pages_changed(int reprotect)
{
	vm_address_t	region = 0;
	vm_size_t	size = (vm_size_t) COW_PAGES * vm_page_size;
	mach_port_t	kid = MACH_PORT_NULL;
	vm_size_t	got = 0;
	kern_return_t	kr;
	int		i, changed = 0;

	kr = vm_allocate(mach_task_self(), &region, size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [8] vm_allocate failed (%d) — WRONG\n", kr);
		return -1;
	}
	for (i = 0; i < COW_PAGES; i++)
		*(volatile unsigned long long *)
			(region + (vm_offset_t) i * vm_page_size) = 0xa0 + i;

	kr = task_create(mach_task_self(), (ledger_port_array_t) 0, 0, TRUE,
			 &kid);
	if (kr == KERN_SUCCESS && reprotect)
		kr = vm_protect(mach_task_self(), region, size, FALSE,
				VM_PROT_READ);
	if (kr == KERN_SUCCESS && reprotect)
		kr = vm_protect(mach_task_self(), region, size, FALSE,
				VM_PROT_READ | VM_PROT_WRITE);
	if (kr == KERN_SUCCESS) {
		for (i = 0; i < COW_PAGES; i++)
			*(volatile unsigned long long *)
				(region + (vm_offset_t) i * vm_page_size) =
				0xb0 + i;
		kr = vm_read_overwrite(kid, region, size,
				       (vm_address_t) mirror, &got);
	}
	if (kr != KERN_SUCCESS)
		printf("cow_test: [8] task_create, vm_protect or "
		       "vm_read_overwrite failed (%d) — WRONG\n", kr);
	else
		for (i = 0; i < COW_PAGES; i++)
			if (*(unsigned long long *)
			    (mirror + (vm_offset_t) i * vm_page_size) !=
			    (unsigned long long) (0xa0 + i))
				changed++;

	if (kid != MACH_PORT_NULL) {
		(void) task_terminate(kid);
		(void) mach_port_deallocate(mach_task_self(), kid);
	}
	(void) vm_deallocate(mach_task_self(), region, size);
	return kr == KERN_SUCCESS ? changed : -1;
}

static int
reprotect_keeps_copy(void)
{
	int	control = child_pages_changed(0);
	int	question;

	if (control != 0) {
		if (control > 0)
			printf("cow_test: [8] without a protect the parent's "
			       "writes changed the child's copy in %d of %d "
			       "pages — WRONG\n", control, COW_PAGES);
		return 0;
	}
	question = child_pages_changed(1);
	if (question < 0)
		return 0;
	if (question > 0) {
		printf("cow_test: [8] after a protect to read-only and back the "
		       "parent's writes changed the child's copy in %d of %d "
		       "pages — WRONG, the protect gave WRITE back (#699)\n",
		       question, COW_PAGES);
		return 0;
	}
	printf("cow_test: [8] the parent protects %d pages read-only and back "
	       "after a fork and writes them: the child's copy changed in %d, "
	       "and in %d without the protects — PASS (#699)\n", COW_PAGES,
	       question, control);
	return 1;
}

/*
 * ── Arms nine to fourteen: memory entries (#911) ──────────────────────────
 *
 * urmach_make_memory_entry() names a range of a task's memory by a port, and
 * vm_map() maps the port: the same pages, in this task or in another, and no
 * task port changes hands.  Until it existed the only way to put a page of one
 * task into another was vm_remap(), which takes the other task's port -- and
 * FLIPC's endpoint was handed the port of every client that connected, for
 * that one call.
 *
 * Here because an entry is sharing, and this program is where sharing and
 * copying are asked of the VM: arm fourteen forks a task that maps an entry,
 * and the fork's copy must not end the sharing.
 */
#define ME_PAGES	4
#define RW		(VM_PROT_READ | VM_PROT_WRITE)

/*
 * Arm twelve's rounds and its threshold.  An element taken from a per-processor
 * magazine moves no zone count, and the magazines hold fifteen each, so a
 * count can move by up to fifteen for each processor without anything having
 * leaked.  256 entries that all stayed would move it by far more than half of
 * 256; ones that went move it by no more than the magazines' slack.
 */
#define ME_ROUNDS	256
#define ME_GREW		(ME_ROUNDS / 2)

static word_t
me_word(vm_address_t base, int page)
{
	return (word_t) (base + (vm_offset_t) page * vm_page_size);
}

/* urmach_make_memory_entry() over this task: `n' segments from ends[], prots[]. */
static kern_return_t
me_make(vm_address_t address, vm_size_t size, natural_t n,
	const vm_size_t *ends, const vm_prot_t *prots, mach_port_t *entry)
{
	urmach_memory_entry_ends_t	e;
	urmach_memory_entry_prots_t	p;
	natural_t			i;

	for (i = 0; i < URMACH_MEMORY_ENTRY_SEGMENTS_MAX; i++) {
		e[i] = (i < n) ? ends[i] : 0;
		p[i] = (i < n) ? prots[i] : VM_PROT_NONE;
	}
	*entry = MACH_PORT_NULL;
	return urmach_make_memory_entry(mach_task_self(), address, size, e, p,
					n, entry);
}

/* An entry mapped anywhere in `task', from `offset' for `size'. */
static kern_return_t
me_map(mach_port_t task, mach_port_t entry, vm_offset_t offset, vm_size_t size,
       vm_prot_t cur, vm_prot_t max, vm_address_t *at)
{
	*at = 0;
	return vm_map(task, at, size, 0, TRUE, entry, offset, FALSE, cur, max,
		      VM_INHERIT_DEFAULT);
}

/* The current and maximum protection of the page at `address' in `task'. */
static kern_return_t
me_protections(mach_port_t task, vm_address_t address, vm_prot_t *cur,
	       vm_prot_t *max)
{
	vm_address_t			found = address;
	vm_size_t			size = 0;
	vm_region_basic_info_data_t	info;
	mach_msg_type_number_t		count = VM_REGION_BASIC_INFO_COUNT;
	mach_port_t			name = MACH_PORT_NULL;
	kern_return_t			kr;

	kr = vm_region(task, &found, &size, VM_REGION_BASIC_INFO,
		       (vm_region_info_t) &info, &count, &name);
	if (name != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), name);
	if (kr != KERN_SUCCESS)
		return kr;
	if (found > address)		/* the next region: this page is not mapped */
		return KERN_INVALID_ADDRESS;
	*cur = info.protection;
	*max = info.max_protection;
	return KERN_SUCCESS;
}

static void
me_release(mach_port_t *entry)
{
	if (*entry != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), *entry);
	*entry = MACH_PORT_NULL;
}

/*
 * Arm nine: an entry shares.  Three pages, an entry over them with one
 * segment, the entry mapped again: the second mapping reads what the first
 * wrote, each sees the other's writes, and the pages outlive the first
 * mapping, which is what the entry holds them for.
 */
static int
entry_shares(void)
{
	vm_size_t	size = 3 * vm_page_size;
	vm_size_t	ends[1];
	vm_prot_t	prots[1] = { RW };
	vm_address_t	first = 0, second = 0;
	mach_port_t	entry = MACH_PORT_NULL;
	kern_return_t	kr;
	int		i, read = 0, both = 0, kept = 0;

	ends[0] = size;
	kr = vm_allocate(mach_task_self(), &first, size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [9] vm_allocate failed (%d) — WRONG\n", kr);
		return 0;
	}
	for (i = 0; i < 3; i++)
		*me_word(first, i) = 0x9a00 + i;
	kr = me_make(first, size, 1, ends, prots, &entry);
	if (kr == KERN_SUCCESS)
		kr = me_map(mach_task_self(), entry, 0, size, RW, RW, &second);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [9] urmach_make_memory_entry() or vm_map() of "
		       "it failed (%d) — WRONG\n", kr);
		me_release(&entry);
		(void) vm_deallocate(mach_task_self(), first, size);
		return 0;
	}

	for (i = 0; i < 3; i++)
		if (*me_word(second, i) == (unsigned long long) (0x9a00 + i))
			read++;
	*me_word(second, 1) = 0x9b01;
	*me_word(first, 2) = 0x9c02;
	if (*me_word(first, 1) == 0x9b01 && *me_word(second, 2) == 0x9c02)
		both = 1;
	(void) vm_deallocate(mach_task_self(), first, size);
	if (*me_word(second, 0) == 0x9a00 && *me_word(second, 1) == 0x9b01 &&
	    *me_word(second, 2) == 0x9c02)
		kept = 1;

	(void) vm_deallocate(mach_task_self(), second, size);
	me_release(&entry);

	if (read != 3 || !both || !kept) {
		printf("cow_test: [9] an entry mapped again read %d of 3 pages "
		       "the first mapping wrote, the two %s each other's writes, "
		       "and the pages %s the first mapping — WRONG\n", read,
		       /* not judged here (#839) */
		       both ? "saw" : "did NOT see",
		       kept ? "outlived" : "did NOT outlive");
		return 0;
	}
	printf("cow_test: [9] three pages made into an entry and mapped again: "
	       "the second mapping read the first one's words, each saw the "
	       "other's writes, and the pages outlived the first mapping — PASS "
	       "(#911)\n");
	return 1;
}

/*
 * Arm ten: the segments hold.  Four pages cut into four segments, read-only
 * and read-write in turn, mapped asking for read-write throughout: every page
 * must come out with its segment's protection as both its current and its
 * maximum, and a read-only page must refuse vm_protect() to write.  The control
 * is the read-write page beside it, which takes a protect down and back up and
 * a write the maker sees.  And a mapping asking for less than a segment allows
 * gets less.
 */
static int
entry_segments_hold(void)
{
	vm_size_t	size = ME_PAGES * vm_page_size;
	vm_size_t	ends[ME_PAGES];
	vm_prot_t	prots[ME_PAGES] = {
		VM_PROT_READ, RW, VM_PROT_READ, RW
	};
	vm_address_t	maker = 0, mapped = 0, narrow = 0;
	mach_port_t	entry = MACH_PORT_NULL;
	vm_prot_t	cur, max;
	kern_return_t	kr, refused, lowered = KERN_FAILURE;
	int		i, right = 0, control = 0, less = 0;

	for (i = 0; i < ME_PAGES; i++)
		ends[i] = (vm_size_t) (i + 1) * vm_page_size;
	kr = vm_allocate(mach_task_self(), &maker, size, TRUE);
	if (kr == KERN_SUCCESS)
		kr = me_make(maker, size, ME_PAGES, ends, prots, &entry);
	if (kr == KERN_SUCCESS)
		kr = me_map(mach_task_self(), entry, 0, size, RW, RW, &mapped);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [10] vm_allocate(), urmach_make_memory_entry() "
		       "or vm_map() failed (%d) — WRONG\n", kr);
		me_release(&entry);
		if (maker != 0)
			(void) vm_deallocate(mach_task_self(), maker, size);
		return 0;
	}

	for (i = 0; i < ME_PAGES; i++) {
		kr = me_protections(mach_task_self(),
				    mapped + (vm_offset_t) i * vm_page_size,
				    &cur, &max);
		if (kr != KERN_SUCCESS)
			printf("cow_test: [10] vm_region() of page %d failed (%d)"
			       " — WRONG\n", i, kr);
		else if (cur != prots[i] || max != prots[i])
			printf("cow_test: [10] page %d is mapped %d, at most %d, "
			       "and its segment allows %d — WRONG\n", i, cur, max,
			       prots[i]);
		else
			right++;
	}

	refused = vm_protect(mach_task_self(), mapped, vm_page_size, FALSE, RW);

	kr = vm_protect(mach_task_self(), mapped + vm_page_size, vm_page_size,
			FALSE, VM_PROT_READ);
	if (kr == KERN_SUCCESS)
		kr = vm_protect(mach_task_self(), mapped + vm_page_size,
				vm_page_size, FALSE, RW);
	if (kr == KERN_SUCCESS) {
		*me_word(mapped, 1) = 0xa101;
		control = (*me_word(maker, 1) == 0xa101);
	}

	kr = me_map(mach_task_self(), entry, 0, size, VM_PROT_READ,
		    VM_PROT_READ, &narrow);
	if (kr == KERN_SUCCESS) {
		lowered = me_protections(mach_task_self(),
					 narrow + vm_page_size, &cur, &max);
		less = (lowered == KERN_SUCCESS && max == VM_PROT_READ);
		(void) vm_deallocate(mach_task_self(), narrow, size);
	}

	(void) vm_deallocate(mach_task_self(), mapped, size);
	(void) vm_deallocate(mach_task_self(), maker, size);
	me_release(&entry);

	if (!control) {
		printf("cow_test: [10] CONTROL FAILED: the read-write page did "
		       "not take a protect down and back up and a write the "
		       "maker sees\n");
		return 0;
	}
	if (right != ME_PAGES || refused != KERN_PROTECTION_FAILURE || !less) {
		printf("cow_test: [10] %d of %d pages had their segment's "
		       "protection, a read-only page asked to write was answered "
		       "%d (KERN_PROTECTION_FAILURE is %d), and a mapping asking "
		       "for read only got %s — WRONG\n", right, ME_PAGES, refused,
		       KERN_PROTECTION_FAILURE,
		       less ? "it" : "more");
		return 0;
	}
	printf("cow_test: [10] four segments, read-only and read-write in turn: "
	       "each page mapped with its segment's protection at most, a "
	       "read-only one not made writable, and less when less is asked "
	       "— PASS (#911)\n");
	return 1;
}

/*
 * One answer of arm eleven: `got' must be `want'.  An entry made where one
 * should have been refused is let go, so that it does not hold pages.
 */
static int
me_answer(const char *what, kern_return_t got, kern_return_t want,
	  mach_port_t *entry)
{
	me_release(entry);
	if (got == want)
		return 1;
	printf("cow_test: [11] %s: answered %d, not %d — WRONG\n", what, got,
	       want);
	return 0;
}

/*
 * Arm eleven: what an entry refuses.  Ten requests to make one that must each
 * be refused, and three mappings of a good one that must be: the answers are
 * named, so a kernel that let one through says which.  The control is a fourth
 * mapping of the good one that asks for something it may have and gets it, as
 * arm nine's request got its entry.
 */
static int
entry_refusals(void)
{
	vm_size_t	page = vm_page_size;
	vm_address_t	region = 0, readonly = 0, hole = 0, at = 0;
	vm_size_t	ends[URMACH_MEMORY_ENTRY_SEGMENTS_MAX + 1];
	vm_prot_t	prots[URMACH_MEMORY_ENTRY_SEGMENTS_MAX + 1];
	mach_port_t	entry = MACH_PORT_NULL, good = MACH_PORT_NULL;
	kern_return_t	kr;
	int		i, right = 0, asked = 0, control = 0;

	for (i = 0; i <= URMACH_MEMORY_ENTRY_SEGMENTS_MAX; i++) {
		ends[i] = (vm_size_t) (i + 1) * page;
		prots[i] = RW;
	}
	kr = vm_allocate(mach_task_self(), &region, 2 * page, TRUE);
	if (kr == KERN_SUCCESS)
		kr = vm_allocate(mach_task_self(), &readonly, page, TRUE);
	if (kr == KERN_SUCCESS)
		kr = vm_protect(mach_task_self(), readonly, page, TRUE,
				VM_PROT_READ);
	if (kr == KERN_SUCCESS)
		kr = vm_allocate(mach_task_self(), &hole, 2 * page, TRUE);
	if (kr == KERN_SUCCESS)
		kr = vm_deallocate(mach_task_self(), hole + page, page);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [11] the regions to ask about could not be "
		       "made (%d) — WRONG\n", kr);
		return 0;
	}

	asked++;
	right += me_answer("a segment allowing write over a mapping that is "
			   "read-only at most",
			   me_make(readonly, page, 1, ends, prots, &entry),
			   KERN_PROTECTION_FAILURE, &entry);
	asked++;
	right += me_answer("no segment",
			   me_make(region, 2 * page, 0, ends, prots, &entry),
			   KERN_INVALID_ARGUMENT, &entry);
	asked++;
	right += me_answer("one segment more than an entry holds",
			   me_make(region, ends[URMACH_MEMORY_ENTRY_SEGMENTS_MAX],
				   URMACH_MEMORY_ENTRY_SEGMENTS_MAX + 1, ends,
				   prots, &entry),
			   KERN_INVALID_ARGUMENT, &entry);
	{
		vm_size_t	down[2] = { 2 * page, page };
		vm_size_t	shortfall[1] = { page };
		vm_size_t	ragged[2] = { 100, 2 * page };
		vm_prot_t	strange[1] = { VM_PROT_ALL + 1 };

		asked++;
		right += me_answer("segment ends going down",
				   me_make(region, 2 * page, 2, down, prots,
					   &entry),
				   KERN_INVALID_ARGUMENT, &entry);
		asked++;
		right += me_answer("segments ending short of the range",
				   me_make(region, 2 * page, 1, shortfall,
					   prots, &entry),
				   KERN_INVALID_ARGUMENT, &entry);
		asked++;
		right += me_answer("a segment ending inside a page",
				   me_make(region, 2 * page, 2, ragged, prots,
					   &entry),
				   KERN_INVALID_ARGUMENT, &entry);
		asked++;
		right += me_answer("a protection that is no set of VM_PROT_ bits",
				   me_make(region, page, 1, ends, strange,
					   &entry),
				   KERN_INVALID_ARGUMENT, &entry);
	}
	asked++;
	right += me_answer("an address inside a page",
			   me_make(region + 8, page, 1, ends, prots, &entry),
			   KERN_INVALID_ARGUMENT, &entry);
	asked++;
	right += me_answer("no range",
			   me_make(region, 0, 1, ends, prots, &entry),
			   KERN_INVALID_ARGUMENT, &entry);
	asked++;
	right += me_answer("a range with an unmapped page in it",
			   me_make(hole, 2 * page, 1, &ends[1], prots, &entry),
			   KERN_INVALID_ADDRESS, &entry);

	kr = me_make(region, 2 * page, 1, &ends[1], prots, &good);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [11] the good entry was refused (%d) — WRONG\n",
		       kr);
	} else {
		at = 0;
		asked++;
		right += me_answer("a mapping asking for a copy",
				   vm_map(mach_task_self(), &at, page, 0, TRUE,
					  good, 0, TRUE, RW, RW,
					  VM_INHERIT_DEFAULT),
				   KERN_INVALID_ARGUMENT, &entry);
		asked++;
		right += me_answer("a mapping running past the entry",
				   me_map(mach_task_self(), good, page,
					  2 * page, RW, RW, &at),
				   KERN_INVALID_ARGUMENT, &entry);
		asked++;
		right += me_answer("a mapping from inside a page",
				   me_map(mach_task_self(), good, 8, page, RW,
					  RW, &at),
				   KERN_INVALID_ARGUMENT, &entry);
		kr = me_map(mach_task_self(), good, page, page, RW, RW, &at);
		if (kr == KERN_SUCCESS) {
			*me_word(region, 1) = 0xb111;
			control = (*me_word(at, 0) == 0xb111);
			(void) vm_deallocate(mach_task_self(), at, page);
		}
		me_release(&good);
	}

	(void) vm_deallocate(mach_task_self(), region, 2 * page);
	(void) vm_deallocate(mach_task_self(), readonly, page);
	(void) vm_deallocate(mach_task_self(), hole, page);

	if (!control) {
		printf("cow_test: [11] CONTROL FAILED: the good entry's second "
		       "page, mapped alone, did not show the maker's write\n");
		return 0;
	}
	if (right != asked)
		return 0;
	printf("cow_test: [11] %d requests an entry must refuse were refused "
	       "with the answer each one calls for, and the good entry's second "
	       "page, mapped alone, shows the maker's write — PASS (#911)\n",
	       asked);
	return 1;
}

/* How many elements the zone `name' has out; 0 where it cannot be read. */
static int
me_zone(const char *name, int *count)
{
	zone_name_t		*names = 0;
	zone_info_t		*info = 0;
	mach_msg_type_number_t	n = 0, m = 0, i;
	int			found = 0;
	const char		*a, *b;

	if (host_zone_info(mach_host_self(), &names, &n, &info, &m) !=
	    KERN_SUCCESS)
		return 0;
	for (i = 0; i < n && i < m; i++) {
		a = names[i].zn_name;
		b = name;
		while (*a != '\0' && *a == *b) {
			a++;
			b++;
		}
		if (*a == *b) {
			*count = info[i].zi_count;
			found = 1;
		}
	}
	(void) vm_deallocate(mach_task_self(), (vm_address_t) names,
			     n * sizeof *names);
	(void) vm_deallocate(mach_task_self(), (vm_address_t) info,
			     m * sizeof *info);
	return found;
}

/*
 * Arm twelve: an entry ends with its last send right.  ME_ROUNDS entries made
 * and their ports let go one by one must leave the zone where it was, give or
 * take what the magazines hide.  The control is the same number kept: the
 * count must rise by more than the threshold while they are held -- or the
 * instrument could not see a leak -- and come back down when they go.
 */
static int
entry_ends_with_its_port(void)
{
	static mach_port_t	kept[ME_ROUNDS];
	vm_address_t		region = 0;
	vm_size_t		ends[1];
	vm_prot_t		prots[1] = { RW };
	int			before, made, held, after;
	int			i, failed = 0;
	kern_return_t		kr;

	ends[0] = vm_page_size;
	if (!me_zone("memory entries", &before)) {
		printf("cow_test: [12] no zone \"memory entries\" in "
		       "host_zone_info() — WRONG\n");
		return 0;
	}
	kr = vm_allocate(mach_task_self(), &region, vm_page_size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: [12] vm_allocate failed (%d) — WRONG\n", kr);
		return 0;
	}
	for (i = 0; i < ME_ROUNDS; i++) {
		mach_port_t	entry;

		if (me_make(region, vm_page_size, 1, ends, prots, &entry) !=
		    KERN_SUCCESS)
			failed++;
		me_release(&entry);
	}
	(void) me_zone("memory entries", &made);
	for (i = 0; i < ME_ROUNDS; i++)
		if (me_make(region, vm_page_size, 1, ends, prots, &kept[i]) !=
		    KERN_SUCCESS)
			failed++;
	(void) me_zone("memory entries", &held);
	for (i = 0; i < ME_ROUNDS; i++)
		me_release(&kept[i]);
	(void) me_zone("memory entries", &after);
	(void) vm_deallocate(mach_task_self(), region, vm_page_size);

	if (failed != 0) {
		printf("cow_test: [12] %d of %d entries could not be made — "
		       "WRONG\n", failed, 2 * ME_ROUNDS);
		return 0;
	}
	if (held - made < ME_GREW) {
		printf("cow_test: [12] CONTROL FAILED: %d entries held moved the "
		       "zone by %d, under %d, so a leak would not show\n",
		       ME_ROUNDS, held - made, ME_GREW);
		return 0;
	}
	if (made - before >= ME_GREW || after - made >= ME_GREW) {
		printf("cow_test: [12] %d entries whose ports went one by one "
		       "moved the zone by %d, and %d more held and let go left "
		       "it %d above where they found it — WRONG, entries outlive "
		       "their ports\n", ME_ROUNDS, made - before, ME_ROUNDS,
		       after - made);
		return 0;
	}
	printf("cow_test: [12] %d entries whose ports went one by one moved the "
	       "zone by %d; %d held moved it by %d and, let go, left it %d from "
	       "there — PASS (#911)\n", ME_ROUNDS, made - before, ME_ROUNDS,
	       held - made, after - made);
	return 1;
}

/*
 * Arm thirteen: another task maps the entry.  A child with none of this
 * task's memory maps it; what the maker writes the child's mapping holds, what
 * is written into the child's mapping the maker sees, and the read-only
 * segment holds there too: a vm_write() into it is refused.
 *
 * ⚠️ Refused with KERN_INVALID_ADDRESS, not KERN_PROTECTION_FAILURE.  Eight
 * bytes travel as a kernel buffer, which vm_map_copy_overwrite() puts in place
 * with a copyout into the child's map, and a copyout that faults on a
 * read-only page answers KERN_INVALID_ADDRESS.  The same eight bytes into the
 * read-write segment beside it, the same way, are the control.
 */
static int
entry_in_another_task(void)
{
	vm_size_t	size = 2 * vm_page_size;
	vm_size_t	ends[2];
	vm_prot_t	prots[2] = { RW, VM_PROT_READ };
	vm_address_t	maker = 0, at = 0;
	mach_port_t	entry = MACH_PORT_NULL, kid = MACH_PORT_NULL;
	unsigned long long word;
	vm_size_t	got = 0;
	vm_prot_t	cur = VM_PROT_NONE, max = VM_PROT_NONE;
	kern_return_t	kr, refused = KERN_SUCCESS;
	int		seen = 0, back = 0;

	ends[0] = vm_page_size;
	ends[1] = size;
	kr = vm_allocate(mach_task_self(), &maker, size, TRUE);
	if (kr == KERN_SUCCESS)
		kr = me_make(maker, size, 2, ends, prots, &entry);
	if (kr == KERN_SUCCESS)
		kr = task_create(mach_task_self(), (ledger_port_array_t) 0, 0,
				 FALSE, &kid);
	if (kr == KERN_SUCCESS)
		kr = me_map(kid, entry, 0, size, RW, RW, &at);
	if (kr == KERN_SUCCESS) {
		*me_word(maker, 0) = 0xd100;
		*me_word(maker, 1) = 0xd101;
		kr = vm_read_overwrite(kid, at, size, (vm_address_t) mirror,
				       &got);
	}
	if (kr == KERN_SUCCESS) {
		seen = (*(unsigned long long *) mirror == 0xd100 &&
			*(unsigned long long *) (mirror + vm_page_size) ==
			0xd101);
		word = 0xd200;
		kr = vm_write(kid, at, (vm_offset_t) &word, sizeof word);
		back = (kr == KERN_SUCCESS && *me_word(maker, 0) == 0xd200);
		refused = vm_write(kid, at + vm_page_size, (vm_offset_t) &word,
				   sizeof word);
		kr = me_protections(kid, at + vm_page_size, &cur, &max);
	}
	if (kr != KERN_SUCCESS)
		printf("cow_test: [13] the child, its mapping of the entry or a "
		       "read of it failed (%d) — WRONG\n", kr);

	if (kid != MACH_PORT_NULL) {
		(void) task_terminate(kid);
		(void) mach_port_deallocate(mach_task_self(), kid);
	}
	me_release(&entry);
	if (maker != 0)
		(void) vm_deallocate(mach_task_self(), maker, size);
	if (kr != KERN_SUCCESS)
		return 0;

	if (!seen || !back || refused == KERN_SUCCESS ||
	    max != VM_PROT_READ) {
		printf("cow_test: [13] in another task the entry's mapping "
		       "%s the maker's writes, the maker %s one written into it, "
		       "a write into its read-only segment was answered %d, and "
		       "that segment is mapped at most %d — WRONG\n",
		       /* not judged here (#839) */
		       seen ? "held" : "did NOT hold",
		       back ? "saw" : "did NOT see", refused, max);
		return 0;
	}
	printf("cow_test: [13] a child with none of this task's memory maps the "
	       "entry: each side sees the other's writes, and its read-only "
	       "segment refuses one (%d) — PASS (#911)\n", refused);
	return 1;
}

/*
 * Arm fourteen: a fork does not end the sharing.  The maker's pages and the
 * entry's mapping of them are both copied into a child by a fork, as anything
 * is by default.  After it, this task's two mappings must still be one set of
 * pages -- a write through either shows in the other -- and the child's copy
 * must still hold what was there before the fork.  An object shared through an
 * entry has its copies made by the delayed strategy; the symmetric one would
 * mark each mapping to be copied on its next write, and the first write
 * through the entry's mapping would give it pages of its own.
 */
static int
entry_survives_fork(void)
{
	vm_size_t	size = 2 * vm_page_size;
	vm_size_t	ends[1];
	vm_prot_t	prots[1] = { RW };
	vm_address_t	maker = 0, mapped = 0;
	mach_port_t	entry = MACH_PORT_NULL, kid = MACH_PORT_NULL;
	vm_size_t	got = 0;
	kern_return_t	kr;
	int		shared = 0, copied = 0;

	ends[0] = size;
	kr = vm_allocate(mach_task_self(), &maker, size, TRUE);
	if (kr == KERN_SUCCESS)
		kr = me_make(maker, size, 1, ends, prots, &entry);
	if (kr == KERN_SUCCESS)
		kr = me_map(mach_task_self(), entry, 0, size, RW, RW, &mapped);
	if (kr == KERN_SUCCESS) {
		*me_word(maker, 0) = 0xe000;
		*me_word(maker, 1) = 0xe001;
		kr = task_create(mach_task_self(), (ledger_port_array_t) 0, 0,
				 TRUE, &kid);
	}
	if (kr == KERN_SUCCESS) {
		*me_word(mapped, 0) = 0xf000;
		*me_word(maker, 1) = 0xf001;
		shared = (*me_word(maker, 0) == 0xf000 &&
			  *me_word(mapped, 1) == 0xf001);
		kr = vm_read_overwrite(kid, mapped, size, (vm_address_t) mirror,
				       &got);
	}
	if (kr == KERN_SUCCESS)
		copied = (*(unsigned long long *) mirror == 0xe000 &&
			  *(unsigned long long *) (mirror + vm_page_size) ==
			  0xe001);
	else
		printf("cow_test: [14] the entry, its mapping, the fork or the "
		       "read of the child failed (%d) — WRONG\n", kr);

	if (kid != MACH_PORT_NULL) {
		(void) task_terminate(kid);
		(void) mach_port_deallocate(mach_task_self(), kid);
	}
	if (mapped != 0)
		(void) vm_deallocate(mach_task_self(), mapped, size);
	if (maker != 0)
		(void) vm_deallocate(mach_task_self(), maker, size);
	me_release(&entry);
	if (kr != KERN_SUCCESS)
		return 0;

	if (!shared || !copied) {
		printf("cow_test: [14] after a fork this task's two mappings of "
		       "the entry %s each other's writes and the child's copy %s "
		       "what was there before — WRONG\n",
		       /* not judged here (#839) */
		       shared ? "saw" : "did NOT see",
		       copied ? "held" : "did NOT hold");
		return 0;
	}
	printf("cow_test: [14] after a fork the maker's mapping and the entry's "
	       "still see each other's writes, and the child's copy holds what "
	       "was there before the fork — PASS (#911)\n");
	return 1;
}

/*
 * Everything between the allocation and the verdict.  Split out so that a
 * failure part-way can return a count rather than jump, and so that the child
 * task is terminated on every path by the one caller that owns it.
 */
static int
run_the_arms(void)
{
	word_t		p;
	kern_return_t	kr;
	unsigned long long t0, t1;
	int		i;
	int		inherited = 1;
	int		copied = 1;
	int		control = 1;
	int		passed = 0;

	/*
	 * ── Setup ────────────────────────────────────────────────────────
	 *
	 * Both regions are written before the fork, and that is not tidiness:
	 * a page that has never been touched is not resident, so a parent that
	 * forked without touching them would take an ordinary not-resident
	 * fault on the first store afterwards rather than the protection fault
	 * copy-on-write is made of.  Arm four would then be timing the wrong
	 * fault, and would not say so.
	 */
	cow_size = (vm_size_t) COW_PAGES * vm_page_size;
	cow_region = 0;
	kr = vm_allocate(mach_task_self(), &cow_region, cow_size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: vm_allocate of the copied region failed (%d)"
		       " — WRONG\n", kr);
		return 0;
	}

	share_region = 0;
	kr = vm_allocate(mach_task_self(), &share_region, vm_page_size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: vm_allocate of the shared region failed (%d)"
		       " — WRONG\n", kr);
		return 0;
	}

	for (i = 0; i < COW_PAGES; i++) {
		*head_of(cow_region, i) = PAT_A(i);
		*tail_of(cow_region, i) = TAIL(PAT_A(i));
	}
	*head_of(share_region, 0) = SHARE_A;
	*tail_of(share_region, 0) = TAIL(SHARE_A);

	/*
	 * The control has to be asked for.  VM_INHERIT_DEFAULT is
	 * VM_INHERIT_COPY, so a region that says nothing is a copied one --
	 * which means the sharing arm is the one that needs a call, and a test
	 * that forgot it would have two copied regions and a control that
	 * agreed with the subject for the wrong reason.
	 */
	kr = vm_inherit(mach_task_self(), share_region, vm_page_size,
			VM_INHERIT_SHARE);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: vm_inherit(SHARE) failed (%d) — WRONG\n", kr);
		return 0;
	}

	/*
	 * ── The fork ─────────────────────────────────────────────────────
	 */
	kr = task_create(mach_task_self(), (ledger_port_array_t) 0, 0,
			 TRUE, &child);
	if (kr != KERN_SUCCESS) {
		printf("cow_test: task_create(inherit_memory) failed (%d)"
		       " — WRONG\n", kr);
		return 0;
	}
	printf("cow_test: forked a task with inherit_memory, child port 0x%x\n",
	       (unsigned) child);

	/*
	 * ── Arm one: the child got the memory ────────────────────────────
	 *
	 * First, because the two arms after it are unreadable without it: a
	 * child whose region is absent or empty would satisfy arm two by
	 * having nothing to change, and would satisfy it for a reason that has
	 * nothing to do with copy-on-write.
	 */
	if (!read_child(cow_region, cow_size))
		return passed;

	for (i = 0; i < COW_PAGES; i++) {
		unsigned long long h = mirror_head(i);
		unsigned long long t = mirror_tail(i);

		if (h != PAT_A(i) || t != TAIL(PAT_A(i))) {
			printf("cow_test: [1] child page %d holds 0x%llx/0x%llx,"
			       " the parent wrote 0x%llx/0x%llx — WRONG\n",
			       i, h, t, PAT_A(i), TAIL(PAT_A(i)));
			inherited = 0;
		}
	}
	if (inherited) {
		printf("cow_test: [1] all %d pages arrived in the child with "
		       "their pre-fork contents\n", COW_PAGES);
		passed++;
	}

	/*
	 * ── Arm four's first half: the parent writes, and it is timed ────
	 *
	 * Done here rather than after arm two because the write IS what arm two
	 * asks about.  The timing is a second reading of the same event, not a
	 * second event.
	 */
	for (i = 0; i < COW_PAGES; i++) {
		p = head_of(cow_region, i);
		t0 = cycles();
		*p = PAT_B(i);
		t1 = cycles();
		fault_cycles[i] = t1 - t0;
		*tail_of(cow_region, i) = TAIL(PAT_B(i));
	}

	*head_of(share_region, 0) = SHARE_B;
	*tail_of(share_region, 0) = TAIL(SHARE_B);

	/*
	 * And the parent must see its own writes.  This looks too obvious to
	 * check and is not: a copy-on-write fault that resolved by mapping the
	 * ORIGINAL page read-write would leave the parent seeing its new value
	 * as well, and every other arm here would still pass.  What that
	 * kernel would have broken is the child, and arm two is where it shows.
	 */
	for (i = 0; i < COW_PAGES; i++) {
		if (*head_of(cow_region, i) != PAT_B(i)) {
			printf("cow_test: [2] the parent wrote 0x%llx to page %d"
			       " and reads 0x%llx back — WRONG\n",
			       PAT_B(i), i,
			       (unsigned long long) *head_of(cow_region, i));
			copied = 0;
		}
	}

	/*
	 * ── Arm three: the control, and it comes before arm two's verdict ─
	 *
	 * The shared page must now show the parent's new value in the child.
	 *
	 * 🔑 This is the arm that makes arm two mean anything.  Arm two is a
	 * proof by absence -- the child did NOT change -- and an absence is
	 * only evidence if the observation could have seen a presence.  A
	 * vm_read_overwrite that returned the pre-fork contents of everything,
	 * or that read the parent's own objects rather than the child's map,
	 * would satisfy arm two perfectly while proving nothing at all.  So the
	 * instrument is asked, on the same boot and through the same call, for
	 * a page where the answer must be different.
	 */
	if (!read_child(share_region, vm_page_size))
		return passed;

	if (mirror_head(0) != SHARE_B || mirror_tail(0) != TAIL(SHARE_B)) {
		printf("cow_test: [3] CONTROL FAILED: the shared page reads "
		       "0x%llx/0x%llx in the child, the parent wrote "
		       "0x%llx/0x%llx\n",
		       mirror_head(0), mirror_tail(0),
		       (unsigned long long) SHARE_B, TAIL(SHARE_B));
		control = 0;
	} else {
		printf("cow_test: [3] control: the parent's write to a "
		       "VM_INHERIT_SHARE page IS visible in the child\n");
		passed++;
	}

	/*
	 * ── Arm two: the copy ────────────────────────────────────────────
	 */
	if (!read_child(cow_region, cow_size))
		return passed;

	for (i = 0; i < COW_PAGES; i++) {
		unsigned long long h = mirror_head(i);
		unsigned long long t = mirror_tail(i);

		if (h != PAT_A(i) || t != TAIL(PAT_A(i))) {
			printf("cow_test: [2] child page %d became 0x%llx/0x%llx"
			       " when the parent wrote — WRONG, the write "
			       "reached the child\n", i, h, t);
			copied = 0;
		}
	}

	if (!control)
		printf("cow_test: [2] NOT ASKED — the control failed, so "
		       "\"the child did not change\" is not evidence of a "
		       "copy\n");
	else if (copied) {
		printf("cow_test: [2] the parent wrote every page and the "
		       "child kept all %d — the copy happened\n", COW_PAGES);
		passed++;
	}

	/*
	 * ── Arm four: what the copy cost ─────────────────────────────────
	 *
	 * The comparison that decides whether copy-on-write is worth having is
	 * not "fault versus store".  It is "fault versus copying the page you
	 * were going to copy anyway": eager copy pays one page copy per page,
	 * copy-on-write pays one fault PLUS that same page copy, for the pages
	 * that get written.  So copy-on-write wins only while the fraction of
	 * pages written stays under copy/(fault+copy), and that fraction is
	 * what this arm prints.
	 *
	 * The copy is timed here in ring 3 over memory this task owns, which is
	 * not the kernel's page copy through the direct map.  It is the right
	 * order of magnitude and it is honest about being a floor: the kernel's
	 * is not faster.
	 */
	copy_cycles = measure_page_copy();

	print_cycles_row("cow_test: [4] copy-on-write fault, cycles per page:",
			 fault_cycles, COW_PAGES);

	if (copy_cycles) {
		unsigned long long f = 0;
		unsigned long long breakeven;

		unsigned long long sorted[COW_PAGES];
		int j, k;

		/*
		 * The first page is dropped, and it is named rather than
		 * quietly excluded: it carries whatever this task pays once --
		 * the first shadow object, the first walk of a chain nothing
		 * has cached.  Seven and not eight, and the eight are printed
		 * above so the drop can be checked.
		 *
		 * 🔑 MEDIAN of the seven, not their mean, and the difference is
		 * not pedantry.  This number gets compared between builds to
		 * judge changes worth a few percent, and a mean of seven is
		 * dragged by one sample: a single page that took forty thousand
		 * cycles because the host descheduled the guest moves it by
		 * five thousand, which is the size of the whole quantity being
		 * measured.  The mean reported a 45% regression that repeated
		 * sampling could not find.
		 */
		for (j = 1; j < COW_PAGES; j++)
			sorted[j - 1] = fault_cycles[j];

		for (j = 1; j < COW_PAGES - 1; j++) {
			unsigned long long v = sorted[j];

			for (k = j - 1; k >= 0 && sorted[k] > v; k--)
				sorted[k + 1] = sorted[k];
			sorted[k + 1] = v;
		}

		f = sorted[(COW_PAGES - 1) / 2];

		breakeven = (copy_cycles * 100) / (f + copy_cycles);

		printf("cow_test: [4] fault %llu cycles/page (median of 7, first dropped), "
		       "page copy %llu — copy-on-write is the cheaper choice "
		       "only while under %llu%% of the pages get written\n",
		       f, copy_cycles, breakeven);
	}

	/*
	 * ⚠️ Arm five has no verdict and is not counted.  It answers "how much"
	 * and not "is it right", and a measurement given a pass/fail would need
	 * a threshold that nothing here is entitled to choose.  It is last
	 * because it leaves six terminated tasks behind it.  Arm six, after it,
	 * has none either; arms seven and eight do, and are counted, and so do
	 * nine to fourteen, on memory entries (#911).
	 */
	measure_chain_depth();
	passed += ask_the_fault_count();
	passed += reprotect_keeps_copy();
	passed += entry_shares();
	passed += entry_segments_hold();
	passed += entry_refusals();
	passed += entry_ends_with_its_port();
	passed += entry_in_another_task();
	passed += entry_survives_fork();

	return passed;
}

int
main(int argc, char **argv)
{
	int		passed, arms;

	(void) argc;
	(void) argv;

	printf("cow_test: started (#407)\n");

	/*
	 * The mirror is a fixed array and vm_page_size is a runtime value, so
	 * the relation between them is checked rather than assumed.  A page
	 * larger than MIRROR_PAGE_MAX would be written past the end of it, and
	 * the first symptom would be somewhere else entirely.
	 */
	if (vm_page_size > MIRROR_PAGE_MAX) {
		printf("cow_test: vm_page_size is %lu and this test's mirror "
		       "holds %d — NOT ASKED\n",
		       (unsigned long) vm_page_size, MIRROR_PAGE_MAX);
		passed = 0;
		arms = 0;		/* #1106: and 0 of 0, not of 11 */
	} else {
		passed = run_the_arms();
		arms = 11;
	}

	if (child != MACH_PORT_NULL)
		(void) task_terminate(child);

	printf("cow_test: %d of %d arms passed%s\n", passed, arms,
	       passed == arms ? "" : " -- WRONG");

	/*
	 * 🔴 IT ENDS -- see the note at the end of fault_test's main for why
	 * the reason that used to be here was never true (#513).
	 *
	 * 🔑 And ending is worth more HERE than anywhere else in the bundle.
	 * The old park was chosen so this task would not burn a processor,
	 * "because a task that ends its life burning a processor would change
	 * every measurement taken after it on this boot" -- and a task that
	 * ends its life ASLEEP still holds its address space, which for the
	 * copy-on-write test is the mirror plus everything the arms faulted
	 * into being.  This program runs last precisely so the measurements
	 * come before it; leaving its map behind was the same argument left
	 * half finished.
	 *
	 * This program is single-threaded, so it is the last thread and the
	 * task goes with it.
	 */
	return passed == arms ? 0 : 1;
}
