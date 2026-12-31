/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * x86-64 boot: first C running in long mode (#406, MD contract 1/6).
 *
 * boot.S enters long mode, jumps to the higher-half virtual address, sets a
 * kernel stack, and calls here.  This file is the first machine-dependent C
 * of the x86-64 port — compiled -mcmodel=kernel so its absolute references
 * resolve into the top-2 GiB higher-half where the image is linked.
 *
 * It installs the definitive machine state that the boot GDT (a bare
 * transitional table at a low physical address) only stood in for:
 *   - a 64-bit GDT living at the kernel's own high address;
 *   - a TSS with RSP0 (the stack a ring-3 -> ring-0 transition lands on) and
 *     IST1 (an unconditional stack for a chosen vector, e.g. #DF later);
 *   - TR loaded to point at that TSS.
 *
 * Then it announces that the contract is met and halts.  The trap/interrupt
 * wiring that actually consults RSP0/IST is a later MD contract (#428 DDB,
 * the IDT); this establishes the structures they will use.
 */

#include <stdint.h>

#include <mach/message.h>

#include <boot/multiboot2.h>
#include <cpu/acpi.h>
#include <cpu/pci_cfg.h>
#include <cpu/pci_msix.h>
#include <cpu/pci_msi.h>	/* #977: a message without a table */
#include <cpu/pci_tree.h>	/* #610: whose id a request carries */
#include <cpu/pci_acs.h>	/* #1181: and which reach an engine */
#include "pci_bar.h"		/* #457: the decode, in the kernel too */	/* #457: a device's own MSI-X table */
#include <device/device_machdep.h>
#include <device/pci.h>		/* #457: the capability list */	/* #457: claim a line as a driver does */
#include <cpu/desc.h>
#include <cpu/iommu.h>		/* #432: what polices DMA, if anything */
#include <cpu/iommu_group.h>	/* #1179: and what it cannot tell apart */
#include <cpu/ioapic.h>
#include <ddb/cons.h>
#include <ddb/fbcons.h>
#include <ddb/ddb.h>
#include <ddb/ksym.h>
#include <cpu/ipi.h>
#include <cpu/lapic.h>
#include <cpu/percpu.h>
#include <cpu/pic.h>
#include <cpu/smp.h>
#include <kern/cpu_number.h>	/* #663: per-processor tables by number */
#include <cpu/spl.h>
#include <cpu/regs.h>
#include <cpu/reset.h>		/* #373 */
#include <ddb/ramoops.h>	/* #373 */
#include <kern/klog.h>		/* #915: klog_early_putc */
#include <cpu/tss.h>
#include <pmap/bootmem.h>
#include <pmap/direct.h>
#include <pmap/layout.h>
#include <pmap/map.h>
#include <pmap/pmap.h>
#include <pmap/pte.h>
#include <pmap/pv.h>
#include <pmap/tlb.h>
#include <pmap/walk.h>
#include <trap/entry_test.h>
#include <syscall/probe.h>
#include <syscall/syscall.h>
#include <thread/context.h>
#include <thread/fpu.h>
#include <thread/state.h>
#include <thread/state_test.h>
#include <thread/vector_image.h>
#include <sync/atomic.h>
#include <sync/barrier.h>
#include <sync/lock.h>
#include <time/pit.h>
#include <time/tsc.h>
#include <time/freq_source.h>	/* #508 */
#include <time/pmtimer.h>	/* #508 */
#include <time/hpet.h>		/* #508 */
#include <time/delay.h>		/* #624 */
#include <time/ruler.h>		/* #508 */
#include <time/rulers.h>	/* #508 */
#include <trap/trap.h>

#include <boot/bootarg.h>
#include <time/clock_event.h>	/* #459 */
#include <time/line.h>		/* #593 */
#include <kern/startup.h>	/* setup_main -- the machine-independent kernel */
#include <kern/misc_protos.h>	/* printf */
#include <kern/fault_profile.h>	/* #482: arm the instrument once %gs is real */
#include <kern/host.h>		/* realhost (#648) */
#include <kern/host_statistics.h>	/* vm_stat[] (#648) */
#include <mach/host_info.h>		/* HOST_VM_INFO (#648) */
#include <mach/mach_host_server.h>	/* host_statistics(), as host.c sees it */
#include <time/timebase.h>	/* #318: timebase_start */

#define COM1 0x3F8

/* ------------------------------------------------------------------ */
/*  Minimal polled serial (COM1) — enough to narrate the bring-up.     */
/* ------------------------------------------------------------------ */
static void kputc(char c)
{
	/*
	 * cons_putc(), and no longer a second polled loop of its own (#551).
	 *
	 * The loop that was here waited for the transmitter for ever, like
	 * the one in cons.c; bounding both was the first version, and it
	 * left this one without cons_putc()'s MEMORY of a stuck port, so
	 * that under a transmitter that never emptied the narration paid the
	 * whole bound on every byte -- six milliseconds each under KVM, two
	 * minutes for a boot's worth -- while cons_putc() paid it once.
	 * Measured with scripts/uart-stall.py, which is what found it.
	 *
	 * One writer, one bound, one memory.  Safe from the first byte:
	 * cons.c needs no initialisation, and its statics are zero because
	 * the loader zeroes .bss (multiboot2), not because anything here
	 * ran first.
	 *
	 * #915: and kept for klog until klog_init(), so that a log read from
	 * the ring -- bootlog's, on a machine whose memory a reset clears --
	 * has the boot's own narration.  Nothing after klog_init().
	 */
	cons_putc(c);
	klog_early_putc(c);
}

static void kputs(const char *s)
{
	for (; *s; s++)
		kputc(*s);
}

static void kputhex64(uint64_t v)
{
	kputs("0x");
	for (int i = 60; i >= 0; i -= 4) {
		uint8_t nib = (v >> i) & 0xF;
		kputc(nib < 10 ? '0' + nib : 'a' + (nib - 10));
	}
}

static void kputdec(uint64_t v)
{
	char buf[20];
	int i = 0;

	if (v == 0) {
		kputc('0');
		return;
	}
	while (v > 0) {
		buf[i++] = '0' + (v % 10);
		v /= 10;
	}
	while (i > 0)
		kputc(buf[--i]);
}

/* ------------------------------------------------------------------ */
/*  pte.h against reality                                               */
/* ------------------------------------------------------------------ */
/*
 * Decode the higher-half base with the new index macros and check the
 * answer against the tables we are demonstrably running on: boot.S built
 * this window by hand as PML4[511] -> PDPT[510] -> PD[0].  If the macros
 * agree, they describe the live hardware, not just an intention.
 */
static void pte_selftest(void)
{
	const uint64_t va = 0xffffffff80000000ULL;
	uint64_t l4 = pml4_index(va), l3 = pdpt_index(va);
	uint64_t l2 = pd_index(va),   l1 = pt_index(va);

	kputs("UrMach x86-64: pte decode ");
	kputhex64(va);
	kputs(" -> pml4[");
	kputdec(l4);
	kputs("] pdpt[");
	kputdec(l3);
	kputs("] pd[");
	kputdec(l2);
	kputs("] pt[");
	kputdec(l1);
	kputs(l4 == 511 && l3 == 510 && l2 == 0 && l1 == 0
	      ? "] agrees with the live boot tables\r\n"
	      : "] MISMATCH against the live boot tables — WRONG\r\n");
}

/*
 * pmap_pte_update() on the two words that matter (#604): a live entry gets the
 * bit, and an entry that is gone stays zero.  The second is the state a
 * removal on another processor leaves between a walk and the update; a word
 * that came back non-zero would keep the table under it from ever being
 * collected.
 */
static void pte_update_selftest(void)
{
	pt_entry_t live = INTEL_PTE_VALID | INTEL_PTE_WRITE;
	pt_entry_t gone = 0;

	pmap_pte_update(&live, INTEL_PTE_MOD, 0);
	pmap_pte_update(&gone, INTEL_PTE_MOD, 0);

	kputs("UrMach x86-64: pte update: a live entry reads ");
	kputhex64(live);
	kputs(", a gone one ");
	kputhex64(gone);
	kputs(live == (INTEL_PTE_VALID | INTEL_PTE_WRITE | INTEL_PTE_MOD)
	      && gone == 0
	      ? " -- the gone entry stayed zero\r\n"
	      : " -- WRONG, a gone entry must stay zero or its table is "
		"never collected\r\n");
}

/*
 * layout.h pins its constants with _Static_assert at build time, so the
 * only thing left to establish here is the live fact: that the address we
 * are actually executing from falls inside the region the layout calls the
 * kernel image, and is canonical.
 */
static void layout_selftest(void)
{
	uint64_t here = (uint64_t)(uintptr_t)&layout_selftest;

	kputs("UrMach x86-64: layout image base ");
	kputhex64(KERNEL_IMAGE_BASE);
	kputs(", direct map ");
	kputhex64(DIRECT_MAP_BASE);
	kputs("\r\nUrMach x86-64: running from ");
	kputhex64(here);
	kputs(va_in_kernel_image(here) && va_is_canonical(here)
	      ? ", inside the image region and canonical\r\n"
	      : ", OUTSIDE the image region — WRONG\r\n");
}

/*
 * A witness with a value we can recognise, living in the kernel image's
 * .rodata — so it is loaded, and reachable both at its linked high address
 * and at the physical address the loader put it at.
 */
static const volatile uint32_t phys_witness = 0x5ec0ffee;

/*
 * Prove kernel_va_to_phys() against the machine instead of trusting the
 * arithmetic: read the witness through the kernel image's high mapping, and
 * again through the low identity map that boot.S left in place, at the
 * physical address the macro computes.  Two routes to the same byte — if
 * they agree, the translation is the one the loader actually used.
 */
static void phys_selftest(void)
{
	uint64_t va = (uint64_t)(uintptr_t)&phys_witness;
	uint64_t pa = kernel_va_to_phys(va);
	uint32_t through_image = phys_witness;
	uint32_t through_identity = *(const volatile uint32_t *)(uintptr_t)pa;

	kputs("UrMach x86-64: witness at va ");
	kputhex64(va);
	kputs(" -> pa ");
	kputhex64(pa);
	kputs("\r\nUrMach x86-64: reads ");
	kputhex64(through_image);
	kputs(" via image, ");
	kputhex64(through_identity);
	kputs(through_image == through_identity && through_image == 0x5ec0ffee
	      ? " via identity, agree\r\n"
	      : " via identity, DISAGREE — WRONG\r\n");
}

/*
 * What the machine says about itself.  The page size the direct map can use
 * is a question for the CPU, not an assumption — and long mode had better
 * be reporting itself active, since we are executing in it.
 */
static void cpu_selftest(void)
{
	char vendor[13];
	uint64_t efer = rdmsr(MSR_EFER);

	cpu_vendor(vendor);
	kputs("UrMach x86-64: cpu ");
	kputs(vendor);
	kputs(cpu_has_1gb_pages() ? ", 1 GiB pages available"
				  : ", no 1 GiB pages (2 MiB fallback)");
	kputs(efer & EFER_LMA ? ", long mode active\r\n"
			      : ", EFER.LMA CLEAR — WRONG\r\n");
}

/*
 * Open the boot information GRUB left us and report what memory the machine
 * says it has.  Until now the handoff pointer has only been carried; this is
 * the first thing to read it, and the answer is what the direct map has to
 * be sized against rather than guessed at.
 */
static void memmap_selftest(uint32_t info)
{
	const struct mb2_tag_mmap *mm;
	const uint8_t *p, *end;
	uint64_t top = mb2_top_of_ram(info);
	uint64_t usable = mb2_usable_ram(info);
	unsigned shown = 0;

	mm = (const struct mb2_tag_mmap *)mb2_find_tag(info,
						       MB2_TAG_MEMORY_MAP);
	if (mm == 0) {
		kputs("UrMach x86-64: NO multiboot2 memory map\r\n");
		return;
	}

	p = (const uint8_t *)mm + sizeof(*mm);
	end = (const uint8_t *)mm + mm->size;

	for (; p + mm->entry_size <= end; p += mm->entry_size) {
		const struct mb2_mmap_entry *e;

		e = (const struct mb2_mmap_entry *)p;
		if (e->type != MB2_MEM_AVAILABLE)
			continue;

		kputs("UrMach x86-64:   ram ");
		kputhex64(e->addr);
		kputs(" + ");
		kputdec(e->len / 1024);
		kputs(" KiB\r\n");
		shown++;
	}

	kputs("UrMach x86-64: ");
	kputdec(shown);
	kputs(" usable regions, ");
	kputdec(usable / (1024 * 1024));
	kputs(" MiB total, top of ram ");
	kputhex64(top);
	kputs(top != 0 && usable != 0 ? "\r\n" : " NOTHING — WRONG\r\n");
}

/*
 * What display the loader left us, and whether there is one (#568).
 *
 * 🔴 IT REPORTS BOTH ANSWERS AND CALLS NEITHER OF THEM A FAILURE.  boot.S
 * asks for a framebuffer OPTIONALLY, so a machine that has none boots exactly
 * as it always did; what must not happen is that the difference goes unsaid.
 * A boot that drew nothing because there was nothing to draw on, and a boot
 * that drew nothing because the console is broken, look identical in a log
 * that only mentions the framebuffer when it finds one -- and the second is
 * the one somebody will spend an evening on.
 *
 * ⚠️ Read here, early, and while GRUB's tag list is still identity-mapped and
 * nothing has been placed on top of it.
 */
static void framebuffer_selftest(uint32_t info)
{
	struct mb2_framebuffer fb;

	mb2_framebuffer(info, &fb);

	/*
	 * Kept before it is reported, and kept whether or not there is one:
	 * fbcons_init() runs long after this, once the pmap can map device
	 * memory, and by then GRUB's tag list is nobody's in particular
	 * (#568).
	 */
	fbcons_remember(&fb);

	if (!fb.present) {
		kputs("UrMach x86-64: NO usable framebuffer from the loader");
		if (fb.fb_type == MB2_FB_TYPE_EGA_TEXT)
			/* not judged here (#839) */
			kputs(" — it offered EGA TEXT, which is character"
			      " cells and not pixels");
		kputs(" — this boot's only output is COM1 (#568)\r\n");
		return;
	}

	kputs("UrMach x86-64: framebuffer ");
	kputdec(fb.width);
	kputs("x");
	kputdec(fb.height);
	kputs("x");
	kputdec(fb.bpp);
	kputs(" at ");
	kputhex64(fb.addr);
	kputs(", pitch ");
	kputdec(fb.pitch);
	kputs(" bytes");

	/*
	 * 🔑 And whether the pitch is the width, said EITHER WAY.  A scanline
	 * is free to be padded and firmware often pads it, so a console that
	 * assumed otherwise would draw correctly on the emulator and a
	 * staircase on the machine.  Printed also when it is not padded,
	 * because a note that only appears in one case leaves a reader unable
	 * to tell a check that passed from a check that is not there -- and
	 * this harness has no machine that pads, so the branch that matters
	 * is the one nobody here can see fire.
	 */
	if (fb.pitch != (uint64_t)fb.width * (fb.bpp / 8))
		/* not judged here (#839) */
		kputs(", PADDED — the scanline is longer than the picture");
	else
		kputs(", not padded");
	/*
	 * And the colour layout gpu_server draws by (#499), which is also the
	 * check that it was read from the right byte: see struct mb2_fb_rgb.
	 */
	if (fb.red_size == 0 && fb.green_size == 0 && fb.blue_size == 0) {
		kputs(", colour layout not given");
	} else {
		kputs(", red ");
		kputdec(fb.red_pos);
		kputs("/");
		kputdec(fb.red_size);
		kputs(" green ");
		kputdec(fb.green_pos);
		kputs("/");
		kputdec(fb.green_size);
		kputs(" blue ");
		kputdec(fb.blue_pos);
		kputs("/");
		kputdec(fb.blue_size);
	}
	kputs(" (#568)\r\n");
}

/*
 * Build the direct map, then prove it by reading the witness a third way:
 * not through the image mapping, not through the low identity map, but at
 * DIRECT_MAP_BASE + its physical address.  If that yields the same word,
 * every physical page is now an addition away.
 */
static void direct_map_selftest(uint32_t info)
{
	uint64_t pa = kernel_va_to_phys((uint64_t)(uintptr_t)&phys_witness);
	uint64_t top = mb2_top_of_ram(info);
	uint32_t through_direct;

	direct_map_init(top);

	kputs("UrMach x86-64: direct map at ");
	kputhex64(DIRECT_MAP_BASE);
	kputs(", ");
	kputdec(direct_map_covered / (1024 * 1024));
	kputs(" MiB in ");
	kputdec(direct_map_page_size / (1024 * 1024));
	kputs(" MiB pages, ");
	kputs(direct_map_covered >= top ? "reaches all ram\r\n"
					/* not judged here (#839) */
					: "CLAMPED below top of ram\r\n");

	through_direct = *(const volatile uint32_t *)(uintptr_t)phys_to_direct(pa);

	kputs("UrMach x86-64: witness via direct map ");
	kputhex64(through_direct);
	kputs(through_direct == 0x5ec0ffee
	      ? ", agrees\r\n"
	      : ", DISAGREES — WRONG\r\n");
}

/*
 * Walk the live tables for three addresses whose answers we already know by
 * other means, so the walk is checked rather than merely exercised:
 *
 *   - the witness in the kernel image, whose physical address the
 *     subtraction in kernel_va_to_phys() gives independently;
 *   - its direct-map alias, which must land on the same physical page;
 *   - an address in the kernel heap region, which nothing has mapped, so
 *     the walk has to report failure instead of inventing a number.
 */
static void walk_selftest(void)
{
	uint64_t root = read_cr3() & INTEL_PTE_PFN;
	uint64_t va = (uint64_t)(uintptr_t)&phys_witness;
	uint64_t expect = kernel_va_to_phys(va);
	uint64_t pa = 0, size = 0;
	int ok;

	ok = pmap_resolve(root, va, &pa, &size);
	kputs("UrMach x86-64: walk image ");
	kputhex64(va);
	kputs(" -> ");
	kputhex64(pa);
	kputs(" in ");
	kputdec(size / 1024);
	kputs(" KiB page, ");
	kputs(ok && pa == expect ? "matches the subtraction\r\n"
				 : "DISAGREES with the subtraction — WRONG\r\n");

	ok = pmap_resolve(root, phys_to_direct(expect), &pa, &size);
	kputs("UrMach x86-64: walk direct ");
	kputhex64(phys_to_direct(expect));
	kputs(" -> ");
	kputhex64(pa);
	kputs(" in ");
	kputdec(size / 1024);
	kputs(" KiB page, ");
	kputs(ok && pa == expect ? "same physical page\r\n"
				 : "WRONG physical page\r\n");

	ok = pmap_resolve(root, KERNEL_HEAP_BASE, &pa, &size);
	kputs("UrMach x86-64: walk unmapped ");
	kputhex64(KERNEL_HEAP_BASE);
	kputs(ok ? " -> claims a mapping — WRONG\r\n"
		 : " -> correctly reports no mapping\r\n");
}

/*
 * Three frames from the boot pool, checked for the properties a page table
 * depends on: 4 KiB aligned (the hardware would otherwise read a table from
 * the wrong address), distinct from each other, and actually zero when read
 * back through the direct map.
 */
static void bootmem_selftest(uint32_t info)
{
	uint64_t a, b, c, mark;
	const volatile uint64_t *first;
	int clean = 1;

	/*
	 * Symbols before the allocator, and that order is not cosmetic: the
	 * allocator asks ksym_data_end() what to keep off, so the tables have
	 * to have been found before the first frame is handed out.
	 */
	ddb_init(info);
	/*
	 * #1118: and the boot says -r armed it.  A fault or a Debugger() call
	 * is the only place -r shows, and a boot with neither -- entries 1 and
	 * 15, which exist to give the flag -- passed with it or without: `-rB'
	 * once gave B and silently not r (ddb.c says how).  The merge test
	 * asks this line of those two entries.
	 */
	if (ddb_enabled())
		kputs("UrMach x86-64: the debugger is armed (-r): a fault or a "
		      "Debugger() call stops at its prompt instead of halting "
		      "(#428)\r\n");
	ksym_init(info);

	boot_frame_init(info);
	mark = boot_frame_low_water();

	kputs("UrMach x86-64: frames start above ");
	kputhex64(mark);
	kputs(", ");
	kputdec(boot_frames_total());
	kputs(" available (");
	kputdec(boot_frames_total() * PAGE_SIZE_4K / (1024 * 1024));
	kputs(" MiB)\r\n");

	a = boot_frame_alloc();
	b = boot_frame_alloc();
	c = boot_frame_alloc();

	first = (const volatile uint64_t *)(uintptr_t)phys_to_direct(a);
	for (unsigned i = 0; i < PAGE_SIZE_4K / sizeof(uint64_t); i++)
		if (first[i] != 0)
			clean = 0;

	kputs("UrMach x86-64: boot frames ");
	kputhex64(a);
	kputs(" ");
	kputhex64(b);
	kputs(" ");
	kputhex64(c);
	kputs("\r\nUrMach x86-64: ");
	kputs(a && b && c
	      && ((a | b | c) & (PAGE_SIZE_4K - 1)) == 0
	      && a != b && b != c && a != c
	      && a >= mark && b >= mark && c >= mark
	      && clean
	      ? "aligned, distinct, clear of the image, and zeroed\r\n"
	      : "BAD frames — WRONG\r\n");
}

/*
 * Map a page where the walk just proved nothing was mapped, then establish
 * that it is really there — by writing through the new address and finding
 * the value on the physical frame via the direct map, and by having the walk
 * resolve the address back to that same frame.
 *
 * This is also the first 4 KiB leaf in the port: every mapping so far has
 * been a large page, so the PT level and the walk's bottom case have had no
 * coverage until now.
 *
 * Then the refusal: asking to map inside the direct map, which a 1 GiB or
 * 2 MiB page already covers, must be reported as blocked rather than
 * silently splitting that page.
 */
static void map_selftest(void)
{
	uint64_t root = read_cr3() & INTEL_PTE_PFN;
	uint64_t va = KERNEL_HEAP_BASE;
	uint64_t frame = boot_frame_alloc();
	uint64_t got = 0, size = 0;
	volatile uint32_t *page;
	uint32_t via_direct;
	int rc, resolved;

	rc = pmap_map_page(PMAP_NULL, va, frame, INTEL_PTE_WRITE | INTEL_PTE_NX, 0);

	kputs("UrMach x86-64: map ");
	kputhex64(va);
	kputs(" -> frame ");
	kputhex64(frame);
	kputs(rc == PMAP_MAP_OK ? ", mapped\r\n" : ", FAILED\r\n");

	page = (volatile uint32_t *)(uintptr_t)va;
	*page = 0x0dd1e5;

	via_direct = *(const volatile uint32_t *)(uintptr_t)phys_to_direct(frame);
	resolved = pmap_resolve(root, va, &got, &size);

	kputs("UrMach x86-64: wrote through the new page, frame reads ");
	kputhex64(via_direct);
	kputs(via_direct == 0x0dd1e5 ? ", agrees\r\n" : ", DISAGREES — WRONG\r\n");

	kputs("UrMach x86-64: walk now resolves it to ");
	kputhex64(got);
	kputs(" in ");
	kputdec(size / 1024);
	kputs(" KiB page, ");
	kputs(resolved && got == frame && size == PAGE_SIZE_4K
	      ? "as mapped\r\n" : "WRONG\r\n");

	rc = pmap_map_page(PMAP_NULL, DIRECT_MAP_BASE, frame, INTEL_PTE_WRITE, 0);
	kputs("UrMach x86-64: map over a large page ");
	kputs(rc == PMAP_MAP_BLOCKED ? "correctly refused\r\n"
				     : "NOT refused — WRONG\r\n");

	/*
	 * 🔴 And gone again, frame and all (#612).  KERNEL_HEAP_BASE is the
	 * first address pmap_virtual_space() gives the VM, and the page stayed:
	 * pmap_steal_memory()'s first pmap_enter() replaced it, which at more
	 * than one processor is a cross-call before the kernel has a thread.
	 * pmap_virtual_space() now says what it finds there.
	 */
	pmap_unmap_page(PMAP_NULL, va, 0);
	kputs("UrMach x86-64: unmapped again, ");
	kputs(pmap_walk(root, va, 0) == PT_ENTRY_NULL
	      ? "the walk finds nothing -- the frame goes back\r\n"
	      : "STILL MAPPED, WRONG -- the VM will find it\r\n");
	boot_frame_free(frame);
}

/*
 * Reprotect then unmap a fresh page.  With no fault handler yet, a write to
 * a read-only page would triple-fault rather than report anything, so the
 * check reads the PTE the walk returns instead: after clearing write the
 * bit is gone while the frame and validity remain, and a read still returns
 * the value (read-only forbids writes, not reads).  Then unmap clears it and
 * the walk finds nothing.
 */
static void protect_unmap_selftest(void)
{
	uint64_t root = read_cr3() & INTEL_PTE_PFN;
	uint64_t va = KERNEL_HEAP_BASE + 0x4000;
	uint64_t frame = boot_frame_alloc();
	volatile uint32_t *page = (volatile uint32_t *)(uintptr_t)va;
	pt_entry_t *e;
	uint64_t size;

	pmap_map_page(PMAP_NULL, va, frame, INTEL_PTE_WRITE | INTEL_PTE_NX, 0);
	*page = 0xcafe;

	size = pmap_protect_page(PMAP_NULL, va, INTEL_PTE_NX);	/* drop write */
	e = pmap_walk(root, va, 0);
	kputs("UrMach x86-64: protect read-only -> entry ");
	kputhex64(*e);
	kputs(size == PAGE_SIZE_4K && !(*e & INTEL_PTE_WRITE)
	      && (*e & INTEL_PTE_VALID) && pte_to_pa(*e) == frame
	      ? "\r\nUrMach x86-64: write bit cleared, frame kept, reads "
	      : "\r\nUrMach x86-64: WRONG, reads ");
	kputhex64(*page);
	kputs(*page == 0xcafe ? " still\r\n" : " CORRUPT — WRONG\r\n");

	size = pmap_unmap_page(PMAP_NULL, va, 0);
	e = pmap_walk(root, va, 0);
	kputs("UrMach x86-64: unmap -> ");
	kputs(size == PAGE_SIZE_4K && e == PT_ENTRY_NULL
	      ? "cleared, walk finds nothing\r\n"
	      : "STILL MAPPED — WRONG\r\n");
	boot_frame_free(frame);		/* #612: nothing left, frame included */
}

/*
 * Split the direct map's large page that covers the witness, and show it
 * changed nothing observable: the address still resolves to the same
 * physical page, one size class finer, and reading through the direct map
 * still returns the witness.  CPU-independent — a 1 GiB leaf becomes 2 MiB,
 * a 2 MiB leaf becomes 4 KiB — so both models exercise a different level.
 *
 * #612: the split stays, and that is all it leaves.  The direct map maps
 * what it mapped, one size finer, and the table the split took is the
 * kernel's for good.  None of it is in the VM's range.
 */
static void split_selftest(void)
{
	uint64_t root = read_cr3() & INTEL_PTE_PFN;
	uint64_t wpa = kernel_va_to_phys((uint64_t)(uintptr_t)&phys_witness);
	uint64_t dva = phys_to_direct(wpa);
	const volatile uint32_t *p = (const volatile uint32_t *)(uintptr_t)dva;
	uint64_t before = 0, after = 0, s0 = 0, s1 = 0, newsz;
	uint32_t read_before = *p, read_after;
	pt_entry_t *above, *leaf, old;
	int interior_ok, kept_ok;

	/*
	 * The large leaf's own word, kept by address: after the split the same
	 * word is the interior entry above the new table (#604).
	 */
	above = pmap_walk(root, dva, 0);
	old = above != PT_ENTRY_NULL ? *above : 0;

	pmap_resolve(root, dva, &before, &s0);
	newsz = pmap_split_page(PMAP_NULL, dva);
	pmap_resolve(root, dva, &after, &s1);
	read_after = *p;
	leaf = pmap_walk(root, dva, 0);

	kputs("UrMach x86-64: split direct page ");
	kputdec(s0 / 1024);
	kputs(" KiB -> ");
	kputdec(s1 / 1024);
	kputs(" KiB, pa ");
	kputhex64(after);
	kputs(before == after ? " kept" : " CHANGED — WRONG");
	kputs(", reads ");
	kputhex64(read_after);
	kputs(newsz == s1 && s1 < s0 && before == after
	      && read_after == read_before && read_after == 0x5ec0ffee
	      ? ", mapping intact\r\n"
	      : ", SPLIT BROKE THE MAP — WRONG\r\n");

	/*
	 * And what the two words say (#604).  The one above is interior: valid,
	 * writable, user, no NX -- the leaf below decides.  The new leaf is the
	 * old one a size finer, every bit but the frame the same; ACCESSED and
	 * DIRTY are left out of the comparison, since the processor may set
	 * either on the new leaf between the split and this line.
	 */
	interior_ok = above != PT_ENTRY_NULL
		      && (*above & (INTEL_PTE_VALID | INTEL_PTE_PERM))
			 == INTEL_PTE_INTERIOR;
	kept_ok = leaf != PT_ENTRY_NULL && s1 != 0
		  && ((*leaf ^ pte_split_leaf(old, s0 == PAGE_SIZE_1G,
					      (unsigned) ((dva & (s0 - 1)) / s1)))
		      & ~(INTEL_PTE_REF | INTEL_PTE_MOD)) == 0;

	kputs("UrMach x86-64: split: the entry above reads ");
	kputhex64(above != PT_ENTRY_NULL ? *above & ~INTEL_PTE_PFN : 0);
	kputs(interior_ok ? " (interior)" : " (NOT an interior entry — WRONG)");
	kputs(", the new leaf ");
	kputhex64(leaf != PT_ENTRY_NULL ? *leaf & ~INTEL_PTE_PFN : 0);
	kputs(interior_ok && kept_ok
	      ? " -- the old leaf's bits, one size finer\r\n"
	      : " -- WRONG, a split must keep what it splits\r\n");
}

/*
 * pte_split_leaf() on two large leaves that carry every attribute a leaf can
 * (#604), against values written out by hand: the pages split today carry
 * none of them, so only this says the attributes cross.
 */
static void pte_split_selftest(void)
{
	const pt_entry_t flags = INTEL_PTE_VALID | INTEL_PTE_WRITE
			       | INTEL_PTE_USER | INTEL_PTE_WTHRU
			       | INTEL_PTE_NCACHE | INTEL_PTE_REF
			       | INTEL_PTE_MOD | INTEL_PTE_GLOBAL
			       | INTEL_PTE_WIRED | INTEL_PTE_NX;
	const pt_entry_t big = INTEL_PTE_PS | INTEL_PTE_PAT_LARGE;
	pt_entry_t small = pte_split_leaf(0x40000000ULL | flags | big, 0, 3);
	pt_entry_t mid   = pte_split_leaf(0x80000000ULL | flags | big, 1, 5);
	pt_entry_t want_small = (0x40000000ULL + 3 * PAGE_SIZE_4K) | flags
			      | INTEL_PTE_PAT_4K;
	pt_entry_t want_mid   = (0x80000000ULL + 5 * PAGE_SIZE_2M) | flags
			      | big;

	kputs("UrMach x86-64: split leaf: 2 MiB -> 4 KiB ");
	kputhex64(small);
	kputs(", 1 GiB -> 2 MiB ");
	kputhex64(mid);
	kputs(small == want_small && mid == want_mid
	      ? " -- every bit but the frame came across, PAT at bit 7 in "
		"the 4 KiB one\r\n"
	      : " -- WRONG, a split must keep what it splits (Intel SDM 3A "
		"5.10.4.2)\r\n");
}

/*
 * Adopt the live tables as the kernel pmap and check the two things this
 * layer adds: that its root is the CR3 we are running on, and that the
 * protection translation gives the bits each case should — read maps to NX
 * only (no write, no execute), read/write adds write, anything executable
 * clears NX, and full access is write with execute allowed.
 */
static void pmap_selftest(void)
{
	uint64_t cr3root = read_cr3() & INTEL_PTE_PFN;
	pmap_t k;
	int prot_ok;

	pmap_bootstrap();
	k = pmap_kernel();

	kputs("UrMach x86-64: kernel pmap root ");
	kputhex64(k->root_pa);
	kputs(k->root_pa == cr3root ? " == CR3\r\n" : " != CR3 — WRONG\r\n");

	prot_ok =
	    pmap_flags_for_prot(VM_PROT_READ) == INTEL_PTE_NX &&
	    pmap_flags_for_prot(VM_PROT_READ | VM_PROT_WRITE)
		    == (INTEL_PTE_WRITE | INTEL_PTE_NX) &&
	    pmap_flags_for_prot(VM_PROT_READ | VM_PROT_EXECUTE) == 0 &&
	    pmap_flags_for_prot(VM_PROT_ALL) == INTEL_PTE_WRITE;

	kputs("UrMach x86-64: prot R=NX RW=W|NX RX=exec RWX=W: ");
	kputs(prot_ok ? "all correct\r\n" : "WRONG\r\n");
}

/*
 * A mapping's whole life through the pmap_t interface rather than the naked
 * primitives: enter it read/write and confirm extract finds the frame and a
 * write lands; reprotect read-only and confirm the write bit clears; remove
 * it and confirm extract now finds nothing.  This is the shape the MI side
 * will call.  And ask it to map over a large leaf of the direct map, which it
 * must refuse (#807).
 */
static void pmap_verbs_selftest(void)
{
	pmap_t k = pmap_kernel();
	uint64_t va = KERNEL_HEAP_BASE + 0x8000;
	uint64_t frame = boot_frame_alloc();
	volatile uint32_t *page = (volatile uint32_t *)(uintptr_t)va;
	pt_entry_t *e;
	uint64_t got;
	uint64_t leaf, size = 0, big = 0;
	int rc;

	rc = pmap_enter(k, va, frame, VM_PROT_READ | VM_PROT_WRITE, 0);
	*page = 0xbeef;
	got = pmap_extract(k, va);
	kputs("UrMach x86-64: pmap_enter RW, extract -> ");
	kputhex64(got);
	kputs(rc == PMAP_MAP_OK && got == frame && *page == 0xbeef
	      ? ", frame matches, writable\r\n" : ", WRONG\r\n");

	pmap_protect(k, va, va + PAGE_SIZE_4K, VM_PROT_READ);
	e = pmap_walk(k->root_pa, va, 0);
	kputs("UrMach x86-64: pmap_protect READ -> ");
	kputs(e && !(*e & INTEL_PTE_WRITE) ? "write bit cleared\r\n"
					   : "WRONG\r\n");

	pmap_remove(k, va, va + PAGE_SIZE_4K);
	got = pmap_extract(k, va);
	kputs("UrMach x86-64: pmap_remove -> extract ");
	kputhex64(got);
	kputs(got == 0 ? ", gone\r\n" : ", STILL MAPPED — WRONG\r\n");

	/*
	 * 🔴 And never over a large page (#807).  The first large leaf of the
	 * direct map is asked about, which need not be the one at its base:
	 * split_selftest() has split the leaf over its witness, a 1 GiB one into
	 * 2 MiB ones, or, on a processor without 1 GiB pages, a 2 MiB one into
	 * 4 KiB ones, and that is the base's where the witness lies in the first
	 * 2 MiB (#942).  Its size is read first, and pmap_enter() must refuse it
	 * in both of its branches and leave one of that size.  On a kernel that
	 * takes the leaf away, neither branch comes back to say so: pmap_forget()
	 * drops the kernel pmap's resident count for a leaf it never counted, the
	 * count is zero at this point of the boot, and the machine stops there
	 * naming the address -- measured, in
	 * ablations/807-pmap-enter-takes-the-leaf.  And with no large leaf in the
	 * direct map nothing is asked: the unmapping branch would take a real
	 * mapping away.
	 */
	for (leaf = DIRECT_MAP_BASE;
	     leaf < DIRECT_MAP_BASE + direct_map_covered; leaf += PAGE_SIZE_2M) {
		e = pmap_walk(k->root_pa, leaf, &big);
		if (e != PT_ENTRY_NULL && big > PAGE_SIZE_4K)
			break;
	}
	if (leaf >= DIRECT_MAP_BASE + direct_map_covered) {
		kputs("UrMach x86-64: the direct map has no large leaf to ask "
		      "pmap_enter() about -- NOT ASKED (#942)\r\n");
	} else {
		rc = pmap_enter(k, leaf, frame, VM_PROT_NONE, 0);
		kputs("UrMach x86-64: pmap_enter NONE over the direct map's ");
		kputdec(big / 1024);
		kputs(" KiB leaf at ");
		kputhex64(leaf);
		kputs(rc == PMAP_MAP_BLOCKED ? " -> refused\r\n"
					     : " -> not refused, WRONG\r\n");

		rc = pmap_enter(k, leaf, frame, VM_PROT_READ | VM_PROT_WRITE, 0);
		e = pmap_walk(k->root_pa, leaf, &size);
		kputs("UrMach x86-64: pmap_enter RW over it -> ");
		kputs(rc == PMAP_MAP_BLOCKED ? "refused" : "not refused");
		kputs(", the leaf there now ");
		kputdec(e != PT_ENTRY_NULL ? size / 1024 : 0);
		kputs(rc == PMAP_MAP_BLOCKED && e != PT_ENTRY_NULL && size == big
		      ? " KiB\r\n" : " KiB, WRONG\r\n");
	}

	boot_frame_free(frame);		/* #612: nothing left, frame included */
}

/*
 * Build the physical index, then put one physical page into three mappings
 * across two address spaces and check the index can name them all — that is
 * the question the page tables cannot answer, and the reason it exists.
 *
 * The third mapping matters on its own: the head of a list is an entry, so
 * the first mapping costs no allocation and only the ones after it come off
 * the free list.  Removing the head is the awkward case, since the head
 * cannot move — its address is what identifies the page — so its successor
 * has to be copied up into it.
 */
static void pv_selftest(uint32_t info)
{
	pmap_t k = pmap_kernel();
	pmap_t u;
	uint64_t frame;
	uint64_t va1 = KERNEL_HEAP_BASE + 0x10000;
	uint64_t va2 = KERNEL_HEAP_BASE + 0x11000;
	uint64_t uva = 0x0000000200000000ULL;

	pv_bootstrap(mb2_top_of_ram(info));

	frame = boot_frame_alloc();
	kputs("UrMach x86-64: pv index covers ");
	kputhex64(frame);
	kputs(pv_managed(frame) ? ", page is managed" : ", NOT MANAGED — WRONG");
	kputs(pv_count(frame) == 0 ? ", no mappings yet\r\n"
				   : ", ALREADY MAPPED — WRONG\r\n");

	u = pmap_create(0);
	pmap_enter(k, va1, frame, VM_PROT_READ | VM_PROT_WRITE, 0);
	pmap_enter(k, va2, frame, VM_PROT_READ, 0);
	pmap_enter(u, uva, frame, VM_PROT_READ | VM_PROT_WRITE, 0);

	kputs("UrMach x86-64: one page mapped three ways -> pv_count ");
	kputdec(pv_count(frame));
	kputs(pv_count(frame) == 3 ? ", all three found\r\n" : ", WRONG\r\n");

	/* Drop the head's own mapping; the other two must survive it. */
	pmap_remove(k, va1, va1 + PAGE_SIZE_4K);
	kputs("UrMach x86-64: removed the head mapping -> pv_count ");
	kputdec(pv_count(frame));
	kputs(pv_count(frame) == 2
	      && pmap_extract(k, va2) == frame
	      && pmap_extract(u, uva) == frame
	      ? ", the other two intact\r\n" : ", WRONG\r\n");

	pmap_remove(k, va2, va2 + PAGE_SIZE_4K);
	pmap_remove(u, uva, uva + PAGE_SIZE_4K);
	kputs("UrMach x86-64: removed the rest -> pv_count ");
	kputdec(pv_count(frame));
	kputs(pv_count(frame) == 0 ? ", page is free of mappings\r\n"
				   : ", STILL LISTED — WRONG\r\n");

	pmap_destroy(u);
	boot_frame_free(frame);		/* #612: nothing left, frame included */
}

/*
 * #847: a range operation strides over what is empty to the end of the empty
 * entry, and no further.
 *
 * Three pages of one frame in a fresh space, each where a stride one level too
 * long would jump it: the first after an empty GiB and seven empty 2 MiB
 * entries, the last 4 KiB of the 2 MiB region it opens, and the first page of
 * the next PML4 entry after 504 empty 2 MiB entries.  One pmap_remove() across
 * them must take all three.
 *
 * Then a fourth page, at the start of the PML4 entry after an empty one, and
 * one pmap_remove() from the empty entry's start to just past the page: one
 * stride of 512 GiB and the page.  At 4 KiB a step it was 134,217,728 walks,
 * most of a second under KVM and tens of seconds under TCG, so its cycles are
 * printed beside a bound neither the stride nor the step comes near: on
 * victus, 759 to 825 cycles under KVM and 62,205 to 67,551 under TCG, and
 * 3.9 and 47.8 billion with the 4 KiB step back.
 *
 * ⚠️ The least of three.  One reading of a region this short is at the host's
 * mercy: a host that takes the processor away for 10 ms inside it makes the
 * stride look like the step, and a boot fails for nothing.  Three removals of
 * the same page, and the least of them against the bound; the step back is
 * slow all three times.
 */
#define	HOLES_BOUND_CYCLES	40000000ULL	/* 10 ms at 4 GHz */
#define	HOLES_TRIES		3

static void range_holes_selftest(void)
{
	uint64_t slot = 1ULL << PML4_SHIFT;
	uint64_t b = 2 * slot - 2 * PAGE_SIZE_1G;
	uint64_t va[3] = {
		b + PAGE_SIZE_1G + 7 * PAGE_SIZE_2M,
		b + PAGE_SIZE_1G + 8 * PAGE_SIZE_2M - PAGE_SIZE_4K,
		2 * slot,
	};
	uint64_t far = 4 * slot;
	pmap_t u = pmap_create(0);
	uint64_t frame = boot_frame_alloc();
	uint64_t t0, t1, least = ~0ULL;
	int i, mapped = 0, left = 0;

	for (i = 0; i < 3; i++) {
		pmap_enter(u, va[i], frame, VM_PROT_READ, 0);
		mapped += pmap_extract(u, va[i]) == frame;
	}
	pmap_remove(u, b, 2 * slot + PAGE_SIZE_4K);
	for (i = 0; i < 3; i++)
		left += pmap_extract(u, va[i]) != 0;
	kputs("UrMach x86-64: one removal across three pages placed past empty "
	      "entries, of 2 MiB, 1 GiB and to a PML4 boundary: ");
	kputdec(mapped);
	kputs(" mapped, ");
	kputdec(left);
	kputs(mapped == 3 && left == 0 ? " left (#847)\r\n"
				       : " left -- WRONG (#847)\r\n");

	mapped = 0;
	left = 0;
	for (i = 0; i < HOLES_TRIES; i++) {
		pmap_enter(u, far, frame, VM_PROT_READ, 0);
		mapped += pmap_extract(u, far) == frame;
		t0 = rdtsc_ordered();
		pmap_remove(u, 3 * slot, far + PAGE_SIZE_4K);
		t1 = rdtsc_ordered();
		left += pmap_extract(u, far) != 0;
		if (t1 - t0 < least)
			least = t1 - t0;
	}
	kputs("UrMach x86-64: removing an empty 512 GiB and the page after it took ");
	kputdec(least);
	kputs(" cycles, against a bound of ");
	kputdec(HOLES_BOUND_CYCLES);
	if (mapped != HOLES_TRIES || left)
		kputs(", and the page was not taken every time -- WRONG "
		      "(the least of three, #847)\r\n");
	else if (least > HOLES_BOUND_CYCLES)
		kputs(" -- WRONG, as if the hole was walked 4 KiB at a time "
		      "(the least of three, #847)\r\n");
	else
		kputs(", the page taken (the least of three, #847)\r\n");

	pmap_destroy(u);
	boot_frame_free(frame);
}

/*
 * #673: a serializing instruction between an access and a look at the bits it
 * set.  AMD does not order an accessed-bit update with respect to loads done
 * by other instructions (APM Vol. 2, 24593 Rev. 3.42, §5.4.2), and the look,
 * pv_test_bits()'s read of the entry, is one: on victus under KVM (Zen 3) the
 * first look after a read found the bit clear in up to 2047 rounds of 4096, and
 * every one of them found it set by the next look, with no access between.
 * With MFENCE, LFENCE or CPUID between the read and the look, none did.  The
 * dirty bit is ordered today, but AMD asks for a serializing operation before
 * it is read too, for processors to come (same section).  CPUID serializes on
 * both vendors (AMD §7.6.4; SDM Vol. 3A 253668-093US §11.3).
 */
static void pte_bits_settle(void)
{
	uint32_t a, b, c, d;

	cpuid(0, &a, &b, &c, &d);
}

/* Looks past the settling before a read that set no bit is said as one. */
#define	ACCESSED_LOOKS	1000

/*
 * The operations that start from a physical page, which the index has just
 * made possible.  One frame is mapped twice in the kernel and once in a
 * second address space, so a change made by physical address has to reach
 * all three.
 *
 * pmap_page_protect(READ) across them is exactly the copy-on-write arming
 * step: after it, no mapping of the page can be written, so whichever holder
 * writes next faults and a copy is made only then.
 */
static void phys_ops_selftest(void)
{
	pmap_t k = pmap_kernel();
	pmap_t u = pmap_create(0);
	uint64_t frame = boot_frame_alloc();
	uint64_t kva1 = KERNEL_HEAP_BASE + 0x20000;
	uint64_t kva2 = KERNEL_HEAP_BASE + 0x21000;
	uint64_t uva = 0x0000000300000000ULL;
	volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)kva1;
	pt_entry_t *e1, *e2, *e3;
	int ref, mod;
	unsigned looks;

	pmap_enter(k, kva1, frame, VM_PROT_READ | VM_PROT_WRITE, 0);
	pmap_enter(k, kva2, frame, VM_PROT_READ | VM_PROT_WRITE, 0);
	pmap_enter(u, uva, frame, VM_PROT_READ | VM_PROT_WRITE, 0);

	/*
	 * #673: a read first, so that the translation is cached when the bits
	 * are cleared -- the case the clear's flush exists for.  Without it
	 * the read below walked whether or not the clear had flushed, and the
	 * look after it could not see a flush that was missing.  Settled, so
	 * that this read's bit is not still on its way when it is cleared.
	 */
	(void)*p;
	pte_bits_settle();

	/* Clear first: the frame was just zeroed, which is itself a write. */
	pmap_clear_reference(frame);
	pmap_clear_modify(frame);
	ref = pmap_is_referenced(frame);
	mod = pmap_is_modified(frame);
	kputs("UrMach x86-64: after clearing, referenced=");
	kputdec(ref);
	kputs(" modified=");
	kputdec(mod);
	kputs(ref == 0 && mod == 0 ? ", both clear\r\n" : ", NOT CLEAR — WRONG\r\n");

	(void)*p;				/* a read sets accessed */
	pte_bits_settle();
	/*
	 * #673: and looked at again, a bounded number of times, should the bit
	 * still be on its way past the settling: a bit that comes is a read that
	 * walked, said with the look it came at; one that never comes is a read
	 * that went through a translation the flush should have removed.
	 */
	for (looks = 1; !(ref = pmap_is_referenced(frame)) &&
	     looks < ACCESSED_LOOKS; looks++)
		;
	mod = pmap_is_modified(frame);
	kputs("UrMach x86-64: after a read, referenced=");
	kputdec(ref);
	kputs(" modified=");
	kputdec(mod);
	if (ref == 1 && mod == 0 && looks == 1)
		kputs(", read seen, not a write\r\n");
	else if (ref == 1 && mod == 0) {
		kputs(", read seen at look ");
		kputdec(looks);
		kputs(" after CPUID, not a write: the processor wrote the bit "
		      "after the read, an update AMD does not order with later "
		      "loads (#673)\r\n");
	} else
		kputs(", WRONG\r\n");

	*p = 0xf00d;				/* a write sets dirty */
	pte_bits_settle();
	kputs("UrMach x86-64: after a write, modified=");
	kputdec(pmap_is_modified(frame));
	kputs(pmap_is_modified(frame) == 1 ? ", write seen\r\n" : ", WRONG\r\n");

	/* Arm copy-on-write: no mapping of this page may be written. */
	pmap_page_protect(frame, VM_PROT_READ);
	e1 = pmap_walk(k->root_pa, kva1, 0);
	e2 = pmap_walk(k->root_pa, kva2, 0);
	e3 = pmap_walk(u->root_pa, uva, 0);
	kputs("UrMach x86-64: page_protect READ -> ");
	kputs(e1 && e2 && e3
	      && !(*e1 & INTEL_PTE_WRITE) && !(*e2 & INTEL_PTE_WRITE)
	      && !(*e3 & INTEL_PTE_WRITE)
	      && pte_to_pa(*e1) == frame && pte_to_pa(*e3) == frame
	      ? "all three mappings read-only, frames kept\r\n"
	      : "WRONG\r\n");

	pmap_page_protect(frame, VM_PROT_NONE);
	kputs("UrMach x86-64: page_protect NONE -> pv_count ");
	kputdec(pv_count(frame));
	kputs(pv_count(frame) == 0
	      && pmap_extract(k, kva1) == 0 && pmap_extract(k, kva2) == 0
	      && pmap_extract(u, uva) == 0
	      ? ", every mapping gone\r\n" : ", STILL MAPPED — WRONG\r\n");

	/*
	 * 🔴 AND THE PAGE STILL KNOWS IT WAS WRITTEN (#606).  This is the
	 * pageout's own order -- vm_pageout_scan() removes every mapping and
	 * only then asks pmap_is_modified() -- and the write above lives in no
	 * mapping any more.  Without the record it answered 0 here, and the
	 * pageout freed such a page as clean.  Then a clear has to forget it.
	 */
	mod = pmap_is_modified(frame);
	ref = pmap_is_referenced(frame);
	pmap_clear_modify(frame);
	pmap_clear_reference(frame);
	kputs("UrMach x86-64: with no mapping left, modified=");
	kputdec(mod);
	kputs(" referenced=");
	kputdec(ref);
	kputs(", after clearing ");
	kputdec(pmap_is_modified(frame));
	kputdec(pmap_is_referenced(frame));
	kputs(mod == 1 && ref == 1 && pmap_is_modified(frame) == 0
	      && pmap_is_referenced(frame) == 0
	      ? " -- what the mappings saw outlived them (#606)\r\n"
	      : " -- WRONG, the bits went with the mappings (#606)\r\n");

	pmap_destroy(u);
	boot_frame_free(frame);		/* #612: nothing left, frame included */
}

/*
 * Zero and copy on physical pages.  The interesting check is not that a copy
 * copies, but that a partial one touches exactly its own range: a zero that
 * runs one byte wide destroys a neighbour's data, and a copy that stops one
 * byte short leaves a page subtly wrong — neither announces itself.
 */
static void phys_copy_selftest(void)
{
	uint64_t a = boot_frame_alloc();
	uint64_t b = boot_frame_alloc();
	uint8_t *pa = (uint8_t *)(uintptr_t)phys_to_direct(a);
	uint8_t *pb = (uint8_t *)(uintptr_t)phys_to_direct(b);
	int ok;

	/* A pattern that differs byte to byte, so a misplaced copy shows. */
	for (unsigned i = 0; i < PAGE_SIZE_4K; i++)
		pa[i] = (uint8_t)(i * 7 + 1);

	pmap_zero_page(b);
	pmap_copy_page(a, b);

	ok = 1;
	for (unsigned i = 0; i < PAGE_SIZE_4K; i++)
		if (pb[i] != (uint8_t)(i * 7 + 1))
			ok = 0;

	kputs("UrMach x86-64: copy_page whole page ");
	kputs(ok ? "matches byte for byte\r\n" : "DIFFERS — WRONG\r\n");

	/* Zero [0x100, 0x180) and require the bytes either side to survive. */
	pmap_zero_part_page(b, 0x100, 0x80);

	ok = pb[0x0ff] == (uint8_t)(0xff * 7 + 1)
	  && pb[0x180] == (uint8_t)(0x180 * 7 + 1);
	for (unsigned i = 0x100; i < 0x180; i++)
		if (pb[i] != 0)
			ok = 0;

	kputs("UrMach x86-64: zero_part_page ");
	kputs(ok ? "cleared its range and nothing either side\r\n"
		 : "SPILLED — WRONG\r\n");

	/* Copy 16 bytes from one offset to a different one. */
	pmap_zero_page(b);
	pmap_copy_part_page(a, 0x40, b, 0x200, 16);

	ok = pb[0x1ff] == 0 && pb[0x210] == 0;
	for (unsigned i = 0; i < 16; i++)
		if (pb[0x200 + i] != (uint8_t)((0x40 + i) * 7 + 1))
			ok = 0;

	kputs("UrMach x86-64: copy_part_page ");
	kputs(ok ? "landed at its offset, bounds clean\r\n" : "WRONG\r\n");
}

/* A mutable global — lands in .bss, the writable region. */
static volatile uint32_t wx_data_probe;

/*
 * Apply W^X to the image, then check each section came out with the right
 * bits: .text executable and not writable, .rodata neither, .data/.bss
 * writable and not executable.  The strongest check is liveness: this code
 * is in .text and keeps running, and the write below lands — so text stayed
 * executable and data stayed writable across the reprotection, with CR0.WP
 * now binding the read-only pages.
 */
static void wx_selftest(void)
{
	pmap_t k = pmap_kernel();
	uint64_t root = k->root_pa;
	pt_entry_t *t, *r, *d;

	pmap_protect_kernel();

	t = pmap_walk(root, (uint64_t)(uintptr_t)&wx_selftest, 0);
	r = pmap_walk(root, (uint64_t)(uintptr_t)&phys_witness, 0);
	d = pmap_walk(root, (uint64_t)(uintptr_t)&wx_data_probe, 0);

	kputs("UrMach x86-64: W^X text ");
	kputs(t && !(*t & INTEL_PTE_WRITE) && !(*t & INTEL_PTE_NX)
	      ? "RX" : "WRONG");
	kputs(", rodata ");
	kputs(r && !(*r & INTEL_PTE_WRITE) && (*r & INTEL_PTE_NX)
	      ? "RO+NX" : "WRONG");
	kputs(", data ");
	kputs(d && (*d & INTEL_PTE_WRITE) && (*d & INTEL_PTE_NX)
	      ? "RW+NX\r\n" : "WRONG\r\n");

	wx_data_probe = 0x1234;
	kputs("UrMach x86-64: still executing .text, wrote .data = ");
	kputhex64(wx_data_probe);
	kputs(wx_data_probe == 0x1234 ? ", W^X live\r\n" : ", WRONG\r\n");

	/*
	 * The rest of the posture.  Each is reported as offered or not,
	 * because "enabled" on a CPU that does not have it would be a comfort
	 * rather than a protection — and the emulator's default model does not
	 * offer them, which is worth seeing.
	 */
	{
		uint64_t on = pmap_enable_smep_smap();
		uint64_t cr4 = read_cr4();

		kputs("UrMach x86-64: SMEP ");
		kputs(!cpu_has_smep() ? "not offered by this cpu"
		      : (cr4 & CR4_SMEP) ? "on" : "OFFERED BUT OFF — WRONG");
		kputs(", SMAP ");
		kputs(!cpu_has_smap() ? "not offered by this cpu"
		      : (cr4 & CR4_SMAP) ? "on" : "OFFERED BUT OFF — WRONG");
		kputs((on & cr4) == on ? "\r\n" : " MISMATCH — WRONG\r\n");
	}

	/*
	 * Global pages (#437), after the image is split and narrowed: the
	 * kernel half's translations now survive a CR3 load, and every
	 * whole-TLB flush has to reach them -- tlb_flush_local_all() and
	 * pmap_pat_install() do.  The census (#639) asks the others for it.
	 */
	{
		uint64_t on = pmap_enable_global_pages();

		kputs("UrMach x86-64: global pages ");
		kputs(!cpu_has_pge() ? "not offered by this cpu\r\n"
		      : (read_cr4() & CR4_PGE) && on ? "on\r\n"
		      : "OFFERED BUT OFF — WRONG\r\n");
	}

	/*
	 * PCID (#412): the mode, and why it is that one, as pmap_enable_pcid()
	 * decided it.  -n turns it off and -x pretends there is no INVPCID, so
	 * that each of the three modes can be run on a processor that has both;
	 * global pages off, or an erratum in the firmware's microcode, turn it
	 * off by themselves.  CR4 is asked after, and a disagreement is said.
	 */
	{
		uint64_t on = pmap_enable_pcid();
		int pcide = (read_cr4() & CR4_PCIDE) != 0;

		kputs("UrMach x86-64: PCID ");
		switch (pmap_pcid_why) {
		case PMAP_PCID_WHY_NOT_OFFERED:
			kputs("not offered by this cpu");
			break;
		case PMAP_PCID_WHY_ASKED_OFF:
			kputs("off, as -n asks");
			break;
		case PMAP_PCID_WHY_NO_GLOBAL_PAGES:
			kputs("off: global pages are off, and a kernel page "
			      "removed under one PCID would stay translated under "
			      "another's");
			break;
		case PMAP_PCID_WHY_ERRATUM:
			kputs("off: this model is in the table of processors whose "
			      "INVLPG may leave other PCIDs' global entries (Intel "
			      "ADL063, RPL043; Linux's invlpg_miss_ids), and its "
			      "microcode, ");
			kputhex64(pmap_pcid_erratum_rev);
			kputs(", is older than ");
			kputhex64(pmap_pcid_erratum_fixed);
			kputs(", the first that table takes as fixed");
			break;
		case PMAP_PCID_WHY_ON:
			kputs(pmap_pcid_mode == PMAP_PCID_INVPCID
			      ? "on, with INVPCID"
			      : cpu_has_invpcid() ? "on, without INVPCID, as -x asks"
			      : "on, without INVPCID, which this cpu lacks");
			break;
		default:
			/*
			 * A reason added to pmap_enable_pcid() and not here.
			 * Said, rather than printed as "on": with PCID left
			 * off, CR4.PCIDE agrees with it and the check below
			 * would not see the line lying.
			 */
			kputs("decided for a reason this line does not know, ");
			kputdec(pmap_pcid_why);
			kputs(" — WRONG (#412)");
		}
		if (pcide != (pmap_pcid_why == PMAP_PCID_WHY_ON && on != 0))
			kputs(pcide ? " — but CR4.PCIDE is set, WRONG (#412)"
			      : " — but CR4.PCIDE is clear, WRONG (#412)");
		kputs("\r\n");
	}
}

/*
 * An address in the lower half, past the 1 GiB the boot identity map covers,
 * so nothing else has a claim on it.  It shares PML4 slot 0 with that
 * identity map, which makes it a sharper test: the two spaces must differ
 * beneath the same top-level slot.
 */
#define USER_TEST_VA	0x0000000100000000ULL

/*
 * A protect takes away what it is asked to, keeps the rest, and gives nothing
 * back (#699).
 *
 * pmap_verbs_selftest() protects a kernel page and asks whether WRITE went.
 * It never asked what stayed, and on a kernel page U/S is not there to stay.
 * Here the page is a user page, protected read-only through pmap_protect(),
 * then protected back to read-write -- which must not make it writable, since
 * vm_map_protect() raises a protection this way and leaves the rise to the
 * next fault, where copy-on-write copies -- then removed, entered writable
 * afresh (the fresh leaf checked writable, so the last question can fail) and
 * protected through pmap_page_protect(), fork's copy-on-write path.  Each
 * leaf must have kept U/S and be without WRITE.  The leaves are printed as
 * read.
 */
static void protect_user_selftest(void)
{
	pmap_t u = pmap_create(0);
	uint64_t frame = boot_frame_alloc();
	pt_entry_t *e, by_range = 0, raised = 0, fresh = 0, by_page = 0;

	if (u == PMAP_NULL || frame == 0
	    || pmap_enter(u, USER_TEST_VA, frame,
			  VM_PROT_READ | VM_PROT_WRITE, 0) != PMAP_MAP_OK)
		kputs("UrMach x86-64: a user page protected read-only: NOT ASKED "
		      "— no space, frame or mapping (#699)\r\n");
	else {
		pmap_protect(u, USER_TEST_VA, USER_TEST_VA + PAGE_SIZE_4K,
			     VM_PROT_READ);
		e = pmap_walk(u->root_pa, USER_TEST_VA, 0);
		by_range = e != PT_ENTRY_NULL ? *e : 0;

		pmap_protect(u, USER_TEST_VA, USER_TEST_VA + PAGE_SIZE_4K,
			     VM_PROT_READ | VM_PROT_WRITE);
		e = pmap_walk(u->root_pa, USER_TEST_VA, 0);
		raised = e != PT_ENTRY_NULL ? *e : 0;

		pmap_remove(u, USER_TEST_VA, USER_TEST_VA + PAGE_SIZE_4K);
		if (pmap_enter(u, USER_TEST_VA, frame,
			       VM_PROT_READ | VM_PROT_WRITE, 0) == PMAP_MAP_OK) {
			e = pmap_walk(u->root_pa, USER_TEST_VA, 0);
			fresh = e != PT_ENTRY_NULL ? *e : 0;
			pmap_page_protect(frame, VM_PROT_READ);
			e = pmap_walk(u->root_pa, USER_TEST_VA, 0);
			by_page = e != PT_ENTRY_NULL ? *e : 0;
		}

		kputs("UrMach x86-64: a user page protected read-only reads ");
		kputhex64(by_range);
		kputs(" after pmap_protect(), ");
		kputhex64(raised);
		kputs(" after pmap_protect() back to read-write and ");
		kputhex64(by_page);
		kputs(" after pmap_page_protect()");
		kputs(!(by_range & INTEL_PTE_VALID) || !(raised & INTEL_PTE_VALID)
		      || !(by_page & INTEL_PTE_VALID)
		      ? " — WRONG, a leaf went missing (#699)\r\n"
		      : !(by_range & INTEL_PTE_USER) || !(raised & INTEL_PTE_USER)
		        || !(by_page & INTEL_PTE_USER)
		      ? " — WRONG, U/S cleared: ring 3 lost the page (#699)\r\n"
		      : (by_range & INTEL_PTE_WRITE) || (by_page & INTEL_PTE_WRITE)
		      ? " — WRONG, still writable (#699)\r\n"
		      : (raised & INTEL_PTE_WRITE)
		      ? " — WRONG, a protect to read-write gave WRITE back: "
			"copy-on-write would write in place (#699)\r\n"
		      : !(fresh & INTEL_PTE_WRITE)
		      ? " — WRONG, the page entered writable afresh was not "
			"writable (#699)\r\n"
		      : " — U/S kept, write taken and never given back, PASS "
			"(#699)\r\n");
		pmap_remove(u, USER_TEST_VA, USER_TEST_VA + PAGE_SIZE_4K);
	}
	if (u != PMAP_NULL)
		pmap_destroy(u);
	if (frame != 0)
		boot_frame_free(frame);
}

/*
 * HOST_VM_INFO adds every processor's counts once (#648).
 *
 * The sum is the machine-independent host_statistics()'s, and it added
 * processor 0 twice and the last processor never.  Asked here, before the VM
 * has started and anything else counts, with each processor's faults set to a
 * value of its own -- processor c's are c + 1 -- so that a processor counted
 * twice or left out changes the total: the answer must be the sum of 1 to
 * NCPUS.  The counts are given back as they were.
 */
static void host_vm_info_selftest(void)
{
	integer_t saved[NCPUS];
	vm_statistics_data_t answer;
	mach_msg_type_number_t count = HOST_VM_INFO_COUNT;
	uint64_t want = 0;
	kern_return_t kr;
	unsigned c;

	for (c = 0; c < NCPUS; c++) {
		saved[c] = vm_stat[c].faults;
		vm_stat[c].faults = (integer_t)(c + 1);
		want += c + 1;
	}
	kr = host_statistics(&realhost, HOST_VM_INFO, (host_info_t) &answer,
			     &count);
	for (c = 0; c < NCPUS; c++)
		vm_stat[c].faults = saved[c];

	kputs("UrMach x86-64: HOST_VM_INFO with processor c's faults set to "
	      "c + 1 answers ");
	kputdec((unsigned) answer.faults);
	kputs(", wanted ");
	kputdec((unsigned) want);
	kputs(kr != KERN_SUCCESS ? " — WRONG, host_statistics refused (#648)\r\n"
	      : (uint64_t) answer.faults == want
	      ? " — every processor once, PASS (#648)\r\n"
	      : " — WRONG, a processor counted twice or not at all (#648)\r\n");
}

/*
 * Build a second address space and show it is one: the kernel half shared
 * entry-for-entry, the lower half its own, and a mapping made in it invisible
 * from the kernel's.
 *
 * Then the part that cannot be faked — switch CR3 to it and keep running.
 * The code executing this, its stack and the page tables it reads are all in
 * the kernel half, so surviving the switch is exactly the proof that the half
 * really is shared and not merely copied to look alike.  A write through the
 * new mapping is read back afterwards from the physical frame, through the
 * direct map, once the kernel space is restored.
 */
static void user_pmap_selftest(void)
{
	pmap_t k = pmap_kernel();
	pmap_t u = pmap_create(0);
	uint64_t frame = boot_frame_alloc();
	const pt_entry_t *kroot, *uroot;
	uint32_t readback;
	int shared = 1;

	if (u == PMAP_NULL) {
		kputs("UrMach x86-64: pmap_create FAILED\r\n");
		return;
	}

	kroot = (const pt_entry_t *)(uintptr_t)phys_to_direct(k->root_pa);
	uroot = (const pt_entry_t *)(uintptr_t)phys_to_direct(u->root_pa);

	for (unsigned i = 256; i < 512; i++)
		if (kroot[i] != uroot[i])
			shared = 0;

	kputs("UrMach x86-64: pmap_create root ");
	kputhex64(u->root_pa);
	kputs(shared ? ", kernel half shared" : ", KERNEL HALF DIFFERS — WRONG");
	kputs(uroot[0] == 0 ? ", lower half empty\r\n"
			    : ", LOWER HALF NOT EMPTY — WRONG\r\n");

	pmap_enter(u, USER_TEST_VA, frame, VM_PROT_READ | VM_PROT_WRITE, 0);

	kputs("UrMach x86-64: mapped ");
	kputhex64(USER_TEST_VA);
	kputs(" in the new space -> ");
	kputhex64(pmap_extract(u, USER_TEST_VA));
	kputs(pmap_extract(u, USER_TEST_VA) == frame
	      && pmap_extract(k, USER_TEST_VA) == 0
	      ? ", unmapped in the kernel's, isolated\r\n"
	      : ", NOT ISOLATED — WRONG\r\n");

	/* The switch.  Everything below runs in the new address space. */
	pmap_activate_boot(u);

	/*
	 * And the write says so.  The page is in the lower half, which since
	 * #411 means ring 3 can reach it, which means SMAP forbids the kernel
	 * from touching it without asking.  This is the kernel asking — the
	 * same bracket copyin and copyout will use, here because this is the
	 * first deliberate access of the kind the tree has.
	 *
	 * Without it the store faults, and it did: on the first boot with a
	 * processor model that has SMAP at all.  The default emulated one does
	 * not, which is why this is a lesson about testing more than one.
	 */
	pmap_user_access_begin();
	*(volatile uint32_t *)(uintptr_t)USER_TEST_VA = 0xa11caca0;
	pmap_user_access_end();

	kputs("UrMach x86-64: running in the new space, wrote through it\r\n");

	/*
	 * And the same access through the routines that actually make it
	 * (#468), which is a different question from the one above.
	 *
	 * 🔥 The store above brackets itself, so it passes whatever copyout()
	 * does — and copyout() did not bracket at all.  The brackets were
	 * written, correct, and consumed by nothing but their own test, while
	 * every copy in the kernel faulted on its first byte and was retried
	 * for ever.  It took a wedged boot and a debugger to see, because a
	 * fault that vm_fault answers `success' to is not reported anywhere.
	 *
	 * So the check goes through copyout() and copyin() themselves.  The
	 * value is not the one written above: a readback of 0xa11caca0 would
	 * pass on a copyout that did nothing at all.
	 */
	{
		uint32_t	out = 0xc0ffee01;
		uint32_t	back = 0;
		boolean_t	wr, rd;

		wr = copyout((const char *)&out,
			     (char *)(uintptr_t)(USER_TEST_VA + 8),
			     sizeof out);
		rd = copyin((const char *)(uintptr_t)(USER_TEST_VA + 8),
			    (char *)&back, sizeof back);

		kputs("UrMach x86-64: copyout then copyin through a user page "
		      "returned ");
		kputhex64(back);
		kputs(!wr && !rd && back == out
		      ? " — the real copy routines reach user memory with SMAP on\r\n"
		      : " — WRONG, expected 0xc0ffee01 from both\r\n");
	}

	/*
	 * 🔴 AND AT EVERY LENGTH, because the copy is allowed to take a
	 * different route for different ones (#554).
	 *
	 * The check above moves four bytes.  A copy routine that handles small
	 * lengths with one instruction and long ones with `rep movsb' passes it
	 * while getting every other length wrong, and the wrongness would show
	 * up as a message body silently short by a byte -- the kind of defect
	 * that surfaces three layers away from here.
	 *
	 * So: each length written through copyout() and read back through
	 * copyin(), with a pattern that makes a short copy visible (the byte
	 * after the range must stay what it was) and a marker that makes a copy
	 * of the wrong bytes visible.  And what copyout() left is read off the
	 * page here, the bytes on both sides of the range too: copyin() is
	 * asked for no byte past it, and would say nothing of one there
	 * (#1122).
	 */
	{
		static const unsigned sizes[] = { 1, 2, 3, 4, 5, 8, 16, 64, 129 };
		unsigned char	 want[132];
		unsigned char	 back[132];
		volatile unsigned char *page =	/* from the byte before it */
		    (volatile unsigned char *)(uintptr_t)(USER_TEST_VA + 63);
		unsigned	 si, i;
		int		 bad = 0;

		for (si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
			unsigned	n = sizes[si];
			boolean_t	wr, rd;

			for (i = 0; i < n + 2; i++)
				want[i] = (unsigned char) (0x40 + si * 16 + i);
			for (i = 0; i < n + 2; i++)
				back[i] = 0xa5;
			pmap_user_access_begin();
			for (i = 0; i < n + 2; i++)
				page[i] = 0x5a;
			pmap_user_access_end();

			wr = copyout((const char *) want,
				     (char *)(uintptr_t)(USER_TEST_VA + 64), n);
			pmap_user_access_begin();
			for (i = 0; i < n + 2; i++)
				if (page[i] != (i == 0 || i == n + 1 ?
						0x5a : want[i - 1]))
					bad = 1;
			pmap_user_access_end();
			rd = copyin((const char *)(uintptr_t)(USER_TEST_VA + 64),
				    (char *) back, n);

			if (wr || rd) {
				bad = 1;
				break;
			}
			for (i = 0; i < n; i++)
				if (back[i] != want[i]) {
					bad = 1;
					break;
				}
			/* The byte past the range must not have moved. */
			if (back[n] != 0xa5)
				bad = 1;
			if (bad)
				break;
		}

		kputs(bad
		      ? "UrMach x86-64: copyout/copyin at 1..129 bytes — WRONG, "
			"a length was copied short, long or wrong\r\n"
		      : "UrMach x86-64: copyout/copyin agree at every length "
			"from 1 to 129, and copy nothing past the range\r\n");
	}

	/*
	 * And what a trap taken INSIDE the window sees (#468).
	 *
	 * The processor does not clear EFLAGS.AC on a fault, so a trap raised
	 * while a copy has SMAP lifted would run the whole fault path with the
	 * kernel's one deliberate permission to touch user memory still
	 * granted.  This asks whether it does.
	 *
	 * ⚠️ An invalid opcode and not a real copy fault, and the difference is
	 * a run.  The first version provoked the natural case — a copyout to
	 * an address in the user half that this space does not have — and the
	 * machine died in recursive page faults before it could report
	 * anything.  Which is a finding rather than a nuisance, and it is
	 * recorded on #467: here, before setup_main, the fault path asks
	 * vm_fault() with whatever map current_thread() offers, and for a low
	 * address that answer is evidently not `no'.  It is a different
	 * question from this one, so it gets a different issue instead of
	 * being smuggled into this test.
	 *
	 * Isolated, the question needs no VM at all: the invalid-opcode probe
	 * the entry tests already use, called between the brackets.  ⚠️ Its
	 * resume address is trap_probe_faulted and not TRAP_RESUME_HERE —
	 * that one means "the same instruction", which for a FAULT is the
	 * instruction that just failed, and the machine executed the ud2 a
	 * second time with nothing armed for it.  A fault needs somewhere past
	 * itself to go.
	 *
	 * Both numbers are checked and they answer different halves.  The
	 * count says the observation can see the condition at all — a test
	 * that only asked whether AC was clear afterwards would pass on a
	 * machine where the window never opened, which is a test that cannot
	 * fail.
	 */
	{
		uint64_t	before, seen, after;

		/*
		 * 🔴 THE COUNT IS A DIFFERENCE, AND IT HAS TO BE (#563).
		 *
		 * `ac_traps' counts every trap that ARRIVES with AC set, and an
		 * interrupt is a trap: the timer landing inside the deliberate
		 * window a few hundred lines up — the one that writes through
		 * USER_TEST_VA — bumps it without this probe doing anything at
		 * all.  Read absolutely, "0 arrived" and "the window opened and
		 * something else counted first" are the same number, and the
		 * ablation named below could not tell them apart either.
		 */
		before = trap_smap_lifted_count();

		trap_expect(T_INVALID_OPCODE,
			    (uint64_t)(uintptr_t)trap_probe_faulted);

		/*
		 * ablations/563-window.patch leaves the window shut, and this
		 * must then go WRONG on a processor that HAS SMAP and stay
		 * green on one that has not.  Those two outcomes from one patch
		 * are the whole of what this correction does, and the only way
		 * to see it from outside.
		 */
		pmap_user_access_begin();
		(void) trap_probe_ud();
		pmap_user_access_end();

		seen = trap_smap_lifted_count() - before;
		after = trap_smap_after_last();

		kputs("UrMach x86-64: a trap raised inside a copy's window — ");
		kputhex64(seen);
		kputs(" arrived with SMAP lifted, left at ");
		kputhex64(after);

		/*
		 * 🔴 THREE ANSWERS, NOT TWO (#563).
		 *
		 * The question is whether the fault path inherits the one
		 * permission a copy grants itself.  On a processor with no SMAP
		 * there is no such permission to inherit: `stac' is an invalid
		 * opcode, the brackets above compile to nothing, and the window
		 * CANNOT open.  That is not this kernel failing, and saying
		 * WRONG there is the instrument answering a question nobody
		 * asked — which is how a real regression learns to look like
		 * the weather (#522 is the same shape, mirrored).
		 *
		 * 🔑 AND NEITHER ARM CAN PASS BY ACCIDENT, which is what the
		 * original `seen > 0' was protecting and what a third answer
		 * could easily have thrown away:
		 *
		 *	SMAP on   the window MUST have opened (seen > 0) and the
		 *		  handler MUST have closed it (after == 0);
		 *	SMAP off  the window must NOT have opened (seen == 0) —
		 *		  because if AC got set on a part that has no
		 *		  way to set it, the finding is that, and it is
		 *		  worth a WRONG of its own.
		 *
		 * So the count is still load-bearing on both sides.  What the
		 * processor has is asked of pmap_smap_enabled(), which is the
		 * flag pmap_enable_smep_smap() wrote when it decided — the
		 * kernel is not guessing at a capability, it is reading back
		 * its own decision.
		 */
		if (!pmap_smap_enabled())
			kputs(seen == 0
			      ? " — this processor has no SMAP, so the window "
				"cannot open and there is nothing to inherit\r\n"
			      : " — WRONG\r\n");
		else
			kputs(seen > 0 && after == 0
			      ? " — the fault path does not inherit the copy's permission\r\n"
			      : " — WRONG\r\n");
	}
	pmap_activate_boot(k);

	readback = *(const volatile uint32_t *)(uintptr_t)phys_to_direct(frame);
	kputs("UrMach x86-64: back in the kernel space, frame holds ");
	kputhex64(readback);
	kputs(readback == 0xa11caca0 && pmap_extract(k, USER_TEST_VA) == 0
	      ? ", write survived and the address is gone again\r\n"
	      : ", WRONG\r\n");

	pmap_destroy(u);
	kputs("UrMach x86-64: pmap_destroy -> ");
	kputs(u->ref_count == 0 && u->root_pa == 0 ? "space released\r\n"
						   : "STILL HELD — WRONG\r\n");
	boot_frame_free(frame);		/* #612: nothing left, frame included */

	/*
	 * #456: and one space that is NOT destroyed here.  It is held until
	 * pmap_init() has opened the zone and torn down there, which is the
	 * only way to exercise a pool slot being freed while a wrong answer --
	 * zfree() onto the zone's free list -- is available to give.
	 */
	pmap_boundary_probe_arm();

	/*
	 * #455: how much a sparse space keeps after it has unmapped everything.
	 *
	 * A 64-bit space is wide, so a server that maps and unmaps scattered
	 * addresses builds interior tables all over the lower half and none of
	 * them shares a parent with another.  Eight pages, one per PML4 slot,
	 * is the cheapest shape that shows it: every one costs a full descent.
	 *
	 * The point is the AFTER number.  pmap_remove() clears the leaves and
	 * leaves the scaffolding standing, so what this prints is what
	 * pmap_collect() would have to give back -- and today gives back none of.
	 */
	{
		pmap_t   sp = pmap_create(0);
		unsigned before, built, after;
		uint64_t pa;

		if (sp != PMAP_NULL) {
			before = pmap_table_frames_live;

			for (int i = 0; i < 8; i++) {
				uint64_t va = ((uint64_t) i << PML4_SHIFT) + 0x40000;
				pa = pmap_table_frame();
				if (pa == 0)
					break;
				(void) pmap_enter(sp, va, pa, VM_PROT_READ, FALSE);
			}
			built = pmap_table_frames_live;

			for (int i = 0; i < 8; i++) {
				uint64_t va = ((uint64_t) i << PML4_SHIFT) + 0x40000;
				pmap_remove(sp, va, va + PAGE_SIZE_4K);
			}
			after = pmap_table_frames_live;

			kputs("UrMach x86-64: sparse space held ");
			kputdec(built - before);
			kputs(" interior tables, and after unmapping every page it holds ");
			kputdec(after - before);
			kputs(built > before && after == built
			      ? " -- pmap_collect gives back none of them (#455)\r\n"
			      : " -- UNEXPECTED, WRONG\r\n");

			/*
			 * #612: the space goes and its leaves with it; the
			 * eight pages it mapped came from the table allocator
			 * and are kept, as #455's measurement has them.
			 */
			pmap_destroy(sp);
		}
	}
}

/*
 * Provoke the protection rather than assert it.  A read-only page can only
 * be shown to be read-only by writing to it and being refused, which needs
 * both a handler to see the refusal and a way to carry on afterwards.
 *
 * The resume point is a label in this same function on purpose: iretq
 * restores the stack pointer along with the instruction pointer, so the
 * frame the faulting store left behind is still exactly right — landing
 * anywhere else would be landing on someone else's stack.
 */
static void wx_enforcement_selftest(void)
{
	volatile void *ro = (volatile void *)(uintptr_t)&phys_witness;
	volatile void *rw = (volatile void *)&wx_data_probe;
	int refused;

	kputs("UrMach x86-64: writing to .rodata on purpose\r\n");
	trap_expect(T_PAGE_FAULT, (uint64_t)(uintptr_t)trap_probe_faulted);
	refused = trap_probe_write(ro);

	/*
	 * Refused, and the witness still holds what it held: the store was
	 * stopped, not merely reported.
	 */
	kputs("UrMach x86-64: W^X ");
	kputs(refused && phys_witness == 0x5ec0ffee
	      ? "holds — the store was refused, .rodata unchanged\r\n"
	      : "BROKEN, WRONG — the store to .rodata got through\r\n");

	/*
	 * The same probe against a writable page.  Two things need saying
	 * about the result above and only this says them: that the probe does
	 * not report refusal whatever it is given, and that when it reports
	 * success the store really landed — which is why it writes a pattern
	 * rather than a zero, most memory being zero already.
	 */
	wx_data_probe = 0;
	trap_expect(T_PAGE_FAULT, (uint64_t)(uintptr_t)trap_probe_faulted);
	refused = trap_probe_write(rw);
	trap_expect_cancel();		/* the control does not fault (#639) */

	kputs("UrMach x86-64: the same probe on .bss ");
	kputs(!refused && wx_data_probe == TRAP_PROBE_PATTERN
	      ? "went through and left its pattern, so the refusal was real\r\n"
	      : "MISBEHAVED, WRONG — the control says nothing\r\n");
}

/*
 * 🔴 EVERY PROCESSOR CARRIES THE BOOT PROCESSOR'S PROTECTIONS (#639).
 *
 * CR0, CR4 and EFER belong to the processor that loads them, and each
 * processor's bring-up has to set its own.  SMEP and SMAP were set on the
 * boot processor alone: the three application processors of a four-processor
 * boot ran with neither, and nothing said so -- a protection that is missing
 * does not fail, it just lets things through.  #437 (PGE) and #412 (PCIDE) add
 * bits of the same kind, so this is asked of every bit, not only of the two
 * that were missing.
 *
 * Two questions, because a register is a claim and a fault is a fact:
 *
 *   the census	CR0's protection bits, all of CR4 and EFER's, read on every
 *		processor and compared with the boot processor's;
 *   the probes	on every processor, a store to a user page and a call into
 *		one, from the kernel and outside the access bracket, and a
 *		store inside the bracket to a user page mapped read-only.
 *		With SMAP the first store faults, with SMEP the call does,
 *		and with CR0.WP the last store does: without WP the kernel
 *		writes through a read-only mapping, and copyout() relies on
 *		that fault to break copy-on-write.
 *
 * Each application processor is asked alone, by a targeted cross-call, and
 * answers into its own slot.  Alone because trap_expect() holds one
 * expectation for the whole machine.
 */
#define CR_CENSUS_CR0	(CR0_PG | CR0_WP | CR0_NE | CR0_CD | CR0_NW	\
			 | CR0_EM | CR0_MP)
#define CR_CENSUS_EFER	(EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE)

/* Lower half, beyond the boot identity map and USER_TEST_VA: nobody's. */
#define CR_PROBE_VA	0x0000000200000000ULL

struct cr_seen {
	uint64_t	cr0, cr4, efer;
	int		answered;
	int		smap_fault, smep_fault, wp_fault;
};

static struct cr_seen cr_seen[SMP_MAX_CPUS];
static uint64_t cr_probe_root;		/* the scratch space every probe loads */
static uint64_t cr_probe_want;		/* SMEP|SMAP, as the boot processor set */
static int cr_probe_wp;			/* and CR0.WP */

static void cr_read_here(void *arg)
{
	struct cr_seen *s = arg;

	s->cr0 = read_cr0();
	s->cr4 = read_cr4();
	s->efer = rdmsr(MSR_EFER);
	s->answered = 1;
}

/*
 * The probes, on whichever processor runs this: load the scratch space, try
 * the store and the call under an expectation, put the processor's own space
 * back.  The page holds `xor %eax, %eax; ret', so a call that is allowed
 * returns 0, and one that faults resumes at trap_probe_faulted, which returns
 * 1 through the same return address.
 */
static void cr_probe_here(void *arg)
{
	struct cr_seen *s = arg;
	uint64_t own = read_cr3();
	int (*fetch)(void) = (int (*)(void))(uintptr_t) CR_PROBE_VA;

	write_cr3(cr_probe_root);

	if (cr_probe_want & CR4_SMAP) {
		trap_expect(T_PAGE_FAULT, (uint64_t)(uintptr_t)trap_probe_faulted);
		s->smap_fault = trap_probe_write(
			(volatile void *)(uintptr_t)(CR_PROBE_VA + 64));
		trap_expect_cancel();
	}
	if (cr_probe_want & CR4_SMEP) {
		trap_expect(T_PAGE_FAULT, (uint64_t)(uintptr_t)trap_probe_faulted);
		s->smep_fault = fetch();
		trap_expect_cancel();
	}
	if (cr_probe_wp) {
		pmap_user_access_begin();
		trap_expect(T_PAGE_FAULT, (uint64_t)(uintptr_t)trap_probe_faulted);
		s->wp_fault = trap_probe_write(	/* clear of the code */
			(volatile void *)(uintptr_t)(CR_PROBE_VA + PAGE_SIZE_4K
						     + 128));
		trap_expect_cancel();
		pmap_user_access_end();
	}

	write_cr3(own);
}

struct cr_bit_name {
	uint64_t	bit;
	const char	*name;
};

static const struct cr_bit_name cr0_names[] = {
	{ CR0_PG, "PG" }, { CR0_WP, "WP" }, { CR0_NE, "NE" }, { CR0_CD, "CD" },
	{ CR0_NW, "NW" }, { CR0_EM, "EM" }, { CR0_MP, "MP" }, { 0, 0 }
};

/*
 * Every bit SDM Vol. 3A (253668-093US) §2.5 defines, so that the census names
 * what it meets; it said "bit 3 bit 6" for DE and MCE on bare metal (#669).
 * AMD's CR4 (APM Vol. 2, 24593 Rev. 3.42, §3.1.3) is the same set less VMXE,
 * SMXE, KL and everything from PKS up, which it reserves.
 */
static const struct cr_bit_name cr4_names[] = {
	{ CR4_VME, "VME" }, { CR4_PVI, "PVI" }, { CR4_TSD, "TSD" },
	{ CR4_DE, "DE" }, { CR4_PSE, "PSE" }, { CR4_PAE, "PAE" },
	{ CR4_MCE, "MCE" }, { CR4_PGE, "PGE" }, { CR4_PCE, "PCE" },
	{ CR4_OSFXSR, "OSFXSR" }, { CR4_OSXMMEXCPT, "OSXMMEXCPT" },
	{ CR4_UMIP, "UMIP" }, { CR4_LA57, "LA57" }, { CR4_VMXE, "VMXE" },
	{ CR4_SMXE, "SMXE" }, { CR4_FSGSBASE, "FSGSBASE" },
	{ CR4_PCIDE, "PCIDE" }, { CR4_OSXSAVE, "OSXSAVE" }, { CR4_KL, "KL" },
	{ CR4_SMEP, "SMEP" }, { CR4_SMAP, "SMAP" }, { CR4_PKE, "PKE" },
	{ CR4_CET, "CET" }, { CR4_PKS, "PKS" }, { CR4_UINTR, "UINTR" },
	{ CR4_LASS, "LASS" }, { CR4_LAM_SUP, "LAM_SUP" }, { CR4_FRED, "FRED" },
	{ 0, 0 }
};

static const struct cr_bit_name efer_names[] = {
	{ EFER_SCE, "SCE" }, { EFER_LME, "LME" }, { EFER_LMA, "LMA" },
	{ EFER_NXE, "NXE" }, { 0, 0 }
};

/* Name every bit in `bits', the known ones by name. */
static void cr_put_bits(uint64_t bits, const struct cr_bit_name *names)
{
	for (unsigned b = 0; b < 64; b++) {
		const char *name = 0;

		if ((bits & (1ULL << b)) == 0)
			continue;
		for (unsigned i = 0; names[i].name != 0; i++)
			if (names[i].bit == (1ULL << b))
				name = names[i].name;
		kputs(" ");
		if (name != 0)
			kputs(name);
		else {
			kputs("bit ");
			kputdec(b);
		}
	}
}

/* What one register lacks and has, against the boot processor's. */
static void cr_put_diff(const char *reg, uint64_t diff, uint64_t boot,
			uint64_t here, const struct cr_bit_name *names)
{
	if (diff & boot) {
		kputs(": ");
		kputs(reg);
		kputs(" lacks");
		cr_put_bits(diff & boot, names);
	}
	if (diff & here) {
		kputs(": ");
		kputs(reg);
		kputs(" has, unlike the boot processor,");
		cr_put_bits(diff & here, names);
	}
}

/*
 * 🔴 THE SYSTEM-CALL REGISTERS AND THE LDT, AS EVERY PROCESSOR HOLDS THEM
 * (#781).
 *
 * syscall_init() runs on each processor and writes seven registers there --
 * STAR, LSTAR and FMASK, which the syscall path uses, and CSTAR and the three
 * SYSENTER ones, which it does not and which were left as reset or the
 * firmware had them until #781.  A register is a claim, so each processor is
 * asked for all seven and they are compared with what syscall_msrs_wanted()
 * says it writes: the writer's own description, not a copy of it.
 *
 * desc_activate() loads a null LDTR on each processor, and that one is asked
 * with a fault, because no register tells it apart from the LDT reset
 * leaves (sc_read_here()).
 *
 * CSTAR and IA32_SYSENTER_CS are printed as the boot processor read them.  A
 * line that said "as written" without the values would be the census
 * agreeing with itself.
 */
struct sc_seen {
	struct syscall_msrs	m;
	uint64_t		ldt_vector, ldt_error;	/* ~0: the load went through */
	int			answered;
};

static struct sc_seen sc_seen[SMP_MAX_CPUS];
static uint64_t sc_probe_root;	/* a space with nothing in the lower half */

/*
 * The selector the census loads: index 3 of the LDT, TI set, ring 0.  Its
 * error code is itself, 0x1c, since the ring bits are not part of one.
 */
#define SC_LDT_SELECTOR		0x1c

static void sc_read_here(void *arg)
{
	struct sc_seen *s = arg;
	uint64_t own = read_cr3();

	syscall_msrs_read(&s->m);

	/*
	 * And the LDT, which no register can answer for: sldt reads selector 0
	 * for the null LDTR desc_activate() loads and for the one reset leaves,
	 * whose hidden part is present with base 0.  So a load is tried through
	 * it, from a space that maps nothing in the lower half: through a null
	 * LDTR it is a general protection fault naming the selector, before any
	 * memory is read; through the reset one, a page fault at linear 0x18.
	 */
	write_cr3(sc_probe_root);
	trap_expect_either(T_GENERAL_PROTECTION, T_PAGE_FAULT,
			   (uint64_t)(uintptr_t)trap_probe_faulted);
	if (trap_probe_ldt(SC_LDT_SELECTOR)) {
		s->ldt_vector = trap_last()->vector;
		s->ldt_error = trap_last()->error;
	} else {
		s->ldt_vector = ~0UL;
		s->ldt_error = 0;
	}
	trap_expect_cancel();
	write_cr3(own);

	s->answered = 1;
}

static int sc_ldt_refused(const struct sc_seen *s)
{
	return s->ldt_vector == T_GENERAL_PROTECTION
	    && s->ldt_error == SC_LDT_SELECTOR;
}

static int sc_same(const struct syscall_msrs *a, const struct syscall_msrs *b)
{
	return a->star == b->star && a->lstar == b->lstar
	    && a->cstar == b->cstar && a->fmask == b->fmask
	    && a->sysenter_cs == b->sysenter_cs
	    && a->sysenter_esp == b->sysenter_esp
	    && a->sysenter_eip == b->sysenter_eip;
}

static void syscall_msrs_selftest(void)
{
	unsigned self = (unsigned) cpu_number();
	struct syscall_msrs want;
	unsigned asked = 0, differ = 0;
	pmap_t scratch = pmap_create(0);

	if (scratch == PMAP_NULL) {
		kputs("UrMach x86-64: no space for the system-call census, "
		      "NOT ASKED (#781)\r\n");
		return;
	}
	sc_probe_root = scratch->root_pa;
	syscall_msrs_wanted(&want);

	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		struct sc_seen *s = &sc_seen[cpu];

		if (cpu != self && !smp_is_online(cpu))
			continue;
		if (cpu == self)
			sc_read_here(s);
		else
			ipi_call_mask(1ULL << cpu, sc_read_here, s);
		asked++;

		if (s->answered && sc_same(&s->m, &want) && sc_ldt_refused(s))
			continue;
		differ++;
		kputs("UrMach x86-64: processor ");
		kputdec(cpu);
		if (!s->answered)
			kputs(": did not answer the census");
		if (s->answered && !sc_same(&s->m, &want)) {
			kputs(": its system-call registers are not what "
			      "syscall_init() writes: CSTAR ");
			kputhex64(s->m.cstar);
			kputs(", SYSENTER_CS ");
			kputhex64(s->m.sysenter_cs);
			kputs(", LSTAR ");
			kputhex64(s->m.lstar);
		}
		if (s->answered && !sc_ldt_refused(s)) {
			kputs(": a load through the LDT gave ");
			kputs(s->ldt_vector == ~0UL ? "no fault"
						    : trap_name(s->ldt_vector));
			kputs(", error ");
			kputhex64(s->ldt_error);
		}
		kputs(" — WRONG (#781)\r\n");
	}
	pmap_destroy(scratch);

	kputs("UrMach x86-64: CSTAR ");
	kputhex64(sc_seen[self].m.cstar);
	kputs(sc_seen[self].m.cstar == (uint64_t)(uintptr_t)syscall_compat_entry
	      ? " (syscall_compat_entry)" : " (not syscall_compat_entry)");
	kputs(", SYSENTER_CS ");
	kputhex64(sc_seen[self].m.sysenter_cs);
	kputs(", with STAR, LSTAR, FMASK and SYSENTER's ESP and EIP, and a "
	      "load through the LDT refused with ");
	kputs(sc_seen[self].ldt_vector == ~0UL
	      ? "no fault" : trap_name(sc_seen[self].ldt_vector));
	kputs(" ");
	kputhex64(sc_seen[self].ldt_error);
	kputs(", on ");
	kputdec(asked);
	kputs(differ == 0
	      ? " processors: each holds what syscall_init() writes, and none "
		"has an LDT\r\n"
	      : " processors: not on every one, WRONG (#781)\r\n");
}

static void control_regs_selftest(void)
{
	unsigned self = (unsigned) cpu_number();	/* by number (#663) */
	struct cr_seen boot;
	unsigned asked = 1, differ = 0, unenforced = 0, judged = 0;
	pmap_t scratch;
	uint64_t frame;
	uint8_t *code;

	cr_read_here(&boot);
	cr_probe_want = boot.cr4 & (CR4_SMEP | CR4_SMAP);
	cr_probe_wp = (boot.cr0 & CR0_WP) != 0;

	/* The census. */
	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		struct cr_seen *s;
		uint64_t d0, d4, de;

		if (cpu == self || !smp_is_online(cpu))
			continue;
		s = &cr_seen[cpu];
		ipi_call_mask(1ULL << cpu, cr_read_here, s);
		asked++;

		d0 = (s->cr0 ^ boot.cr0) & CR_CENSUS_CR0;
		d4 = s->cr4 ^ boot.cr4;
		de = (s->efer ^ boot.efer) & CR_CENSUS_EFER;
		if (!s->answered || (d0 | d4 | de) == 0)
			continue;

		differ++;
		kputs("UrMach x86-64: processor ");
		kputdec(cpu);
		cr_put_diff("CR0", d0, boot.cr0, s->cr0, cr0_names);
		cr_put_diff("CR4", d4, boot.cr4, s->cr4, cr4_names);
		cr_put_diff("EFER", de, boot.efer, s->efer, efer_names);
		kputs(" — WRONG (#639)\r\n");
	}

	kputs("UrMach x86-64: CR0, CR4 and EFER on ");
	kputdec(asked);
	kputs(differ == 0 ? " processors: each carries the boot processor's bits\r\n"
			  : " processors: some differ from the boot processor's, WRONG (#639)\r\n");

	if (cr_probe_want == 0 && !cr_probe_wp) {
		kputs("UrMach x86-64: neither SMEP, SMAP nor CR0.WP is on the boot "
		      "processor, so no processor can be asked to enforce them "
		      "(#639)\r\n");
		return;
	}

	/*
	 * The probes: one user page, executable, and the same frame again
	 * one page up, read-only, in a space of its own.
	 */
	frame = boot_frame_alloc();
	scratch = pmap_create(0);
	if (frame == 0 || scratch == PMAP_NULL
	    || pmap_enter(scratch, CR_PROBE_VA, frame, VM_PROT_READ
			  | VM_PROT_WRITE | VM_PROT_EXECUTE, 0) != PMAP_MAP_OK
	    || pmap_enter(scratch, CR_PROBE_VA + PAGE_SIZE_4K, frame,
			  VM_PROT_READ, 0) != PMAP_MAP_OK) {
		kputs("UrMach x86-64: no scratch space for the SMEP and SMAP "
		      "probes — NOT ASKED (#639)\r\n");
		if (scratch != PMAP_NULL)
			pmap_destroy(scratch);
		if (frame != 0)
			boot_frame_free(frame);
		return;
	}
	code = (uint8_t *)(uintptr_t) phys_to_direct(frame);
	code[0] = 0x31;		/* xor %eax, %eax */
	code[1] = 0xc0;
	code[2] = 0xc3;		/* ret */
	cr_probe_root = scratch->root_pa;

	cr_probe_here(&boot);
	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		if (cpu == self || !smp_is_online(cpu))
			continue;
		ipi_call_mask(1ULL << cpu, cr_probe_here, &cr_seen[cpu]);
	}

	/*
	 * 🔴 THE BOOT PROCESSOR IS JUDGED TOO (#664).  The online mask names the
	 * processors that reported in, and this one never does -- its bit is
	 * kept apart (smp_answering_set()) -- so a loop that asked the mask
	 * alone skipped the processor every other one is compared with, while
	 * the summary below counted it.  And the summary counts what was
	 * judged, not what was asked.
	 */
	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		struct cr_seen *s = cpu == self ? &boot : &cr_seen[cpu];

		if (cpu != self && !smp_is_online(cpu))
			continue;
		judged++;
		if (((cr_probe_want & CR4_SMAP) && !s->smap_fault)
		    || ((cr_probe_want & CR4_SMEP) && !s->smep_fault)
		    || (cr_probe_wp && !s->wp_fault)) {
			unenforced++;
			kputs("UrMach x86-64: processor ");
			kputdec(cpu);
			if ((cr_probe_want & CR4_SMAP) && !s->smap_fault)
				kputs(" stored to a user page,");
			if ((cr_probe_want & CR4_SMEP) && !s->smep_fault)
				kputs(" ran code from a user page,");
			if (cr_probe_wp && !s->wp_fault)
				kputs(" wrote through a read-only mapping,");
			kputs(" without a fault — WRONG (#639)\r\n");
		}
	}

	kputs("UrMach x86-64: SMEP ");
	kputs((cr_probe_want & CR4_SMEP) ? "on" : "not offered");
	kputs(", SMAP ");
	kputs((cr_probe_want & CR4_SMAP) ? "on" : "not offered");
	kputs(", CR0.WP ");
	kputs(cr_probe_wp ? "on" : "off");
	kputs(" — probed on ");
	kputdec(judged);
	kputs(unenforced == 0
	      ? " processors: every probe faulted on every one\r\n"
	      : " processors: not enforced on some, WRONG (#639)\r\n");

	pmap_remove(scratch, CR_PROBE_VA, CR_PROBE_VA + 2 * PAGE_SIZE_4K);
	pmap_destroy(scratch);
	boot_frame_free(frame);
}

/*
 * 🔴 A SPLIT WITH GLOBAL PAGES ON (#437).
 *
 * The direct map's leaves are global, so a processor that has used one keeps
 * its large translation across every CR3 load.  Splitting that large page and
 * then narrowing one of its small pages is only real if the split's flush took
 * the large translation off every processor -- a CR3 reload does not, and a
 * processor that kept it would still write where the table now says it may
 * not.  #437's body names the place this matters most: W^X narrowed after a
 * split, looking applied while not being applied.
 *
 * So: every processor writes a page of the direct map that sits in a large
 * leaf, which leaves the large, global, writable and dirty translation in its
 * TLB -- dirty, so that a later write through it needs no walk: the direct
 * map's leaves are made without the dirty bit, and through a 2 MiB leaf
 * nobody had written a write would walk again and fault whatever the split's
 * flush did.  The boot processor splits the large page down to 4 KiB and
 * narrows that one page to read-only WITHOUT telling anyone -- an invlpg
 * anywhere inside the large page would discard the large translation by
 * itself and hide a broken split flush; and every other processor then
 * writes the page.  Each must fault.  The page is a frame of this test's own,
 * so nothing else is denied anything meanwhile.
 *
 * ⚠️ NOT THE BOOT PROCESSOR, WHICH NARROWS THE PAGE ITSELF.  Its write comes
 * right after its own store to the entry, and the page walker reads the
 * tables from the cache, not from the store buffer: a write executed ahead
 * can walk the old, writable entry and cache a new translation of it: until
 * the invalidation, the processor "may use translations based on either the
 * old value or the new value" (SDM Vol. 3A 253668-093US 5.10.4.4, and
 * 5.10.2.3 on what it may cache).  It wrote through in 2 boots of 2 under KVM
 * on victus and 1 of 2 on OMEGA, the others faulting every time.  The others
 * are asked by an interrupt sent after the store, which they cannot see before
 * it, and they are where a large global translation that outlived the split's
 * flush shows: with the flush taken out
 * (ablations/437-flush-keeps-globals.patch) processors 1 to 7 wrote on omen's
 * metal.
 *
 * ⚠️ AND ONLY WHERE A TLB KEEPS WHAT THE QUESTION NEEDS KEPT.  TCG reloads its
 * whole TLB on every CR3 write, global or not.  With the flush taken out the
 * probe said WRONG on omen's metal (i7-7700HQ, one boot), under KVM on victus
 * (Ryzen 5 5600H, 4 boots of 4, on AC at about 3.9 GHz) and on one of GitHub's
 * Xeon Platinum 8573C (processors 1 and 2 of 3), and in none of 6 boots under
 * KVM on OMEGA (i9-13900K) and omen, nor of 3 on GitHub's EPYC 7763, nor of 4
 * more on victus on 13/10, on battery at 2.1 GHz (two each at a42a0390 and
 * b91b43c7, before the 4 KiB question below, which there and then caught it
 * in 2 of 2 with nobody held): a CR3 load "may invalidate TLB
 * entries for global pages" (5.10.4.1), and a hypervisor may empty a vCPU's
 * TLB between two interrupts -- KVM empties it whenever a vCPU runs on
 * another core than the one it last ran on: on Intel by a flush request
 * (vmx_vcpu_load_vmcs()), on AMD by a new ASID (pre_svm_run(); Linux's
 * arch/x86/kvm at 7bb6284aa7b3), which a vCPU halted between two cross-calls
 * may well be.  Those numbers are from before the other processors were held
 * awake for the probe (smp_hold_awake()), which makes the move much rarer and
 * does not forbid it: a spinning vCPU can still be preempted and moved.
 * Held, it said WRONG in 2 boots of 2 under KVM on OMEGA, every processor in
 * both questions; on victus in 2 of 2, every processor in the 4 KiB question
 * and two or three of three in the large; on GitHub's EPYC 7763 and 9V74 in
 * 4 of 4, every processor in the 4 KiB question and 4 of 12 in the large (run
 * 38381876377).  Where a processor lost the entry on its own,
 * its fault says nothing.  So the question is asked again on the 4 KiB leaf
 * the split left -- each processor writes it, the boot processor makes the
 * whole-TLB flush a split makes, narrows the page, told to nobody, and each
 * writes it again, which must fault -- and then once more with a bare CR3
 * reload in the flush's place: the flush that keeps global entries, done on
 * purpose, the very one the ablation leaves in the split.  A write that goes
 * through there is a global entry kept across a CR3 reload, where a flush
 * that left one would have shown; a fault is none kept, and that processor's
 * faults are not counted.  If no processor kept one, NOT ASKED.  The control
 * is a 4 KiB round and not a large one because it must narrow the page it
 * asks about, and a large leaf of the direct map is other memory too; so it
 * judges the 4 KiB question only -- before the hold, on victus, the 4 KiB
 * entry outlived a bare reload in rounds where the large one did not outlive
 * the split's.  The large question's faults are therefore said, and not
 * judged: its line says "which no control judges".  A write through either
 * narrowed page is WRONG wherever it happens.
 */
static volatile uint64_t gs_va;

static void gs_warm_here(void *arg)
{
	(void) arg;
	*(volatile uint32_t *)(uintptr_t) gs_va = 0;
}

/* The flush that keeps global entries (5.10.4.1), on purpose. */
static void gs_reload_here(void *arg)
{
	(void) arg;
	write_cr3(read_cr3());
}

static void gs_probe_here(void *arg)
{
	int *faulted = arg;

	trap_expect(T_PAGE_FAULT, (uint64_t)(uintptr_t)trap_probe_faulted);
	*faulted = trap_probe_write((volatile void *)(uintptr_t) gs_va);
	trap_expect_cancel();
}

/*
 * One round on the probe's 4 KiB leaf: every other processor writes the page;
 * then the whole-TLB flush a split makes, everywhere, or a bare CR3 reload on
 * each; the boot processor narrows the page, told to nobody, and each writes
 * it again.  faulted[cpu] says whose write faulted.  The page is writable
 * again, and said, when it returns.
 */
static void gs_round(unsigned self, pt_entry_t *leaf, int split_flush,
		     int *faulted)
{
	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		if (cpu == self || !smp_is_online(cpu))
			continue;
		ipi_call_mask(1ULL << cpu, gs_warm_here, 0);
	}
	if (split_flush)
		tlb_flush_all(PMAP_NULL);
	else {
		for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
			if (cpu == self || !smp_is_online(cpu))
				continue;
			ipi_call_mask(1ULL << cpu, gs_reload_here, 0);
		}
		gs_reload_here(0);	/* the boot processor's half too */
	}
	atomic_store64((volatile uint64_t *) leaf, *leaf & ~INTEL_PTE_WRITE);
	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		if (cpu == self || !smp_is_online(cpu))
			continue;
		ipi_call_mask(1ULL << cpu, gs_probe_here, &faulted[cpu]);
	}
	atomic_store64((volatile uint64_t *) leaf, *leaf | INTEL_PTE_WRITE);
	tlb_flush_range(PMAP_NULL, gs_va, PAGE_SIZE_4K);
}

static void global_split_ask(void)
{
	unsigned self = (unsigned) cpu_number();	/* by number (#663) */
	uint64_t root = pmap_kernel()->root_pa, size = 0, frame;
	int faulted[SMP_MAX_CPUS] = { 0 }, lost[SMP_MAX_CPUS] = { 0 };
	unsigned asked = 0, through = 0, kept = 0;
	pt_entry_t *leaf;
	int large;

	if ((read_cr4() & CR4_PGE) == 0) {
		kputs("UrMach x86-64: global pages are off, so a split cannot "
		      "leave a global translation behind — NOT ASKED (#437)\r\n");
		return;
	}
	frame = boot_frame_alloc();
	if (frame == 0) {
		kputs("UrMach x86-64: no frame for the global split probe — "
		      "NOT ASKED (#437)\r\n");
		return;
	}
	gs_va = phys_to_direct(frame);
	leaf = pmap_walk(root, gs_va, &size);
	if (leaf == PT_ENTRY_NULL) {
		kputs("UrMach x86-64: the probe's frame has no entry in the "
		      "direct map — NOT ASKED (#437)\r\n");
		boot_frame_free(frame);
		return;
	}

	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++)
		if (cpu != self && smp_is_online(cpu))
			asked++;
	if (asked == 0) {
		kputs("UrMach x86-64: no processor online besides the one that "
		      "would narrow the page, and it cannot judge itself — NOT "
		      "ASKED (#437)\r\n");
		boot_frame_free(frame);
		return;
	}

	large = size != PAGE_SIZE_4K;
	if (!large)
		kputs("UrMach x86-64: the direct map is already 4 KiB under the "
		      "probe's frame: no large translation to keep, so only the "
		      "4 KiB question is asked (#437)\r\n");
	else {
		/* Every other processor caches the large global translation, dirty. */
		for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
			if (cpu == self || !smp_is_online(cpu))
				continue;
			ipi_call_mask(1ULL << cpu, gs_warm_here, 0);
		}

		/* Down to 4 KiB: each split flushes every processor's TLB. */
		while (size != PAGE_SIZE_4K
		       && pmap_split_page(PMAP_NULL, gs_va) != 0)
			(void) pmap_walk(root, gs_va, &size);
		leaf = pmap_walk(root, gs_va, &size);
		if (leaf == PT_ENTRY_NULL || size != PAGE_SIZE_4K) {
			kputs("UrMach x86-64: the probe's page did not split to "
			      "4 KiB — WRONG (#437)\r\n");
			boot_frame_free(frame);
			return;
		}

		/* Narrowed, and told to nobody. */
		atomic_store64((volatile uint64_t *) leaf,
			       *leaf & ~INTEL_PTE_WRITE);
		for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
			if (cpu == self || !smp_is_online(cpu))
				continue;
			ipi_call_mask(1ULL << cpu, gs_probe_here, &faulted[cpu]);
		}

		/* Writable again, and this time said. */
		atomic_store64((volatile uint64_t *) leaf,
			       *leaf | INTEL_PTE_WRITE);
		tlb_flush_range(PMAP_NULL, gs_va, PAGE_SIZE_4K);

		for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
			if (cpu == self || !smp_is_online(cpu) || faulted[cpu])
				continue;
			through++;
			kputs("UrMach x86-64: processor ");
			kputdec(cpu);
			kputs(" wrote a page narrowed after its large page was "
			      "split: the large global translation outlived the "
			      "split's flush — WRONG (#437)\r\n");
		}
	}

	/*
	 * The question again on the 4 KiB leaf, across the split's own flush;
	 * then the same round with a bare CR3 reload instead, which says who
	 * could have answered it.
	 */
	gs_round(self, leaf, 1, faulted);
	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		if (cpu == self || !smp_is_online(cpu) || faulted[cpu])
			continue;
		through++;
		kputs("UrMach x86-64: processor ");
		kputdec(cpu);
		kputs(" wrote a page narrowed after the whole-TLB flush a split "
		      "makes: a global entry outlived it — WRONG (#437)\r\n");
	}
	gs_round(self, leaf, 0, lost);
	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++)
		if (cpu != self && smp_is_online(cpu) && !lost[cpu])
			kept++;

	kputs("UrMach x86-64: a page narrowed after a split, with global pages "
	      "on, on ");
	kputdec(asked);
	kputs(" processors besides the one that narrowed it");
	if (through != 0)
		kputs(": some wrote through, WRONG (#437)\r\n");
	else if (kept == 0)
		kputs(": none keeps a global entry across a bare CR3 reload, so "
		      "a flush that leaves them could not show here — NOT ASKED "
		      "(#437)\r\n");
	else {
		kputs(", ");
		kputdec(kept);
		kputs(" of them keeping a global entry across a bare CR3 reload: "
		      "every write faulted");
		kputs(large ? ", the large page's too, which no control judges\r\n"
		      : "\r\n");
	}
	boot_frame_free(frame);
}

/* The other processors awake throughout, so that their TLBs are theirs. */
static void global_split_selftest(void)
{
	smp_hold_awake(1);
	global_split_ask();
	smp_hold_awake(0);
}

/*
 * 🔴 WHAT A PCID KEEPS, AND WHAT IT MUST NOT (#412).
 *
 * With PCID a switch keeps the entries of the space it leaves, so two things
 * that used to come free now have to be earned.  Each is asked of one
 * processor, X, with two spaces that map the same address to frames of their
 * own.  X is an application processor driven by targeted cross-calls, or, with
 * one processor online, the boot processor itself, whose steps then run in
 * place (xs_run_on()).  A control that makes on this processor the
 * invalidations the question made here must not do so when X is this
 * processor, since they would be X's own: that is why [3] has a control of its
 * own then (pcid_ask_alone()), while [1]'s invalidations of XS_VA, made with X
 * in S2, reach S2's PCID alone and leave the entry S1's holds.
 *
 *   [1] a space changed while X only CACHES it.  X enters S2, then S1,
 *	 where it reads the page, then S2 again, and the boot processor then
 *	 points S1's page at a third frame.  X is no longer in S1's cpus_using,
 *	 so the shootdown does not interrupt it; S1's generation moves on
 *	 instead.  Back in S1, X must read the third frame -- S1's old one means
 *	 a translation kept across a change it was never told of.  Then the
 *	 same round once more with the change told to nobody -- S1's entry
 *	 rewritten in place, its generation left -- where X must read the
 *	 third frame still if it kept the entry: only then is [1]'s answer one
 *	 a missing flush could have changed, and otherwise it is NOT ASKED.
 *	 X spins between its cross-calls instead of halting (smp_hold_awake()),
 *	 as the global split probe's processors do.
 *	 ⚠️ S2 comes first so that X leaves S1 for a space that still holds its
 *	 PCID, a switch that discards nothing.  A CR3 load that discards one
 *	 PCID "may invalidate TLB entries ... associated with PCIDs other than
 *	 the PCID it is establishing" (SDM Vol. 3A 253668-093US 5.10.4.1), and
 *	 S2 taking its slot between the read and the return was such a load: it
 *	 could discard S1's entry by itself and hide a missing flush.  In that
 *	 order 412-gen-check went uncaught in 4 boots of 4 on GitHub's AMD EPYC
 *	 runners (run 38370713633); in this one the 9V74 and the Xeon 8573C
 *	 caught it and the 7763 did not, in 2 boots of 2 (run 38381876377),
 *	 which is what the control and the hold answer.
 *   [2] a PCID changing hands.  X reads S1's page again, leaving S1's entry
 *	 under S1's PCID; then, on X, S2 loses its slot and the next miss is
 *	 aimed at S1's.  X enters S2, which takes S1's PCID: S2 must read its
 *	 own frame.  S1's frame is one address space reading another's memory.
 *	 With nine spaces this happens by itself once eight PCIDs are taken;
 *	 the boot's pool of spaces holds fewer, so the eviction is aimed, and
 *	 pmap_cr3_for() takes the same miss either way.
 *
 *   [3] a kernel page changed while X is in another space.  X reads a page
 *	 of the kernel half in S1, moves to S2, and the boot processor remaps
 *	 the page, its shootdown's invlpg running on X under S2's PCID; back in
 *	 S1, which keeps what it finds, X must read the new frame.  The kernel's
 *	 leaves are global, so one invlpg reaches every PCID -- where global
 *	 pages are on (pmap_enable_pcid() refuses PCID without them) and the
 *	 processor's INVLPG does what the SDM says (pmap_pcid_erratum()).  Its
 *	 control is the same round with the remap told to nobody and every
 *	 invalidation the remap made, X's aimed at the next page.  With one
 *	 processor online it is asked all the same, of the boot processor
 *	 itself (pcid_ask_alone()).
 *
 * Each answer that comes out right is judged by a control of its own shape
 * (xs_control_said()): only where an entry kept through the round would have
 * shown is it a PASS, and otherwise NOT ASKED.  Without PCID every switch
 * discards everything and none of the three can arise: NOT ASKED.
 * ablations/412-gen-check.patch must make [1] say WRONG,
 * ablations/412-reuse-keeps.patch [2], and ablations/412-pcid-without-pge.patch
 * [3] under QEMU's -cpu max,-pge, each where an entry outlives its round (and
 * where none does, the controls say NOT ASKED): the first two under KVM or on
 * the metal, the third under KVM only, since on the metal PGE cannot be hidden
 * and there the patch changes nothing.  None of them under TCG, which has no
 * PCID.
 */
#define XS_VA		0x0000000300000000ULL	/* lower half, nobody else's */
#define XS_KVA		(KERNEL_HEAP_BASE + 0x400000ULL)	/* [3]: unclaimed at boot */
#define XS_MARK(i)	(0x5143a000ULL + (uint64_t)(i))

struct xs_step {
	pmap_t		space;
	int		read;
	pmap_t		evict_from;	/* [2]: this space's slot is the next miss's */
	pmap_t		forget;		/* [2]: and this one's slot is cleared */
	int		reload;		/* [2]'s control: CR3 again, with NOFLUSH */
	uint64_t	va;		/* what to read: XS_VA, or [3]'s XS_KVA */
	uint64_t	seen;
};

/* The slot `space' holds on this processor, or PCID_SLOTS. */
static unsigned xs_slot_of(struct percpu *pc, pmap_t space)
{
	unsigned s;

	for (s = 0; s < PCID_SLOTS; s++)
		if (pc->pcid_slot[s].ctx_id == space->ctx_id)
			break;
	return s;
}

/* On X: aim the eviction if asked, enter the space, read the page if asked. */
static void xs_step_here(void *arg)
{
	struct xs_step *st = arg;
	struct percpu *pc = percpu();
	unsigned s;

	if (st->forget != PMAP_NULL
	    && (s = xs_slot_of(pc, st->forget)) < PCID_SLOTS)
		pc->pcid_slot[s].ctx_id = 0;
	if (st->evict_from != PMAP_NULL
	    && (s = xs_slot_of(pc, st->evict_from)) < PCID_SLOTS)
		pc->pcid_victim = s;

	pmap_activate(st->space);
	if (st->reload)
		write_cr3(read_cr3() | CR3_NOFLUSH);
	if (st->read) {
		pmap_user_access_begin();
		st->seen = *(volatile uint64_t *)(uintptr_t) st->va;
		pmap_user_access_end();
	}
}

/*
 * On X: by cross-call, or right here when X is this processor -- with one
 * processor online it is, and [1] and [2] are asked of it all the same.
 */
static void xs_run_on(uint32_t x, struct xs_step *st)
{
	if (x == (uint32_t) cpu_number())
		xs_step_here(st);
	else
		ipi_call_mask(1ULL << x, xs_step_here, st);
}

static uint64_t xs_on(uint32_t x, pmap_t space, int read, pmap_t evict_from,
		      pmap_t forget)
{
	struct xs_step st = { space, read, evict_from, forget, 0, XS_VA, 0 };

	xs_run_on(x, &st);
	return st.seen;
}

/* [2]'s control: X in `space' already, CR3 loaded again with NOFLUSH, a read. */
static uint64_t xs_reload_on(uint32_t x, pmap_t space)
{
	struct xs_step st = { space, 1, PMAP_NULL, PMAP_NULL, 1, XS_VA, 0 };

	xs_run_on(x, &st);
	return st.seen;
}

/* [3]: X into `space', and a read of the kernel page XS_KVA. */
static uint64_t xs_kread_on(uint32_t x, pmap_t space)
{
	struct xs_step st = { space, 1, PMAP_NULL, PMAP_NULL, 0, XS_KVA, 0 };

	xs_run_on(x, &st);
	return st.seen;
}

/*
 * [3]'s control, on every processor but this one: the invlpg the question's
 * shootdown ran there, and on X the same aimed at the page next to it.
 */
struct xs_aim {
	uint32_t	x;
	uint64_t	va;
};

static void xs_aim_here(void *arg)
{
	const struct xs_aim *a = arg;

	invlpg((uint32_t) cpu_number() == a->x ? a->va + PAGE_SIZE_4K : a->va);
}

/* Every online processor but `self', by number (#663). */
static uint64_t xs_others(uint32_t self)
{
	uint64_t m = 0;
	unsigned i;

	for (i = 0; i < smp_cpu_count(); i++)
		if (i != self && smp_is_online(i))
			m |= 1ULL << i;
	return m;
}

/* Nothing: a processor that ran it is awake for the rounds that follow. */
static void xs_wake_here(void *arg)
{
	(void) arg;
}

/* [3] with one processor online: this one into `space', reading if asked. */
static uint64_t xs_alone(struct xs_step *st, pmap_t space, int read)
{
	st->space = space;
	st->read = read;
	st->seen = 0;
	xs_step_here(st);
	return st->seen;
}

/*
 * The rest of a [1], [2] or [3] line whose question was answered right --
 * `right' says how -- then what its control read, and so whether that answer
 * could have been otherwise.  `missing' is what the defect would leave out: a
 * discard for [1] and [2], an invalidation for [3].
 * `stale' is the frame an entry kept would give, `fresh' the one written in
 * place; 0 is a control that could not run.
 */
static void xs_control_said(const char *right, const char *missing,
			    uint64_t kept, uint64_t stale, uint64_t fresh)
{
	kputs(right);
	kputs("; the round told nobody read ");
	kputhex64(kept);
	if (kept == stale)
		kputs(", an entry kept through it — PASS (#412)\r\n");
	else if (kept == fresh) {
		kputs(", no entry kept through it, so a missing ");
		kputs(missing);
		kputs(" could not show — NOT ASKED (#412)\r\n");
	} else if (kept == 0)
		kputs(", nothing: no control ran — NOT ASKED (#412)\r\n");
	else
		kputs(", neither frame — WRONG (#412)\r\n");
}

/* [3]'s line: what X read back in S1, then what its control read. */
static void xs_said3(uint32_t x, uint64_t seen, uint64_t kept)
{
	kputs("pcid_test: [3] a kernel page remapped while processor ");
	kputdec(x);
	kputs(" was in another space reads ");
	kputhex64(seen);
	if (seen == XS_MARK(3))
		kputs(", its OLD frame there: the invalidation did not reach "
		      "the other space's PCID — WRONG (#412)\r\n");
	else if (seen != XS_MARK(4))
		kputs(", neither frame — WRONG (#412)\r\n");
	else
		xs_control_said(", its new frame", "invalidation", kept,
				XS_MARK(4), XS_MARK(3));
}

/*
 * [3] with one processor online.  What it asks is whether an invalidation made
 * under one PCID reaches the entry another PCID keeps, which happens on the one
 * processor holding both, and the defect it looks for -- PCID without global
 * pages -- is whole on a uniprocessor.  So this processor is X: it reads the
 * kernel page in S1, moves to S2, remaps it -- with nobody else online the
 * shootdown is tlb_flush_kernel_here() here, the invlpg under S2's PCID -- and
 * reads it back in S1.  Its control is the same round with the remap told to
 * nobody, and in its place a real remap of the page next to it -- the same
 * pmap_enter(), its walks, pv entries and two invlpgs, one page over -- so that
 * whatever the question's remap does to this processor's TLB besides
 * invalidating XS_KVA, the control does as well, and a TLB that lets an entry
 * go for that can only make the answer NOT ASKED, never a PASS.  So do its
 * CR3 loads: S2 is entered once before the question, and after the question's
 * first read every switch of either arm is a NOFLUSH load of a current slot.
 *
 * [1] and [2] need no second processor either, and are asked of this one in
 * pcid_ask(), which makes it X (xs_run_on()): [2] runs on X alone, and [1]'s
 * change is made while this processor is parked in S2, where S1's empty set
 * sends its shootdown nowhere and leaves the discard to S1's generation.  [3]
 * is asked here because pcid_ask()'s control makes the remap's invalidations
 * of XS_KVA on this processor, which with X this processor would be X's own.
 *
 * ⚠️ Under KVM on OMEGA (i9-13900K) the control finds nothing kept, in every
 * boot: a software walk of the kernel's tables made here while in S2 --
 * pmap_walk(), loads through the direct map and nothing else -- takes the 4 KiB
 * global entry X made in S1 with it, as three experiments on 13/10 showed (a
 * write of the leaf from S2 did not, the walk alone did).  The question's
 * pmap_enter() walks the same way, so its new frame proves nothing there, and
 * NOT ASKED is the answer.  An entry that is not global survives the same
 * steps, which is how ablations/412-pcid-without-pge.patch is caught at -smp 1
 * all the same (2 of 2).  Why the walk takes it is not known: processors
 * "may invalidate any TLB entry at any time" (SDM Vol. 3A 253668-093US
 * 5.10.2.2), and nothing here relies on keeping one.
 */
static void pcid_ask_alone(uint32_t self)
{
	struct xs_step st = { PMAP_NULL, 0, PMAP_NULL, PMAP_NULL, 0, XS_KVA, 0 };
	pmap_t s1 = pmap_create(0), s2 = pmap_create(0);
	/*
	 * The next page's two frames first.  Whenever X forms XS_KVA's entry
	 * the next page maps g0, and with frames handed out in a row, up or
	 * down, g0 follows neither of XS_KVA's: an AMD processor may keep
	 * contiguous 4 KiB pages in one TLB entry, and the control's
	 * invalidations of the next page would then reach XS_KVA's.  (After
	 * the control's remap the next page may follow XS_KVA's frame, but
	 * nothing translates either page before the control's read, and a
	 * shared entry could only make the answer NOT ASKED.)
	 */
	uint64_t g0 = boot_frame_alloc(), g1 = boot_frame_alloc();
	uint64_t f3 = boot_frame_alloc(), f4 = boot_frame_alloc();
	uint64_t seen, kept = 0;
	pt_entry_t *leaf, was;
	int kmapped = 0, gmapped = 0;

	if (f3 != 0)
		*(volatile uint64_t *)(uintptr_t) phys_to_direct(f3) = XS_MARK(3);
	if (f4 != 0)
		*(volatile uint64_t *)(uintptr_t) phys_to_direct(f4) = XS_MARK(4);
	if (s1 != PMAP_NULL && s2 != PMAP_NULL && f3 != 0 && f4 != 0
	    && pmap_enter(pmap_kernel(), XS_KVA, f3,
			  VM_PROT_READ | VM_PROT_WRITE, 0) == PMAP_MAP_OK)
		kmapped = 1;
	if (kmapped && g0 != 0 && g1 != 0
	    && pmap_enter(pmap_kernel(), XS_KVA + PAGE_SIZE_4K, g0,
			  VM_PROT_READ | VM_PROT_WRITE, 0) == PMAP_MAP_OK)
		gmapped = 1;

	if (!gmapped)
		kputs("pcid_test: [3] NOT ASKED — could not build the two "
		      "spaces or map the kernel pages (#412)\r\n");
	else {
		/*
		 * S2 first, as [1] enters it: the question then leaves S1 for a
		 * space that still holds its PCID, a NOFLUSH load as the
		 * control's is.  S2 taking its slot between the read and the
		 * return was a load that discards a PCID and "may invalidate TLB
		 * entries ... associated with PCIDs other than the PCID it is
		 * establishing" (SDM Vol. 3A 253668-093US 5.10.4.1): it could
		 * take S1's entry by itself, the question would read the new
		 * frame, and the control, which never made that load, would keep
		 * the entry and call the answer a PASS -- with PCID on and the
		 * global bit meaning nothing, the defect this question is for
		 * (the cloud audit of 14/10).
		 */
		(void) xs_alone(&st, s2, 0);
		(void) xs_alone(&st, s1, 1);
		(void) xs_alone(&st, s2, 0);
		(void) pmap_enter(pmap_kernel(), XS_KVA, f4,
				  VM_PROT_READ | VM_PROT_WRITE, 0);
		seen = xs_alone(&st, s1, 1);

		(void) xs_alone(&st, s2, 0);
		leaf = pmap_walk(pmap_kernel()->root_pa, XS_KVA, 0);
		if (leaf != PT_ENTRY_NULL) {
			was = *leaf;
			atomic_store64((volatile uint64_t *) leaf,
				       (was & ~INTEL_PTE_PFN) | f3);
			(void) pmap_enter(pmap_kernel(), XS_KVA + PAGE_SIZE_4K,
					  g1, VM_PROT_READ | VM_PROT_WRITE, 0);
			kept = xs_alone(&st, s1, 1);
			atomic_store64((volatile uint64_t *) leaf, was);
		}
		pmap_activate(pmap_kernel());
		xs_said3(self, seen, kept);
	}

	if (s1 != PMAP_NULL)
		pmap_destroy(s1);
	if (s2 != PMAP_NULL)
		pmap_destroy(s2);
	if (kmapped)
		pmap_remove(pmap_kernel(), XS_KVA,
			    XS_KVA + (gmapped ? 2 : 1) * PAGE_SIZE_4K);
	if (f3 != 0)
		boot_frame_free(f3);
	if (f4 != 0)
		boot_frame_free(f4);
	if (g0 != 0)
		boot_frame_free(g0);
	if (g1 != 0)
		boot_frame_free(g1);
}

static void pcid_ask(void)
{
	pmap_t s1 = PMAP_NULL, s2 = PMAP_NULL, s3 = PMAP_NULL;
	uint64_t frame[7] = { 0 }, seen, kept;
	pt_entry_t *leaf, was;
	int kmapped = 0, alone;
	uint32_t self = (uint32_t) cpu_number(), x = SMP_MAX_CPUS;	/* by number (#663) */
	unsigned i;

	if (pmap_pcid_mode == PMAP_PCID_OFF) {
		kputs("pcid_test: NOT ASKED — no PCID here: every switch "
		      "discards everything, so nothing can be kept (#412)\r\n");
		return;
	}
	for (i = 0; i < smp_cpu_count(); i++)
		if (i != self && smp_is_online(i)) {
			x = i;
			break;
		}
	/*
	 * With one processor online it is X itself: [1] and [2] run here
	 * (xs_run_on()), and [3], which needs a control of its own then, is
	 * pcid_ask_alone()'s, asked once this is undone.
	 */
	alone = x == SMP_MAX_CPUS;
	if (alone)
		x = self;

	/*
	 * Every other processor through one empty cross-call first.  One that
	 * halted before the hold was taken sees the hold only when it next
	 * wakes, and [3]'s shootdown would be that wake-up: in [3]'s question
	 * and not in its control, every halted vCPU woken at once on a host
	 * that may then move X's.  Awake from here on, they spin through every
	 * round alike.
	 */
	ipi_call_mask(xs_others(self), xs_wake_here, (void *) 0);

	for (i = 0; i < 7; i++) {
		frame[i] = boot_frame_alloc();
		if (frame[i] != 0)
			*(volatile uint64_t *)(uintptr_t) phys_to_direct(frame[i])
				= XS_MARK(i);
	}
	s1 = pmap_create(0);
	s2 = pmap_create(0);
	s3 = pmap_create(0);
	if (frame[0] == 0 || frame[1] == 0 || frame[2] == 0
	    || frame[3] == 0 || frame[4] == 0 || frame[5] == 0 || frame[6] == 0
	    || s1 == PMAP_NULL || s2 == PMAP_NULL || s3 == PMAP_NULL
	    || pmap_enter(s3, XS_VA, frame[5], VM_PROT_READ | VM_PROT_WRITE, 0)
	       != PMAP_MAP_OK
	    || pmap_enter(s1, XS_VA, frame[0], VM_PROT_READ | VM_PROT_WRITE, 0)
	       != PMAP_MAP_OK
	    || pmap_enter(s2, XS_VA, frame[1], VM_PROT_READ | VM_PROT_WRITE, 0)
	       != PMAP_MAP_OK) {
		kputs("pcid_test: NOT ASKED — could not build the spaces "
		      "(#412)\r\n");
	} else {
		/* [1]: S2 holds a PCID first, so that leaving S1 discards nothing. */
		(void) xs_on(x, s2, 0, PMAP_NULL, PMAP_NULL);
		(void) xs_on(x, s1, 1, PMAP_NULL, PMAP_NULL);
		(void) xs_on(x, s2, 0, PMAP_NULL, PMAP_NULL);
		(void) pmap_enter(s1, XS_VA, frame[2],
				  VM_PROT_READ | VM_PROT_WRITE, 0);
		seen = xs_on(x, s1, 1, PMAP_NULL, PMAP_NULL);

		/*
		 * [1]'s control: the same round with S1's entry rewritten in
		 * place and no generation moved, so that coming back keeps
		 * whatever X still holds, as a missing flush would.  Then the
		 * entry as the pmap knows it, removed and entered again: X is
		 * in S1, and the removal's shootdown empties what it read.
		 */
		(void) xs_on(x, s2, 0, PMAP_NULL, PMAP_NULL);
		leaf = pmap_walk(s1->root_pa, XS_VA, 0);
		kept = 0;
		if (leaf != PT_ENTRY_NULL) {
			was = *leaf;
			atomic_store64((volatile uint64_t *) leaf,
				       (was & ~INTEL_PTE_PFN) | frame[0]);
			/* the question's pmap_enter() invalidated it here, twice */
			invlpg(XS_VA);
			invlpg(XS_VA);
			/*
			 * And that pmap_enter() itself, in a third space loaded
			 * nowhere -- its walks, pv entries and flush, all but
			 * S1's generation -- so that when X is this processor
			 * the control does at least what the question did to
			 * X's TLB, and a TLB that lets the entry go for that
			 * work makes the answer NOT ASKED, never a PASS.  With
			 * X elsewhere it is this processor's work, as the
			 * question's was.
			 */
			(void) pmap_enter(s3, XS_VA, frame[6],
					  VM_PROT_READ | VM_PROT_WRITE, 0);
			kept = xs_on(x, s1, 1, PMAP_NULL, PMAP_NULL);
			atomic_store64((volatile uint64_t *) leaf, was);
			pmap_remove(s1, XS_VA, XS_VA + PAGE_SIZE_4K);
			(void) pmap_enter(s1, XS_VA, frame[2],
					  VM_PROT_READ | VM_PROT_WRITE, 0);
		}

		kputs("pcid_test: [1] a space changed while processor ");
		kputdec(x);
		kputs(" only cached it reads ");
		kputhex64(seen);
		if (seen == XS_MARK(0))
			kputs(", its OLD frame: the entry outlived the change — "
			      "WRONG (#412)\r\n");
		else if (seen != XS_MARK(2))
			kputs(", neither frame — WRONG (#412)\r\n");
		else
			xs_control_said(", its new frame", "discard", kept,
					XS_MARK(2), XS_MARK(0));

		/* [2]: S1's entry under S1's PCID, then that PCID to S2. */
		(void) xs_on(x, s1, 1, PMAP_NULL, PMAP_NULL);
		seen = xs_on(x, s2, 1, s1, s2);

		/*
		 * [2]'s control: S1's entry read under a PCID of its own, S1's
		 * leaf rewritten in place and told to nobody, and X loading CR3
		 * again with NOFLUSH before it reads -- the very load the
		 * handover would be without its discard.  The third frame read
		 * there is an entry that outlived one cross-call and one such
		 * load, which is what [2] needs kept; the frame written in place
		 * is none kept.  Then the entry as the pmap knows it again.
		 */
		(void) xs_on(x, s1, 1, PMAP_NULL, PMAP_NULL);
		leaf = pmap_walk(s1->root_pa, XS_VA, 0);
		kept = 0;
		if (leaf != PT_ENTRY_NULL) {
			was = *leaf;
			atomic_store64((volatile uint64_t *) leaf,
				       (was & ~INTEL_PTE_PFN) | frame[0]);
			kept = xs_reload_on(x, s1);
			atomic_store64((volatile uint64_t *) leaf, was);
			pmap_remove(s1, XS_VA, XS_VA + PAGE_SIZE_4K);
			(void) pmap_enter(s1, XS_VA, frame[2],
					  VM_PROT_READ | VM_PROT_WRITE, 0);
		}

		kputs("pcid_test: [2] a space given another's PCID on processor ");
		kputdec(x);
		kputs(" reads ");
		kputhex64(seen);
		if (seen == XS_MARK(2))
			kputs(", the other space's frame: one space read another's"
			      " memory — WRONG (#412)\r\n");
		else if (seen != XS_MARK(1))
			kputs(", neither frame — WRONG (#412)\r\n");
		else
			xs_control_said(", its own frame", "discard", kept,
					XS_MARK(2), XS_MARK(0));

		/*
		 * [3]: a kernel page X read in S1, remapped by the boot
		 * processor while X is in S2 -- the shootdown's invlpg runs on
		 * X under S2's PCID -- and read again by X back in S1, which
		 * keeps what it finds.  The kernel's leaves are global, so the
		 * invlpg must have reached S1's PCID too.
		 */
		if (!alone && pmap_enter(pmap_kernel(), XS_KVA, frame[3],
					 VM_PROT_READ | VM_PROT_WRITE, 0)
			      == PMAP_MAP_OK) {
			kmapped = 1;
			(void) xs_kread_on(x, s1);
			(void) xs_on(x, s2, 0, PMAP_NULL, PMAP_NULL);
			(void) pmap_enter(pmap_kernel(), XS_KVA, frame[4],
					  VM_PROT_READ | VM_PROT_WRITE, 0);
			seen = xs_kread_on(x, s1);

			/*
			 * [3]'s control: the same round with the remap told to
			 * nobody and every invalidation the remap made -- the
			 * two invlpgs pmap_enter() ran here around its
			 * shootdown, and the shootdown's on every other
			 * processor -- with X's aimed at the page next to it.
			 * What X reads back is then the entry kept through
			 * everything the question did but X's own invalidation,
			 * a sibling's or a hypervisor's included, as [1]'s
			 * control does for its own (574c32f3).
			 */
			(void) xs_on(x, s2, 0, PMAP_NULL, PMAP_NULL);
			leaf = pmap_walk(pmap_kernel()->root_pa, XS_KVA, 0);
			kept = 0;
			if (leaf != PT_ENTRY_NULL) {
				struct xs_aim aim = { x, XS_KVA };

				was = *leaf;
				atomic_store64((volatile uint64_t *) leaf,
					       (was & ~INTEL_PTE_PFN) | frame[3]);
				invlpg(XS_KVA);
				ipi_call_mask(xs_others(self), xs_aim_here, &aim);
				invlpg(XS_KVA);
				kept = xs_kread_on(x, s1);
				atomic_store64((volatile uint64_t *) leaf, was);
			}

			xs_said3(x, seen, kept);
		} else if (!alone)
			kputs("pcid_test: [3] NOT ASKED — could not map the "
			      "kernel page (#412)\r\n");
	}

	/* X back on the kernel's tables, out of both spaces' sets. */
	(void) xs_on(x, pmap_kernel(), 0, PMAP_NULL, PMAP_NULL);
	if (s1 != PMAP_NULL) {
		pmap_remove(s1, XS_VA, XS_VA + PAGE_SIZE_4K);
		pmap_destroy(s1);
	}
	if (s2 != PMAP_NULL) {
		pmap_remove(s2, XS_VA, XS_VA + PAGE_SIZE_4K);
		pmap_destroy(s2);
	}
	if (s3 != PMAP_NULL) {
		pmap_remove(s3, XS_VA, XS_VA + PAGE_SIZE_4K);
		pmap_destroy(s3);
	}
	if (kmapped)
		pmap_remove(pmap_kernel(), XS_KVA, XS_KVA + PAGE_SIZE_4K);
	for (i = 0; i < 7; i++)
		if (frame[i] != 0)
			boot_frame_free(frame[i]);
	if (alone)
		pcid_ask_alone(self);
}

/* X awake between its cross-calls, as for the global split probe. */
static void pcid_selftest(void)
{
	smp_hold_awake(1);
	pcid_ask();
	smp_hold_awake(0);
}

/*
 * Ask the firmware which processors exist.
 *
 * The count is the whole point: it is what #438 will start, and getting it
 * from the MADT rather than from a build-time constant is what lets one
 * binary boot any machine.  i386 could also read the older MP tables; long
 * mode implies ACPI, so there is one source of truth here where there were
 * two.
 *
 * Enabled and present are different answers — the firmware can describe a
 * socket that is not populated, or one that could be hot-plugged later —
 * and only the enabled ones are startable.
 */
static void acpi_selftest(uint32_t info)
{
	unsigned found = acpi_find_cpus(info);

	if (found == 0) {
		kputs("UrMach x86-64: no usable ACPI — cannot enumerate cpus\r\n");
		return;
	}

	kputs("UrMach x86-64: acpi reports ");
	kputdec(acpi_cpu_count());
	kputs(" startable processors, ");
	kputdec(acpi_cpus_passed_over());
	kputs(" entries passed over (not enabled, or listed twice), ");
	kputdec(acpi_cpus_left_out());
	kputs(" left out past the table (#663), local apic at ");
	kputhex64(acpi_lapic_base());
	kputs("\r\nUrMach x86-64:   apic ids");
	for (unsigned i = 0; i < acpi_cpu_count(); i++) {
		kputs(" ");
		kputdec(acpi_cpu(i)->apic_id);
	}
	kputs("\r\n");

	/*
	 * Bring up the local APIC and ask it who we are.  The answer has to
	 * match what ACPI said about one of the processors it listed — if it
	 * names a CPU the firmware never mentioned, one of the two is being
	 * misread, and finding that out here is much cheaper than finding it
	 * out from an IPI that went to nobody.
	 */
	lapic_init(acpi_lapic_base());
	{
		uint32_t id = lapic_id();
		int listed = 0;

		for (unsigned i = 0; i < acpi_cpu_count(); i++)
			if (acpi_cpu(i)->apic_id == id)
				listed = 1;

		kputs(lapic_x2apic()
		      ? "UrMach x86-64: local apic in x2APIC mode, left on by the firmware (#659), this cpu is id "
		      : "UrMach x86-64: local apic mapped, this cpu is id ");
		kputdec(id);
		kputs(lapic_is_bsp() ? " (the boot processor)" : " (NOT the bsp — WRONG)");
		kputs(listed ? ", and acpi lists it\r\n"
			     : ", WHICH ACPI NEVER MENTIONED — WRONG\r\n");

		/*
		 * Check the mapping is uncached, by the bits rather than by
		 * behaviour — because behaviour will not tell us.  A cached
		 * mapping of device registers works perfectly under emulation,
		 * where there is no device and no cache to be wrong about, and
		 * fails on hardware in ways that look like the device is
		 * broken.  This is the only place the mistake is visible while
		 * it is still cheap.  In x2APIC mode there is no page to map:
		 * the registers are MSRs (#659).
		 */
		if (lapic_x2apic())
			kputs("UrMach x86-64: no mapping to check: its registers are MSRs\r\n");
		else {
			extern uint64_t lapic_probe_va(void);
			uint64_t va = lapic_probe_va();
			pt_entry_t *e = pmap_walk(pmap_kernel()->root_pa, va, 0);

			kputs("UrMach x86-64: its mapping at ");
			kputhex64(va);
			kputs(e && (*e & INTEL_PTE_NCACHE) && (*e & INTEL_PTE_WTHRU)
			      && (*e & INTEL_PTE_NX) && !(*e & INTEL_PTE_USER)
			      ? " is uncached, NX and kernel-only\r\n"
			      : " HAS THE WRONG CACHING OR PERMISSIONS\r\n");
		}
	}
}

/*
 * The atomics, against what they claim.
 *
 * One CPU cannot show that these are atomic — that needs a second one racing
 * them, and #438 has to land first.  What one CPU can show is that each does
 * the arithmetic it promises and answers with the right value, which is the
 * half that a wrong constraint or a swapped operand breaks. The other half,
 * that each compiles to a genuinely locked instruction rather than a
 * sequence that merely works when nobody is looking, is a question for the
 * disassembly and is checked there (~/uros-tests/audit-atomics-x86_64.sh).
 */
static void atomic_selftest(void)
{
	volatile uint64_t w = 100;
	volatile uint64_t bits = 0;
	struct atomic128 pair __attribute__((aligned(16))) = { 1, 2 };
	struct atomic128 expect, fresh;
	uint64_t old;
	int ok;

	old = atomic_add64(&w, 5);
	ok = old == 100 && w == 105;

	old = atomic_cmpxchg64(&w, 105, 200);		/* should win */
	ok = ok && old == 105 && w == 200;

	old = atomic_cmpxchg64(&w, 105, 300);		/* should lose */
	ok = ok && old == 200 && w == 200;

	old = atomic_swap64(&w, 7);
	ok = ok && old == 200 && w == 7;

	ok = ok && atomic_test_and_set_bit(&bits, 3) == 0 && bits == 8;
	ok = ok && atomic_test_and_set_bit(&bits, 3) == 1;
	ok = ok && atomic_test_and_clear_bit(&bits, 3) == 1 && bits == 0;

	kputs("UrMach x86-64: atomics add/cmpxchg/swap/bit ");
	kputs(ok ? "all answer with the value they replaced\r\n" : "WRONG\r\n");

	if (!cpu_has_cmpxchg16b()) {
		kputs("UrMach x86-64: no cmpxchg16b on this cpu, 128-bit path unusable\r\n");
		return;
	}

	expect = (struct atomic128){ 1, 2 };
	fresh = (struct atomic128){ 3, 4 };
	ok = atomic_cmpxchg128(&pair, &expect, fresh) == 1
	     && pair.lo == 3 && pair.hi == 4;

	/* Now lose, and check it hands back what it lost to. */
	expect = (struct atomic128){ 1, 2 };
	fresh = (struct atomic128){ 5, 6 };
	ok = ok && atomic_cmpxchg128(&pair, &expect, fresh) == 0
	     && expect.lo == 3 && expect.hi == 4
	     && pair.lo == 3 && pair.hi == 4;

	kputs("UrMach x86-64: cmpxchg16b ");
	kputs(ok ? "swaps both words, and reports the pair it lost to\r\n"
		 : "WRONG\r\n");

	/*
	 * The lock, as far as one CPU can take it: free, taken, refused while
	 * held, free again.  What one CPU cannot show is the part that
	 * matters — that two of them cannot both be inside — and that needs
	 * #438 before it can be asked at all.
	 */
	{
		hw_lock_data_t l;

		hw_lock_init(&l);
		ok = !hw_lock_held(&l);
		ok = ok && hw_lock_try(&l) && hw_lock_held(&l);
		ok = ok && !hw_lock_try(&l);		/* already ours */
		hw_lock_unlock(&l);
		ok = ok && !hw_lock_held(&l);
		hw_lock_lock(&l);			/* uncontended, must not spin */
		ok = ok && hw_lock_held(&l);
		hw_lock_unlock(&l);
		ok = ok && !hw_lock_held(&l);

		kputs("UrMach x86-64: hw_lock takes, refuses while held, releases: ");
		kputs(ok ? "as specified\r\n" : "WRONG\r\n");
	}
}

/*
 * The two places the pmap used to say one thing and do another.
 *
 * Wiring was accepted and dropped on the floor, so a caller asking for a
 * page the pager must not reclaim got no such promise. It is now a software
 * bit in the entry, which also means a reprotect must leave it alone — it is
 * not one of the permission bits, and checking that is checking the mask.
 *
 * Destroying a space returned nothing, while reporting the space released.
 * Counting frames either side is the only way to tell the difference: a
 * space costs a root and one table per level it needed, and all of them
 * should come back.
 */
static void reclaim_selftest(void)
{
	pmap_t k = pmap_kernel();
	uint64_t frame = boot_frame_alloc();
	uint64_t va = KERNEL_HEAP_BASE + 0x30000;
	uint64_t uva = 0x0000000400000000ULL;
	uint64_t before, after;
	int on, off, kept;
	pmap_t u;

	pmap_enter(k, va, frame, VM_PROT_READ | VM_PROT_WRITE, 1);
	on = pmap_is_wired(k, va);
	pmap_change_wiring(k, va, 0);
	off = pmap_is_wired(k, va);
	pmap_change_wiring(k, va, 1);
	pmap_protect(k, va, va + PAGE_SIZE_4K, VM_PROT_READ);
	kept = pmap_is_wired(k, va);
	pmap_remove(k, va, va + PAGE_SIZE_4K);

	kputs("UrMach x86-64: wired recorded=");
	kputdec(on);
	kputs(" cleared=");
	kputdec(!off);
	kputs(" survives a reprotect=");
	kputdec(kept);
	kputs(on && !off && kept ? ", all three\r\n" : ", WRONG\r\n");

	before = boot_frames_used();
	u = pmap_create(0);
	pmap_enter(u, uva, frame, VM_PROT_READ | VM_PROT_WRITE, 0);
	pmap_destroy(u);
	after = boot_frames_used();

	kputs("UrMach x86-64: a space cost ");
	kputdec(after >= before ? after - before : before - after);
	kputs(after == before ? " frames after being destroyed, all returned"
			      : " frames it never gave back, LEAKED — WRONG");
	kputs(pv_count(frame) == 0
	      ? ", and left no entry in the index\r\n"
	      : ", AND LEFT A STALE INDEX ENTRY — WRONG\r\n");
	boot_frame_free(frame);		/* #612: nothing left, frame included */
}

/*
 * Bring up this CPU's block and show %gs actually reaches it.
 *
 * Runs late by necessity: the block is a mapped page, so it needs the frame
 * allocator and the kernel pmap, neither of which exists at the point the
 * descriptor tables go in.  Placing it earlier had percpu_init() find no
 * frame and return without writing the MSR, leaving %gs based at zero —
 * where the boot identity map still has something readable, so %gs:0
 * returned BIOS data instead of faulting.  Exactly the quiet failure the
 * header warns about, and it took the check to see it.
 *
 * Until here the boot block answers (#665).  The base is read before and
 * after on purpose: the GDT setup loads %gs as a segment register, and in
 * long mode that zeroes the hidden base, so the boot block is set after it.
 * Seeing the boot block first, not zero, shows that order held and that
 * nothing loaded %gs again in between; what the page inherits from it must
 * then be nothing held, since nothing is held here.
 *
 * swapgs is then exercised on its own.  It cannot be tested where it
 * matters — that is kernel entry from ring 3, which does not exist yet — but
 * the instruction and the MSR pairing can be: swap, and %gs holds what
 * IA32_KERNEL_GS_BASE held; swap back, and it is the block again.
 */
static void percpu_selftest(void)
{
	uint64_t before = rdmsr(MSR_GS_BASE);
	struct percpu *p;
	uint64_t swapped, restored;
	/*
	 * Number 0, which smp_number_bsp() gave the boot processor whatever
	 * its APIC id (#663).  This used to be its APIC id, because the two
	 * were the same number: nothing guaranteed the firmware started the
	 * processor with id zero, and zero would then have been another's
	 * block.  The numbers are this kernel's now, so 0 is the boot
	 * processor's by construction.
	 */
	uint32_t self = 0;
	struct percpu *boot = percpu_boot_block();

	percpu_alloc(self);
	percpu_activate(self);
	p = percpu();

	/*
	 * #669: what percpu_activate() chose for CR4, said once; every other
	 * processor makes the same choice there, and #639's census checks it.
	 */
	kputs("UrMach x86-64: CR4 on every processor: DE ");
	kputs(read_cr4() & CR4_DE ? "on" : "off, which CPUID does not offer");
	kputs(", MCE ");
	kputs(read_cr4() & CR4_MCE ? "on, so a machine check reaches #MC (#440)"
				   : "off, which CPUID does not offer");
	kputs("; no bit kept because the firmware left it (#669)\r\n");

	/*
	 * #482.  The instrument's trap hook and the console's lock wait for
	 * the page, as they did when nothing answered before it: %gs based at
	 * zero read address zero, a byte of the interrupt vector table in the
	 * kernel's own space and an unmapped page in the test pmap the
	 * self-tests above run inside.  The boot block answers there now
	 * (#665); moving the two earlier is a change of its own.
	 */
	FP_READY();
	cons_percpu_ready();	/* #599: the console may take its lock now */

	kputs("UrMach x86-64: gs base was ");
	kputhex64(before);
	kputs(" after the GDT load, now ");
	kputhex64(rdmsr(MSR_GS_BASE));
	kputs(before == (uint64_t)(uintptr_t)boot
	      ? " — the boot block, set after the segment load cleared the base (#665)\r\n"
	      : before == 0
	      ? " — zero, so %gs read the interrupt vector table until now (#665), WRONG\r\n"
	      : " — UNEXPECTED, neither zero nor the boot block, WRONG\r\n");

	kputs("UrMach x86-64: from the boot block the page took preemption level ");
	kputdec(p->preemption_level);
	kputs(", interrupts-off sections ");
	kputdec(p->intr_level);
	kputs(", ipl ");
	kputdec(p->ipl);
	kputs(p->preemption_level == 0 && p->intr_level == 0 && p->ipl == 0
	      ? ", nothing held, as nothing is\r\n"
	      : ", WRONG, something is still held\r\n");

	kputs("UrMach x86-64: per-cpu block at ");
	kputhex64((uint64_t)(uintptr_t)p);
	kputs(", cpu_id ");
	kputdec(p->cpu_id);
	kputs((uint64_t)(uintptr_t)p == PERCPU_BASE + (uint64_t)self * PAGE_SIZE_4K
	      && p->cpu_id == self
	      ? ", reached through %gs\r\n" : ", WRONG\r\n");

	/* Park a recognisable value in the other half, then swap to it. */
	wrmsr(MSR_KERNEL_GS_BASE, 0xdead0000);
	__asm__ volatile("swapgs" ::: "memory");
	swapped = rdmsr(MSR_GS_BASE);
	__asm__ volatile("swapgs" ::: "memory");
	restored = rdmsr(MSR_GS_BASE);
	wrmsr(MSR_KERNEL_GS_BASE, (uint64_t)(uintptr_t)p);

	kputs("UrMach x86-64: swapgs took gs to ");
	kputhex64(swapped);
	kputs(" and back to ");
	kputhex64(restored);
	kputs(swapped == 0xdead0000 && restored == (uint64_t)(uintptr_t)p
	      ? ", the pair exchanges as it should\r\n" : ", WRONG\r\n");
}

/*
 * Fire one exception of each family and check what came back.
 *
 * Every stub was given its error-code convention by hand from the manual;
 * only the page fault and the double fault have ever fired, so thirty of the
 * thirty-two assignments are still just an intention. A stub that pushes a
 * dummy error code for a vector that supplies its own — or the reverse —
 * shifts every field of the frame by eight bytes, which shows up as a
 * plausible-looking report full of wrong numbers rather than as a crash.
 *
 * So the check is on the frame, not on surviving: the vector must be the one
 * expected, the instruction pointer must land inside the probe that raised
 * it, and the error code must be zero for the three that have none and the
 * offending selector for the one that does.
 */
static void trap_vectors_selftest(void)
{
	static const struct {
		const char *name;
		int	  (*probe)(void);
		uint64_t   vector;
		uint64_t   fn_addr;
	} probes[] = {
		{ "invalid opcode",    trap_probe_ud, T_INVALID_OPCODE,
		  (uint64_t)(uintptr_t)trap_probe_ud },
		{ "breakpoint",        trap_probe_bp, T_BREAKPOINT,
		  (uint64_t)(uintptr_t)trap_probe_bp },
		{ "divide error",      trap_probe_de, T_DIVIDE_ERROR,
		  (uint64_t)(uintptr_t)trap_probe_de },
		{ "general protection", trap_probe_gp, T_GENERAL_PROTECTION,
		  (uint64_t)(uintptr_t)trap_probe_gp },
	};

	for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
		const struct trap_record *t;
		int stepped, rip_ok, error_ok;

		trap_expect(probes[i].vector,
			    (uint64_t)(uintptr_t)trap_probe_faulted);
		stepped = probes[i].probe();
		t = trap_last();

		/*
		 * The probes are aligned to sixteen and are a few instructions
		 * long, so a saved rip within a short distance of the entry is
		 * inside the probe and nowhere else.
		 */
		rip_ok = t->rip >= probes[i].fn_addr
		      && t->rip < probes[i].fn_addr + 64;

		error_ok = probes[i].vector == T_GENERAL_PROTECTION
			   ? t->error == 0x30 : t->error == 0;

		kputs("UrMach x86-64: ");
		kputs(probes[i].name);
		kputs(" -> error ");
		kputhex64(t->error);
		kputs(stepped && t->caught && t->vector == probes[i].vector
		      && rip_ok && error_ok
		      ? ", vector, frame and error code all as they should be\r\n"
		      : ", WRONG\r\n");
	}
}

/*
 * The vectors above the exceptions, which were written by a macro and have
 * never run.
 *
 * Two hundred and twenty-four stubs came out of one .rept, so they are
 * either all right or all wrong in the same way — and the way they would be
 * wrong is the number each pushes, which is the one thing the macro varies.
 * A stub that pushes the wrong vector still returns cleanly; what it breaks
 * is every decision made downstream about which interrupt this was.
 *
 * So the check is what the frame says, not that the machine survived.
 *
 * Both encodings, deliberately: a vector under 128 pushes as a byte and one
 * above it as a full word, so they are different instructions of different
 * lengths, and the alignment the table's arithmetic assumes has to hold for
 * the longer one.
 */
/*
 * Free, and it stays free: the legacy lines land at 0x40 (<cpu/ioapic.h>), not
 * here.  This said "until the legacy IRQs move here" back when the plan in
 * <trap/trap.h> put them at 0x20 — they never did, and the note outlived the
 * plan it referred to.
 */
#define PROBE_VECTOR_LOW	0x21

#define STRINGIFY_(x)		#x
#define STRINGIFY(x)		STRINGIFY_(x)

static volatile unsigned probe_vector_hits;
static volatile uint64_t probe_vector_seen;

static void probe_vector_handler(struct trap_frame *frame)
{
	probe_vector_seen = frame->vector;
	probe_vector_hits++;
}

static void external_vectors_selftest(void)
{
	unsigned hits_low, hits_high;
	uint64_t seen_low, seen_high;

	trap_set_handler(PROBE_VECTOR_LOW, probe_vector_handler);
	trap_set_handler(T_PROBE_VECTOR, probe_vector_handler);

	__asm__ volatile("int $" STRINGIFY(PROBE_VECTOR_LOW));
	hits_low = probe_vector_hits;
	seen_low = probe_vector_seen;

	__asm__ volatile("int $" STRINGIFY(T_PROBE_VECTOR));
	hits_high = probe_vector_hits;
	seen_high = probe_vector_seen;

	kputs("UrMach x86-64: raised vectors ");
	kputhex64(PROBE_VECTOR_LOW);
	kputs(" and ");
	kputhex64(T_PROBE_VECTOR);
	kputs(", handler saw ");
	kputhex64(seen_low);
	kputs(" then ");
	kputhex64(seen_high);
	kputs(hits_low == 1 && hits_high == 2
	      && seen_low == PROBE_VECTOR_LOW && seen_high == T_PROBE_VECTOR
	      ? " — every stub carries its own number\r\n"
	      : " — WRONG\r\n");

	trap_set_handler(PROBE_VECTOR_LOW, 0);
	trap_set_handler(T_PROBE_VECTOR, 0);
}

/*
 * The same vector again, raised by the interrupt controller instead of by an
 * instruction.
 *
 * A software interrupt proves the gate; it proves nothing about the hardware
 * that will actually deliver a message from another processor, because it
 * never goes near it.  A self-interrupt takes the whole of that path — the
 * command register, the delivery logic, the priority arbitration, the
 * acknowledgement — with the one part that could independently be broken,
 * a second processor, left out.
 *
 * Three of them rather than one, and that is the part worth explaining. The
 * APIC holds a vector's priority level busy from delivery until the end-of-
 * interrupt is written, and refuses anything of equal priority while it
 * does. So a handler that forgot to acknowledge would take the first
 * interrupt and no others — the count would stop at one, having looked
 * perfectly successful. Asking for three is how the acknowledgement gets
 * tested rather than assumed.
 */
static volatile unsigned self_ipi_hits;

static void self_ipi_handler(struct trap_frame *frame)
{
	(void)frame;
	self_ipi_hits++;
	lapic_eoi();
}

/*
 * The one the APIC raises on its own initiative, when a line it had decided
 * to report dropped before it got round to reporting it.  Nothing happened,
 * so there is nothing to do — and deliberately no acknowledgement: the APIC
 * never marked the level busy, so telling it the interrupt is finished would
 * be answering for one that was never started.
 */
static void spurious_handler(struct trap_frame *frame)
{
	(void)frame;
}

static void self_ipi_selftest(void)
{
	unsigned delivered = 0;

	trap_set_handler(LAPIC_SPURIOUS_VECTOR, spurious_handler);
	trap_set_handler(T_PROBE_VECTOR, self_ipi_handler);

	/* The legacy controller was silenced with the descriptor tables. */
	lapic_enable();
	interrupts_enable();

	for (unsigned round = 0; round < 3; round++) {
		unsigned before = self_ipi_hits;
		uint64_t spins;

		lapic_send_self(T_PROBE_VECTOR);

		/*
		 * Bounded, because the failure this is looking for is one that
		 * never arrives — and waiting forever for it would replace a
		 * report with a hang.
		 */
		for (spins = 0; spins < 100000000ULL; spins++) {
			if (self_ipi_hits != before)
				break;
			cpu_pause();
		}

		if (self_ipi_hits == before + 1)
			delivered++;
	}

	kputs("UrMach x86-64: interrupts on, sent 3 to myself, ");
	kputdec(delivered);
	kputs(delivered == 3
	      ? " arrived — delivery and acknowledgement both work\r\n"
	      : " arrived — WRONG\r\n");

	trap_set_handler(T_PROBE_VECTOR, 0);
}

/*
 * A message to somebody else, which is the first thing in this kernel that
 * makes another processor act.
 *
 * Until now every processor that arrived went straight to a halt loop and
 * was never heard from again; whether the interrupt path on those
 * processors worked was untested, and would have stayed untested until the
 * first shootdown depended on it.
 *
 * Two things are being checked and they are not the same. That the function
 * ran on every other processor — counted by the processors themselves, one
 * counter each, so a silent one can be named rather than merely missed. And
 * that the shared count came out exact, which is what says the answers were
 * one per processor rather than one processor answering repeatedly.
 *
 * Three rounds, for the same reason the self-interrupt used three: a
 * receiver that never acknowledged would serve the first and no others, and
 * one round cannot tell the difference.
 */
static volatile uint64_t cross_call_marks;

static void cross_call_mark(void *arg)
{
	atomic_inc64((volatile uint64_t *)arg);
}

#define CROSS_CALL_ROUNDS	3

static void ipi_selftest(void)
{
	unsigned others = smp_online_count() - 1;
	unsigned answered = 0;
	unsigned self = (unsigned) cpu_number();	/* by number (#663) */

	if (others == 0) {
		kputs("UrMach x86-64: alone — no processor to cross-call\r\n");
		return;
	}

	for (unsigned round = 0; round < CROSS_CALL_ROUNDS; round++)
		ipi_call_others(cross_call_mark, (void *)&cross_call_marks);

	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		if (cpu == self || !smp_is_online(cpu))
			continue;
		if (ipi_calls_served(cpu) == CROSS_CALL_ROUNDS)
			answered++;
	}

	kputs("UrMach x86-64: cross-called ");
	kputdec(others);
	kputs(" processors ");
	kputdec(CROSS_CALL_ROUNDS);
	kputs(" times, the function ran ");
	kputdec((unsigned)atomic_load64(&cross_call_marks));
	kputs(" times, ");
	kputdec(answered);
	kputs(answered == others
	      && atomic_load64(&cross_call_marks) == (uint64_t)others * CROSS_CALL_ROUNDS
	      ? " served every round\r\n" : " served every round — WRONG\r\n");

	/* Name anybody who did not, since the counters can say who. */
	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		if (cpu == self || !smp_is_online(cpu))
			continue;
		if (ipi_calls_served(cpu) == CROSS_CALL_ROUNDS)
			continue;

		kputs("UrMach x86-64:   cpu ");
		kputdec(cpu);
		kputs(" served ");
		kputdec((unsigned)ipi_calls_served(cpu));
		kputs("\r\n");
	}
}

/*
 * A page ring 3 can actually reach (#411).
 *
 * The permission bit for user access is not a property of the leaf. The
 * processor walks four entries and requires U/S set in *every* one of them —
 * it is a conjunction, unlike the no-execute bit, which is a disjunction: NX
 * anywhere on the path forbids execution everywhere below.  Two bits in the
 * same word, combined in opposite directions.
 *
 * Which means a leaf marked user-accessible, correct in every visible
 * respect, is unreachable if any table above it was built without the bit —
 * and the fault it produces points at the leaf, which is fine.  So the check
 * is the whole path, at every level, the way the processor reads it.
 */
static void user_reachable_selftest(void)
{
	const uint64_t va = 0x0000700000000000ULL;	/* lower half, unused */
	uint64_t frame = boot_frame_alloc();
	unsigned levels_set = 0;
	const pt_entry_t *table;
	unsigned idx[4];
	uint64_t root;
	pmap_t space;

	if (frame == 0) {
		kputs("UrMach x86-64: no frame for the user-reach probe\r\n");
		return;
	}

	/*
	 * In an address space of its own, because the kernel's map has no
	 * user half and pmap_enter() now refuses to pretend otherwise.  That
	 * refusal is the point of the check, so the test has to respect it
	 * rather than work around it.
	 */
	space = pmap_create(0);
	if (space == PMAP_NULL) {
		kputs("UrMach x86-64: no space for the user-reach probe\r\n");
		return;
	}

	root = space->root_pa;

	if (pmap_enter(space, va, frame,
		       VM_PROT_READ | VM_PROT_WRITE, 0) != PMAP_MAP_OK) {
		kputs("UrMach x86-64: could not map the user-reach probe\r\n");
		return;
	}

	idx[0] = pml4_index(va);
	idx[1] = pdpt_index(va);
	idx[2] = pd_index(va);
	idx[3] = pt_index(va);

	table = (const pt_entry_t *)(uintptr_t)phys_to_direct(root);
	for (unsigned lvl = 0; lvl < 4; lvl++) {
		pt_entry_t e = table[idx[lvl]];

		if (!pte_is_valid(e))
			break;
		if (e & INTEL_PTE_USER)
			levels_set++;
		if (pte_is_leaf(e) && lvl < 3)
			break;
		table = (const pt_entry_t *)(uintptr_t)
			phys_to_direct(pte_to_pa(e));
	}

	kputs("UrMach x86-64: a lower-half mapping carries the user bit at ");
	kputdec(levels_set);
	kputs(levels_set == 4
	      ? " of 4 levels — ring 3 can reach it\r\n"
	      : " of 4 levels — WRONG, the walk forbids it\r\n");

	/*
	 * And the rule that says where such a mapping may live at all, asked
	 * both ways round.  pmap_enter()'s answer to a violation is to stop,
	 * so the rule is a predicate as well as a panic — otherwise the only
	 * way to find out whether it works would be to end the boot.
	 */
	kputs("UrMach x86-64: an address space may hold it (");
	kputdec(pmap_may_map(space, va));
	kputs("), the kernel map may not (");
	kputdec(pmap_may_map(pmap_kernel(), va));
	kputs(pmap_may_map(space, va) && !pmap_may_map(pmap_kernel(), va)
	      ? ") — the kernel half stays out of reach\r\n"
	      : ") — WRONG\r\n");

	/*
	 * An end, not a size (#612).  With PAGE_SIZE_4K for the end, below the
	 * start, this removed nothing, and pmap_destroy() struck the leaf
	 * instead -- which is why nothing was left, and why nothing said so.
	 */
	pmap_remove(space, va, va + PAGE_SIZE_4K);
	pmap_destroy(space);
	boot_frame_free(frame);
}


/*
 * Two threads, and the registers that have to survive between them (#408).
 *
 * A context switch preserves six registers and no others, because the ABI
 * has already declared the rest dead across a call and a switch is a call
 * with a different stack in the middle.  That is an economy, and an economy
 * is exactly the kind of thing that is right until it is one register short.
 *
 * So the test is not "did both threads run" — that would pass with the
 * saving removed entirely, since the counter lives in memory.  Each thread
 * loads a distinct pattern into all six callee-saved registers, switches
 * away, and reports what *differs* on its return: zero means every one of
 * them came back.  The patterns differ per thread, so a switch that saved
 * to the wrong place hands a thread its neighbour's values rather than its
 * own, and that shows up too.
 *
 * It is written in assembly because there is no way to say this in C: the
 * compiler owns those registers and will not let a function observe them
 * across a call it can see through.
 */
extern uint64_t context_probe(struct context *self, struct context *other,
			      uint64_t pattern, unsigned rounds);
extern uint64_t fpu_probe(struct context *self, struct context *other,
			  const uint64_t *image, unsigned rounds, int avx);

static uint64_t thread_image[2][VECTOR_IMAGE_WORDS];
static volatile uint64_t thread_xmm[2];

static struct context ctx_main, ctx_a, ctx_b;
static volatile unsigned thread_ran[2];
static volatile uint64_t thread_kept[2];

#define THREAD_ROUNDS	8
#define PATTERN_A	0x1111111100000001ULL
#define PATTERN_B	0x2222222200000002ULL

/*
 * The two run as a relay, and the order they finish in is not incidental.
 *
 * Each round is one switch away and one switch back, so the two threads
 * leave the loop one switch apart: whoever finishes first is still owed a
 * return by the other.  A first attempt had both of them making for the
 * boot context, and the second never ran again — it was suspended inside
 * the switch that would have resumed it, waiting for a partner that had
 * already gone home.
 *
 * So the first to finish hands over to the second, and only the second
 * returns to the boot context.  Neither is ever resumed afterwards, which
 * is what the panics below assert rather than assume.
 */
static void thread_a(void *arg)
{
	(void)arg;
	thread_ran[0] = 1;
	thread_kept[0] = context_probe(&ctx_a, &ctx_b, PATTERN_A, THREAD_ROUNDS);
	thread_xmm[0] = fpu_probe(&ctx_a, &ctx_b, thread_image[0],
				  THREAD_ROUNDS, fpu_uses_avx());

	context_switch(&ctx_a, &ctx_b);		/* let the other one finish */
	panic("thread: resumed a thread that had finished");
}

static void thread_b(void *arg)
{
	(void)arg;
	thread_ran[1] = 1;
	thread_kept[1] = context_probe(&ctx_b, &ctx_a, PATTERN_B, THREAD_ROUNDS);
	thread_xmm[1] = fpu_probe(&ctx_b, &ctx_a, thread_image[1],
				  THREAD_ROUNDS, fpu_uses_avx());

	context_switch(&ctx_b, &ctx_main);	/* and hand the boot back */
	panic("thread: resumed a thread that had finished");
}

static void context_selftest(void)
{
	uint64_t stack_a = boot_frame_alloc();
	uint64_t stack_b = boot_frame_alloc();
	uint64_t fpu_frames = boot_frames_alloc(3);
	uint64_t saved_kernel_rsp = percpu()->kernel_rsp;
	/*
	 * ⚠️ The TOP, which is no longer the same value as kernel_rsp (#474).
	 *
	 * context_become_current() is given a stack top and stores it, and the
	 * switch back derives the entry stack from it with
	 * KERNEL_STACK_USER_FRAME().  Handing it kernel_rsp -- as this did,
	 * correctly, while the two were one number -- meant the derivation ran
	 * a second time and the entry stack came back 176 bytes low.
	 *
	 * desc_rsp0() is where the top actually lives, and is what the syscall
	 * probe below compares against for the same reason.
	 */
	uint64_t boot_stack_top = desc_rsp0(cpu_number());
	void *fpu_a, *fpu_b, *fpu_main;

	if (stack_a == 0 || stack_b == 0 || fpu_frames == 0) {
		kputs("UrMach x86-64: no memory for the context probe\r\n");
		return;
	}

	stack_a = phys_to_direct(stack_a) + PAGE_SIZE_4K;
	stack_b = phys_to_direct(stack_b) + PAGE_SIZE_4K;

	/*
	 * A page each for the extended state, which is more than it needs and
	 * far simpler than the alternative: the size is the processor's to
	 * decide and a page covers every part that exists.  Page-aligned is
	 * more than the sixty-four bytes the instruction demands.
	 */
	if (fpu_area_size() > PAGE_SIZE_4K)
		panic("thread: the extended state does not fit in a page");

	fpu_a = (void *)(uintptr_t)phys_to_direct(fpu_frames);
	fpu_b = (void *)(uintptr_t)phys_to_direct(fpu_frames + PAGE_SIZE_4K);
	fpu_main = (void *)(uintptr_t)phys_to_direct(fpu_frames + 2 * PAGE_SIZE_4K);

	context_init(&ctx_a, stack_a, thread_a, 0, fpu_a, 0);
	context_init(&ctx_b, stack_b, thread_b, 0, fpu_b, 0);
	fpu_area_init(fpu_main);
	vector_image_fill(thread_image[0], PATTERN_A);
	vector_image_fill(thread_image[1], PATTERN_B);

	/*
	 * The boot path becomes a thread by being switched away from: its
	 * context is filled in by the switch itself, which is the whole point
	 * — a running thread's saved state is wherever it was interrupted,
	 * and there is nothing to prepare in advance.
	 */
	context_become_current(&ctx_main, boot_stack_top, fpu_main);
	context_switch(&ctx_main, &ctx_a);

	kputs("UrMach x86-64: two threads ran ");
	kputdec(thread_ran[0] + thread_ran[1]);
	kputs(" of 2, register differences ");
	kputhex64(thread_kept[0]);
	kputs(" and ");
	kputhex64(thread_kept[1]);
	kputs(thread_ran[0] && thread_ran[1]
	      && thread_kept[0] == 0 && thread_kept[1] == 0
	      ? " — six registers each, across every switch\r\n"
	      : " — WRONG\r\n");

	kputs("UrMach x86-64: vector state kept across switches, differences ");
	kputhex64(thread_xmm[0]);
	kputs(" and ");
	kputhex64(thread_xmm[1]);
	kputs(", saved by ");
	kputs(fpu_save_instruction());
	kputs(thread_xmm[0] != 0 || thread_xmm[1] != 0 ? " — WRONG\r\n" :
	      fpu_uses_avx() ?
	      " — sixteen registers each, 256 bits of them\r\n" :
	      " — sixteen registers each, 128 bits of them\r\n");

	kputs("UrMach x86-64: the entry stack followed the thread, and is ");
	kputs(percpu()->kernel_rsp == saved_kernel_rsp
	      ? "back where it started\r\n"
	      : "NOT restored — WRONG\r\n");
}


/*
 * The shape a debugger sees, and the two things it must do (#408).
 *
 * Round-tripping is the easy half: what goes out must come back, or a
 * debugger that reads registers and writes them back has quietly altered
 * the thread it was inspecting.
 *
 * The half that matters is where the round trip is deliberately *not* the
 * identity.  Thread state arrives from whoever holds a port to the thread,
 * so every field is attacker-controlled, and three of them are privilege: a
 * code segment naming ring 0, I/O privilege in the flags, or interrupts
 * disabled.  Each is a way to obtain something the caller does not have, and
 * each is stopped by imposing the field rather than copying it.
 *
 * So the test asks for all three at once — the state a hostile caller would
 * send — and checks the frame that comes out is not the one requested.
 */
/*
 * A segment base a thread could plausibly have been given: canonical, in the
 * lower half, and nowhere near anything this kernel maps.  Its only job is to
 * be the kind of value the reverse conversion must accept, so that the value
 * it must refuse is distinguished by *where* it points and not by being
 * strange.
 */
#define USER_BASE_PROBE		0x0000700000010000ULL

static void thread_state_selftest(void)
{
	struct x86_64_thread_state out, back;
	struct x86_64_float_state fstate;
	struct trap_frame frame, untouched;
	uint8_t *area, *copy;
	uint64_t frames;
	int regs_ok, refused, base_refused, applied, float_ok = 1;
	int own_out, own_in;

	/* Distinct values, so a field copied from its neighbour shows up. */
	for (unsigned i = 0; i < sizeof(frame) / 8; i++)
		((uint64_t *)&frame)[i] = 0x5000000000000000ULL + i;

	frame.cs = USER_CS_RPL3;
	frame.ss = USER_DS_RPL3;
	frame.rflags = RFLAGS_IF | 2;

	thread_state_from_frame(&frame, USER_BASE_PROBE,
				USER_BASE_PROBE + PAGE_SIZE_4K, &out);
	own_out = thread_state_is_frame(&out, &frame);

	/*
	 * The bases have to be ones a thread could have before the reverse
	 * direction will take them.  from_frame() reads them from the machine,
	 * and the machine here is the kernel — so gs_base comes back as the
	 * per-CPU block, which is exactly the value the reverse direction is
	 * obliged to refuse (#440).  A real thread's would be a user address;
	 * these stand in for one.
	 */
	out.fs_base = USER_BASE_PROBE;
	out.gs_base = USER_BASE_PROBE + PAGE_SIZE_4K;

	/*
	 * Into a frame with other numbers in it.  And each register is looked
	 * for by its name in the frame, both ways: two that change places on
	 * the way out and again on the way in come back where they were, and a
	 * round trip has nothing to say of them (#1122).
	 */
	for (unsigned i = 0; i < sizeof(frame) / 8; i++)
		((uint64_t *)&frame)[i] = 0x6000000000000000ULL + i;
	applied = thread_state_to_frame(&out, &frame);
	own_in = thread_state_is_frame(&out, &frame);
	thread_state_from_frame(&frame, USER_BASE_PROBE,
				USER_BASE_PROBE + PAGE_SIZE_4K, &back);

	regs_ok = applied && out.rax == back.rax && out.rbx == back.rbx
	       && out.rcx == back.rcx && out.rdx == back.rdx
	       && out.rdi == back.rdi && out.rsi == back.rsi
	       && out.rbp == back.rbp && out.rsp == back.rsp
	       && out.r8  == back.r8  && out.r9  == back.r9
	       && out.r10 == back.r10 && out.r11 == back.r11
	       && out.r12 == back.r12 && out.r13 == back.r13
	       && out.r14 == back.r14 && out.r15 == back.r15
	       && out.rip == back.rip;

	kputs("UrMach x86-64: thread state is ");
	kputdec(x86_64_THREAD_STATE_COUNT);
	kputs(" words, float ");
	kputdec(x86_64_FLOAT_STATE_COUNT);
	kputs(", and seventeen registers ");
	kputs(!regs_ok ? "DO NOT round-trip — WRONG\r\n" :
	      !own_out || !own_in ? "round-trip, and not each to its own place"
				    " in the frame — WRONG (#1122)\r\n" :
	      "round-trip unchanged\r\n");

	/* Now the state a caller would send to gain something. */
	out.cs = KERNEL_CS_SELECTOR;
	out.ss = KERNEL_DS_SELECTOR;
	out.rflags = 0x3000;			/* I/O privilege 3, interrupts off */

	thread_state_to_frame(&out, &frame);

	refused = frame.cs == USER_CS_RPL3
	       && frame.ss == USER_DS_RPL3
	       && (frame.rflags & 0x3000) == 0
	       && (frame.rflags & RFLAGS_IF) != 0;

	kputs("UrMach x86-64: asked for ring 0, iopl 3 and interrupts off, got cs ");
	kputhex64(frame.cs);
	kputs(" rflags ");
	kputhex64(frame.rflags);
	kputs(refused ? " — imposed, not copied\r\n"
			: " — WRONG, the request was honoured\r\n");

	/*
	 * And the one field that cannot be imposed (#440).
	 *
	 * A selector has exactly one right answer, so it is substituted.  A
	 * segment base does not — the point of the field is that the thread
	 * chooses it — so the only answers are yes and no, and a base in the
	 * kernel half has to be no: the trap entry for the four vectors that
	 * can arrive inside the swapgs window decides by asking whether the
	 * loaded base is a kernel address, and a caller who could install one
	 * would be answering that question.
	 *
	 * The frame is compared word for word afterwards, because "refused"
	 * has to mean nothing happened.  A conversion that wrote fifteen
	 * registers and then returned an error would leave a thread built half
	 * out of a request that was rejected.
	 */
	for (unsigned i = 0; i < sizeof(frame) / 8; i++)
		((uint64_t *)&untouched)[i] = ((uint64_t *)&frame)[i];

	out.gs_base = (uint64_t)(uintptr_t)percpu();	/* a kernel address */

	base_refused = !thread_state_to_frame(&out, &frame);
	for (unsigned i = 0; i < sizeof(frame) / 8; i++)
		if (((uint64_t *)&untouched)[i] != ((uint64_t *)&frame)[i])
			base_refused = 0;

	kputs("UrMach x86-64: asked for a gs base of ");
	kputhex64(out.gs_base);
	kputs(base_refused
	      ? " — refused, and the frame is untouched\r\n"
	      : " — WRONG, a thread may name a kernel base\r\n");

	/* And the floating-point image, which must survive a trip through. */
	frames = boot_frames_alloc(2);
	if (frames == 0) {
		kputs("UrMach x86-64: no frames for the float state probe\r\n");
		return;
	}

	area = (uint8_t *)(uintptr_t)phys_to_direct(frames);
	copy = (uint8_t *)(uintptr_t)phys_to_direct(frames + PAGE_SIZE_4K);

	fpu_area_init(area);

	/*
	 * 🔴 The image a new thread starts with, which FXRSTOR loads as it
	 * stands (#786): every exception masked, and every x87 register
	 * empty.  Byte 4 is the ABRIDGED tag, one bit a register, 0 empty --
	 * FFFFH written there gave each new thread a full x87 stack.
	 */
	kputs("UrMach x86-64: a new thread's floating-point image: x87 control ");
	kputhex64(*(uint16_t *)(area + 0));
	kputs(", tag byte ");
	kputhex64(area[4]);
	kputs(", MXCSR ");
	kputhex64(*(uint32_t *)(area + 24));
	kputs(*(uint16_t *)(area + 0) == 0x037F && area[4] == 0 &&
	      *(uint32_t *)(area + 24) == 0x1F80
	      ? " — every exception masked, every x87 register empty\r\n"
	      : " — WRONG, not the initial state (#786)\r\n");

	fpu_save(area);
	for (unsigned i = 0; i < 512; i++)
		copy[i] = area[i];

	float_state_from_area(area, &fstate);
	for (unsigned i = 0; i < 512; i++)
		area[i] = 0;
	if (!float_state_to_area(&fstate, area))
		float_ok = 0;		/* the processor's own image, refused */

	for (unsigned i = 0; i < 512; i++)
		if (area[i] != copy[i])
			float_ok = 0;

	kputs("UrMach x86-64: the floating-point image ");
	kputs(float_ok ? "survives the trip out and back\r\n"
			: "CHANGED — WRONG\r\n");

	/*
	 * 🔴 And one whose MXCSR the restore would fault on is refused, which
	 * has to mean the area is untouched (#786).  The bit is the lowest
	 * one this processor's own mask -- in the image it saved, bytes 28-31,
	 * zero meaning 0000FFBFH (SDM Vol. 1, 253665-093US, §11.6.6) --
	 * does not allow.
	 */
	{
		uint32_t mask = *(uint32_t *)(copy + 28);
		uint32_t bad;
		int mxcsr_refused;

		if (mask == 0)
			mask = 0x0000FFBFU;
		bad = ~mask & (0U - ~mask);
		float_state_from_area(area, &fstate);
		*(uint32_t *)(fstate.fx_image + 24) |= bad;
		for (unsigned i = 0; i < PAGE_SIZE_4K; i++)
			copy[i] = area[i];
		mxcsr_refused = !float_state_to_area(&fstate, area);
		for (unsigned i = 0; i < PAGE_SIZE_4K; i++)
			if (area[i] != copy[i])
				mxcsr_refused = 0;

		kputs("UrMach x86-64: a floating-point image with MXCSR ");
		kputhex64(*(uint32_t *)(fstate.fx_image + 24));
		kputs(", a bit outside the mask ");
		kputhex64(mask);
		kputs(mxcsr_refused
		      ? " — refused, and the area is untouched\r\n"
		      : " — WRONG, accepted, and the restore faults on it (#786)\r\n");
	}

	/*
	 * 🔴 And a component the XSAVE header calls initial reads as its
	 * initial configuration, whatever its bytes hold (#786): the save that
	 * found it initial skipped them, and they keep another time's
	 * registers.  The area fpu_area_init() leaves calls x87 and SSE
	 * initial; a pattern goes where their status, pointers and registers
	 * would be, and none of it may come out.
	 */
	if (fpu_uses_xsave()) {
		int initial;

		fpu_area_init(area);
		for (unsigned i = 2; i < 24; i++)
			area[i] = (uint8_t) (i * 7 + 3);
		for (unsigned i = 32; i < 416; i++)
			area[i] = (uint8_t) (i * 7 + 3);
		float_state_from_area(area, &fstate);
		initial = *(uint16_t *)(fstate.fx_image + 0) == 0x037F;
		for (unsigned i = 2; i < 24; i++)
			if (fstate.fx_image[i] != 0)
				initial = 0;
		for (unsigned i = 32; i < 416; i++)
			if (fstate.fx_image[i] != 0)
				initial = 0;
		kputs(initial
		      ? "UrMach x86-64: an area whose header calls x87 and SSE "
			"initial, with a pattern in their bytes, reads as the "
			"initial state\r\n"
		      : "UrMach x86-64: an area whose header calls x87 and SSE "
			"initial, with a pattern in their bytes, reads as the "
			"pattern — WRONG, another time's registers (#786)\r\n");
	} else
		kputs("UrMach x86-64: an area whose header calls x87 and SSE "
		      "initial: NOT ASKED — no XSAVE here, so no header (#786)\r\n");

	boot_frame_free(frames);
	boot_frame_free(frames + PAGE_SIZE_4K);
}

/*
 * What ring 3 carries in %gs while it runs.  Recognisable, and nothing the
 * kernel would ever have there — seeing it afterwards is proof of a swapgs
 * that did not happen.
 */
#define GS_SENTINEL	0x00000000BADC0FFEULL

/*
 * Ring 3, entered for the first time (#411).
 *
 * Everything this kernel has ever run has been privileged, which is why the
 * syscall path cannot yet be tested: a syscall's entire meaning is the
 * privilege change, so issuing one from ring 0 would prove the instruction
 * exists and nothing more.  There has to be somewhere less privileged to
 * come from.
 *
 * Three separate things are being established, and the third is the one that
 * matters:
 *
 *   that user code *ran* — the witness it stores before doing anything else,
 *   because a fault on the very first instruction would look identical from
 *   the kernel's side;
 *
 *   that it had no rights — HLT stops the processor in ring 0 and is a
 *   general protection fault in ring 3, so which of the two happened is the
 *   answer, and it needs no cooperation from the code being tested;
 *
 *   that the processor agrees — the code segment the fault frame carries is
 *   the machine's own record of the ring it interrupted, and its low two
 *   bits are the claim.  Everything else is inference; this is testimony.
 *
 * It runs in an address space of its own, entered by loading its root and
 * left by loading the kernel's back.  The kernel half is shared into every
 * space, so the stack this function is standing on and the code it will
 * return to are mapped throughout — which is the higher-half design paying
 * for itself at the first moment anything depended on it.
 */
static void ring3_selftest(void)
{
	uint64_t kernel_root = read_cr3();
	uint64_t code_frame = boot_frame_alloc();
	uint64_t data_frame = boot_frame_alloc();
	const struct trap_record *t;
	struct trap_record first, bases, compat, ldt;
	struct trap_paranoid_record window;
	uint64_t witness, answer, wide, kernel_gs;
	uint64_t dr7_after, dr_after;	/* #742: what the window test left */
	pmap_t space;
	uint64_t size;
	uint8_t *dst;
	const uint8_t *src = (const uint8_t *)__user_probe_start;

	if (code_frame == 0 || data_frame == 0) {
		kputs("UrMach x86-64: no frames for the ring-3 probe\r\n");
		return;
	}

	space = pmap_create(0);
	if (space == PMAP_NULL) {
		kputs("UrMach x86-64: no space for the ring-3 probe\r\n");
		return;
	}

	/*
	 * Executable and read-only; writable and not executable.  W^X applies
	 * to a user program exactly as it does to the kernel, and the first
	 * one ever mapped is a good place to start as we mean to go on.
	 */
	if (pmap_enter(space, USER_PROBE_CODE_VA, code_frame,
		       VM_PROT_READ | VM_PROT_EXECUTE, 0) != PMAP_MAP_OK
	 || pmap_enter(space, USER_PROBE_DATA_VA, data_frame,
		       VM_PROT_READ | VM_PROT_WRITE, 0) != PMAP_MAP_OK) {
		kputs("UrMach x86-64: could not map the ring-3 probe\r\n");
		return;
	}

	/* Copied through the direct map: the space it will run in is not ours. */
	size = (uint64_t)(__user_probe_end - __user_probe_start);
	dst = (uint8_t *)(uintptr_t)phys_to_direct(code_frame);
	for (uint64_t i = 0; i < size; i++)
		dst[i] = src[i];

	*(volatile uint64_t *)(uintptr_t)phys_to_direct(data_frame) = 0;

	/*
	 * The entry arms its own way back, because the stack that return has
	 * to land on only exists inside it.
	 *
	 * The other half of the block pair gets a value of its own first.
	 * Until now both halves have held the same address, which made swapgs
	 * a no-op and its absence undetectable — a missing one looked exactly
	 * like a correct one.  Ring 3 runs carrying the sentinel, so anything
	 * the kernel sees afterwards names which instruction ran.
	 */
	kernel_gs = (uint64_t)(uintptr_t)percpu();
	wrmsr(MSR_KERNEL_GS_BASE, GS_SENTINEL);

	write_cr3(space->root_pa);
	user_probe_enter(USER_PROBE_CODE_VA, USER_PROBE_STACK_TOP);

	/*
	 * Kept before the second visit overwrites it.  One record, one armed
	 * expectation: the machinery is deliberately not a stack, so a test
	 * that wants two answers has to take the first one with it.
	 */
	first = *trap_last();

	/* And back in, at the other entry point in the same page. */
	user_probe_enter(USER_PROBE_FSGSBASE_VA, USER_PROBE_STACK_TOP);
	bases = *trap_last();

	/*
	 * And a third, for the calls too wide for the argument registers
	 * (#426).  Before the window test below, because that one arms a
	 * breakpoint on the syscall path and can afford exactly one syscall.
	 */
	user_probe_enter(USER_PROBE_WIDE_VA, USER_PROBE_STACK_TOP);

	/*
	 * And whether ring 3 can leave 64-bit mode (#781): a far jump to the
	 * slot SYSRET steps over.  Kept at once, like the others, since the
	 * next entry overwrites the record.
	 */
	user_probe_enter(USER_PROBE_COMPAT_VA, USER_PROBE_STACK_TOP);
	compat = *trap_last();
	user_probe_enter(USER_PROBE_LDT_VA, USER_PROBE_STACK_TOP);
	ldt = *trap_last();

	/*
	 * And a third time, to be caught in the window itself (#440).
	 *
	 * The NMI test arranges the window's *state*; this one enters the real
	 * thing.  A breakpoint is armed on the first instruction of the syscall
	 * path — the swapgs — and ring 3 issues an ordinary syscall.  An
	 * execution breakpoint is a fault reported before the instruction runs,
	 * so the debug exception is delivered at exactly the boundary where the
	 * processor is at ring 0 and %gs has not been exchanged yet.  Two
	 * instructions wide, hit deliberately.
	 *
	 * Nothing has to be undone afterwards for the syscall to continue: for
	 * an instruction breakpoint the processor sets the resume flag in the
	 * flags it saved, so the return runs the instruction instead of
	 * trapping on it again.
	 */
	trap_paranoid_forget();
	trap_expect(T_DEBUG, TRAP_RESUME_HERE);
	write_dr0((uint64_t)(uintptr_t)syscall_entry);
	write_dr7(DR7_EXEC_DR0);

	user_probe_enter(USER_PROBE_CODE_VA, USER_PROBE_STACK_TOP);

	/*
	 * #742: and every debug register goes back to what a reset leaves,
	 * DR0 too.  Only DR7 was cleared, and DR0 kept syscall_entry: on one
	 * of GitHub's runners, under KVM, a debug exception came back on
	 * syscall_entry long after this test, once in 1776 boots, and halted
	 * the machine.  DR6 goes back to FFFF0FF0H, not to zero: see
	 * DR6_RESET.  Read back below.
	 *
	 * ⚠️ Clearing them is not enough on that kind of runner.  It came back
	 * once more after the read-back had found every one of them clear,
	 * DR0 on syscall_entry and DR7 armed, the values written just above
	 * -- loaded again from outside the guest, since nothing in it writes
	 * them twice.  So a breakpoint nobody here armed no longer stops the
	 * machine: trap.c's debug_came_back() says it, clears them again and
	 * resumes.
	 */
	write_dr7(DR7_RESET);
	for (unsigned i = 0; i < DR_COUNT; i++)
		write_dr(i, 0);
	write_dr6(DR6_RESET);		/* sticky; the hardware never will */
	dr7_after = read_dr7();
	dr_after = 0;
	for (unsigned i = 0; i < DR_COUNT; i++)
		dr_after |= read_dr(i);
	window = *trap_last_paranoid();

	write_cr3(kernel_root);

	wrmsr(MSR_KERNEL_GS_BASE, kernel_gs);

	t = &first;
	witness = *(volatile uint64_t *)(uintptr_t)phys_to_direct(data_frame);
	answer = *(volatile uint64_t *)(uintptr_t)(phys_to_direct(data_frame) + 8);
	wide = *(volatile uint64_t *)(uintptr_t)(phys_to_direct(data_frame) + 16);

	kputs("UrMach x86-64: ring 3 ran and left ");
	kputhex64(witness);
	kputs(", then ");
	kputs(trap_name(t->vector));
	kputs(" from cs ");
	kputhex64(t->cs);
	kputs(witness == USER_PROBE_WITNESS && t->caught
	      && t->vector == T_GENERAL_PROTECTION
	      && (t->cs & 3) == USER_RPL
	      ? " — ring 3, on the processor's own testimony\r\n"
	      : " — WRONG\r\n");

	/*
	 * And the syscall it made from there.  The answer names each argument
	 * register separately, so this reports the value rather than a verdict:
	 * a wrong byte says which register the entry path put in the wrong
	 * place, which a pass/fail would not.
	 */
	kputs("UrMach x86-64: its syscall answered ");
	kputhex64(answer);
	kputs(answer == USER_PROBE_SYSCALL_RESULT
	      ? " — six arguments and a return, through SYSCALL and back\r\n"
	      : " — WRONG, expected 0x060504030201\r\n");

	/*
	 * And the same for a call wider than the argument registers (#426).
	 *
	 * Reported separately rather than folded into the line above, because
	 * they fail for different reasons: the six-argument answer is about
	 * the register contract, and this one is about five words the entry
	 * path pushes onto the kernel stack in an order it decides.  Sixteen
	 * Mach traps take this path, and mach_msg is one of them.
	 */
	kputs("UrMach x86-64: and its eleven-argument call answered ");
	kputhex64(wide);
	kputs(wide == USER_PROBE_WIDE_RESULT
	      ? " — the five above the sixth arrived where a C function looks\r\n"
	      : " — WRONG, expected 0xba987654321\r\n");

	/*
	 * And which block each entry path was reached with.  Ring 3 ran with
	 * the sentinel in %gs, so a path that forgot to swap would have handed
	 * the kernel that value — and kernel code reading %gs:0 would have
	 * been following an address a user program chose.
	 *
	 * Both are checked because they are different code with the same duty:
	 * the syscall entry swaps as its first instruction, the trap stubs
	 * swap only when the saved code segment says the trap came from ring 3.
	 */
	kputs("UrMach x86-64: entered with gs ");
	kputhex64(syscall_probe_gs());
	kputs(" by syscall, ");
	kputhex64(t->gs_base);
	kputs(" by fault, kernel's is ");
	kputhex64(kernel_gs);
	kputs(syscall_probe_gs() == kernel_gs && t->gs_base == kernel_gs
	      ? " — both paths swapped, neither saw the sentinel\r\n"
	      : " — WRONG, a path kept the user's gs\r\n");

	/*
	 * ── And the frames themselves, against addresses known in advance ──
	 *
	 * Everything above asks whether ring 3 ran and came back.  These two ask
	 * whether the entry paths described WHERE it was when it stopped, which
	 * is the field a debugger and an exception handler will read and the one
	 * nothing has ever checked (#409).
	 *
	 * A fault from ring 3 also switches stacks — not through the interrupt
	 * stack table but through rsp0, on the privilege change — so the frame's
	 * address is the other half of that: it must be on the kernel stack the
	 * task-state segment names, while the stack pointer it saved is the
	 * user's.  Two numbers from two different owners, and a missing switch
	 * makes them the same one.
	 */
	{
		uint64_t want_rip = USER_PROBE_FAULT_VA;
		uint64_t want_frame = (desc_rsp0(cpu_number()) & ~15ULL) - 176;
		int rip_ok = first.rip == want_rip;
		int rsp_ok = first.rsp == USER_PROBE_STACK_TOP;
		int frame_ok = first.frame == want_frame;

		kputs("UrMach x86-64: the fault from ring 3 was at rip ");
		kputhex64(first.rip);
		kputs(" rsp ");
		kputhex64(first.rsp);
		kputs(", frame on the kernel stack at ");
		kputhex64(first.frame);
		kputs(rip_ok && rsp_ok && frame_ok
		      ? " — the instruction, its user stack, and the switch\r\n"
		      : " — WRONG, the frame does not describe the probe\r\n");

		if (!rip_ok) {
			kputs("               the HLT is at ");
			kputhex64(want_rip);
			kputs("\r\n");
		}
		if (!rsp_ok) {
			kputs("               its stack was ");
			kputhex64(USER_PROBE_STACK_TOP);
			kputs("\r\n");
		}
		if (!frame_ok) {
			kputs("               the frame should be at ");
			kputhex64(want_frame);
			kputs("\r\n");
		}
	}

	/*
	 * The syscall writes its saved state into the frame at kernel_rsp (#474).
	 * This probe runs in the boot context, which has no pcb, so that is the
	 * frame reserved at the top of the boot stack -- the layout every thread
	 * had until #770 moved a thread's frame into its pcb.  It used to push
	 * three words onto a stack that started at the very top, which is the
	 * same memory and is why thread_get_state() answered a debugger with
	 * kernel stack.  They are read back from the frame the entry switched
	 * to, so a switch that never happened cannot produce them.
	 *
	 * ⚠️ And the stack check is against KERNEL_STACK_USER_FRAME(rsp0), not
	 * rsp0.  The two values are deliberately different: the processor
	 * pushes DOWNWARD from the TSS value, so that one is the frame's end,
	 * while the syscall entry writes the frame from its base.  This check
	 * read `== rsp0' and failed the moment they parted, which is what it is
	 * for.
	 */
	{
		uint64_t want_rip = USER_PROBE_AFTER_SYSCALL_VA;
		uint64_t rsp0 = desc_rsp0(cpu_number());
		int rip_ok = syscall_probe_saved_rip() == want_rip;
		int stack_ok = syscall_probe_kernel_rsp()
			       == KERNEL_STACK_USER_FRAME(rsp0);
		int flags_ok = (syscall_probe_saved_flags() & RFLAGS_IF) != 0;
		int user_rsp_ok =
			syscall_probe_saved_user_rsp() == USER_PROBE_STACK_TOP;

		kputs("UrMach x86-64: the syscall saved rip ");
		kputhex64(syscall_probe_saved_rip());
		kputs(" flags ");
		kputhex64(syscall_probe_saved_flags());
		kputs(" rsp ");
		kputhex64(syscall_probe_saved_user_rsp());
		kputs(" on the kernel stack at ");
		kputhex64(syscall_probe_kernel_rsp());
		kputs(rip_ok && stack_ok && flags_ok && user_rsp_ok
		      ? " — where ring 3 resumes, and the state it resumes in\r\n"
		      : " — WRONG, the entry saved something else\r\n");

		if (!rip_ok) {
			kputs("               it should resume at ");
			kputhex64(want_rip);
			kputs("\r\n");
		}
		if (!stack_ok) {
			kputs("               the kernel stack is at ");
			kputhex64(rsp0);
			kputs("\r\n");
		}
		if (!user_rsp_ok) {
			kputs("               its user stack was ");
			kputhex64(USER_PROBE_STACK_TOP);
			kputs("\r\n");
		}
		if (!flags_ok)
			kputs("               it would resume with interrupts off\r\n");
	}

	/*
	 * And the one that #473 exists about: WHICH stack pointer the return
	 * actually gave back to ring 3.
	 *
	 * The line above says the entry saved the right word.  This one says
	 * the return used it.  They are different claims and only the second
	 * one was ever false: the entry had always parked the value in the
	 * per-CPU block correctly, and the return had always read it back from
	 * there — correctly too, for as long as no other thread entered the
	 * kernel in between.  Any thread that blocked inside a syscall broke
	 * that, and mach_msg blocks on every reply it waits for.
	 *
	 * syscall_probe() poisoned the block while the call was running, which
	 * is that other thread's entry with the scheduling taken out, so the
	 * two kernels answer with two different numbers rather than with the
	 * same number more or less often.
	 */
	{
		uint64_t back = *(volatile uint64_t *)(uintptr_t)
				(phys_to_direct(data_frame) + 24);

		kputs("UrMach x86-64: and came back on stack ");
		kputhex64(back);
		kputs(back == USER_PROBE_STACK_TOP
		      ? " — the thread's own, with the per-CPU slot poisoned "
			"mid-call (#473)\r\n"
		      : " — WRONG, the return took the processor's slot\r\n");

		if (back != USER_PROBE_STACK_TOP) {
			kputs("               the probe's stack is ");
			kputhex64(USER_PROBE_STACK_TOP);
			kputs(", the poison is ");
			kputhex64(USER_PROBE_STOLEN_RSP);
			kputs("\r\n");
		}
	}

	/*
	 * ── And a backtrace from each of these two ────────────────────────
	 *
	 * Both answers are shorter than the four kernel entries', and both are
	 * right to be.
	 *
	 * A fault from ring 3 arrives with the frame pointer a USER program was
	 * holding, and there is no kernel chain above it — the kernel frames
	 * belong to the stack the privilege change switched to, which the
	 * debugger reaches from the trap frame's own address and not from this
	 * register.  So the only correct thing to do with it is refuse, and that
	 * is what is checked.  Walking it would produce names, and they would be
	 * believed.
	 *
	 * ⚠️ This check could not be made until the probe stopped handing ring 3
	 * the kernel's own frame pointer: with that value in place the walk
	 * succeeded, reached x86_64_boot, and looked perfect.
	 */
	{
		unsigned depth = x86_64_backtrace_probe(first.rbp, 0, 0, 0);

		kputs("UrMach x86-64: the frame pointer from ring 3 is ");
		kputhex64(first.rbp);
		kputs(", walked to ");
		kputdec(depth);
		kputs(depth == 0
		      ? " frames — a user's chain is not the kernel's to walk\r\n"
		      : " frames — WRONG, it invented a kernel chain\r\n");
	}

	/*
	 * The syscall's chain runs to its entry and stops there, because the
	 * entry keeps no frame pointer: below it is the register ring 3 was
	 * holding.  See syscall_probe_rbp() for why that is a decision and not
	 * an omission.
	 */
	{
		const char *top = syscall_probe_top();

		kputs("UrMach x86-64: the backtrace from a syscall is ");
		kputdec(syscall_probe_depth());
		kputs(" frames from ");
		kputs(top != 0 ? top : "(no name)");
		kputs(syscall_probe_reached_entry()
		      ? " — it reaches the entry, and stops where ring 3 begins\r\n"
		      : " — WRONG, it does not reach syscall_entry\r\n");
	}

	/*
	 * And whether ring 3 could have written that base itself (#440).
	 *
	 * The trap entry for NMI and its three relatives decides what to do by
	 * asking whether the loaded base is a kernel address.  That is a proof
	 * only while a user program cannot write one, which is why CR4.FSGSBASE
	 * is cleared rather than left as the firmware had it.
	 *
	 * Whether the processor even has the feature is reported alongside,
	 * because the two runs prove different things: on a processor without
	 * it the invalid opcode says nothing about the decision, and on one
	 * with it the same invalid opcode is the decision taking effect.  A
	 * verdict that read the same in both cases would be the emulated
	 * default CPU hiding the answer again.
	 */
	kputs("UrMach x86-64: rdgsbase in ring 3 -> ");
	kputs(trap_name(bases.vector));
	kputs(cpu_has_fsgsbase() ? " (the processor has it, cr4 bit "
				 : " (the processor has not, cr4 bit ");
	kputs(read_cr4() & CR4_FSGSBASE ? "set)" : "clear)");
	kputs(bases.caught && bases.vector == T_INVALID_OPCODE
	      && (bases.cs & 3) == USER_RPL
	      && (read_cr4() & CR4_FSGSBASE) == 0
	      ? " — a user program cannot write its own base\r\n"
	      : " — WRONG, ring 3 reached the segment bases\r\n");

	/*
	 * And whether it can leave 64-bit mode (#781).
	 *
	 * Refused, the far jump is a general protection fault AT the jump,
	 * naming the selector -- 0x18, the descriptor's index with the ring
	 * bits gone, as an error code carries it -- in a frame whose cs is
	 * still 0x2b.  Taken, it is a page fault at offset zero with cs 0x1b:
	 * a program in compatibility mode, which is the door #781 closed.
	 * All four are printed as read, and all four have to match.
	 */
	kputs("UrMach x86-64: a far jump to 0x1b in ring 3 -> ");
	kputs(trap_name(compat.vector));
	kputs(", error ");
	kputhex64(compat.error);
	kputs(", cs ");
	kputhex64(compat.cs);
	kputs(", rip ");
	kputhex64(compat.rip);
	kputs(compat.caught && compat.vector == T_GENERAL_PROTECTION
	      && compat.error == USER_CS32_SELECTOR
	      && compat.cs == USER_CS_RPL3
	      && compat.rip == USER_PROBE_COMPAT_VA
	      ? " — refused where it stands: ring 3 has one code segment\r\n"
	      : " — WRONG, the jump was not refused where it was made (#781)\r\n");

	/*
	 * And the other table (#781): through 0x1f, the LDT's index 3.  With
	 * the LDTR null the jump is a general protection fault naming 0x1c,
	 * before any memory is read; with the LDTR reset left, a page fault at
	 * linear 0x18, where the descriptor would have been read from.
	 */
	kputs("UrMach x86-64: a far jump through the LDT (0x1f) in ring 3 -> ");
	kputs(trap_name(ldt.vector));
	kputs(", error ");
	kputhex64(ldt.error);
	if (ldt.vector == T_PAGE_FAULT) {
		kputs(" at ");
		kputhex64(ldt.cr2);
	}
	kputs(", rip ");
	kputhex64(ldt.rip);
	kputs(ldt.caught && ldt.vector == T_GENERAL_PROTECTION
	      && ldt.error == 0x1c
	      && ldt.cs == USER_CS_RPL3
	      && ldt.rip == USER_PROBE_LDT_VA
	      ? " — refused before the table was read: there is no LDT\r\n"
	      : " — WRONG, the processor walked an LDT (#781)\r\n");

	/*
	 * And the window as ring 3 actually opens it.
	 *
	 * The instruction pointer is the part that makes this the real thing
	 * rather than a reconstruction: it is the address of syscall_entry, so
	 * the exception was delivered inside the syscall path and not somewhere
	 * that merely resembles it.
	 */
	kputs("UrMach x86-64: caught in the real window at ");
	kputhex64(window.rip);
	kputs(", cs ");
	kputhex64(window.cs);
	kputs(", gs ");
	kputhex64(window.gs_on_entry);
	kputs(" -> ");
	kputhex64(window.gs_on_dispatch);
	kputs(window.taken && window.vector == T_DEBUG
	      && window.rip == (uint64_t)(uintptr_t)syscall_entry
	      && (window.cs & 3) == 0
	      && window.gs_on_entry == GS_SENTINEL
	      && window.swapped == 1
	      && window.gs_on_dispatch == kernel_gs
	      ? " — ring 0 with the user's gs, and the entry knew\r\n"
	      : " — WRONG, the syscall window is not covered\r\n");

	/*
	 * And what the window test left in the debug registers (#742), read
	 * back after the reset above.  DR7 reads with its reserved bit 10 set;
	 * none of its enables may be, and DR0 to DR3 must hold nothing.
	 */
	kputs("UrMach x86-64: after the window, dr7 ");
	kputhex64(dr7_after);
	kputs(" and dr0|dr1|dr2|dr3 ");
	kputhex64(dr_after);
	kputs((dr7_after & DR7_ENABLES) == 0 && dr_after == 0
	      ? " — no breakpoint armed, and no address to break on (#742)\r\n"
	      : " — WRONG, the window test left a breakpoint (#742)\r\n");

	/*
	 * And ring 3 reading a page a protect has made read-only (#699).
	 *
	 * protect_user_selftest() reads the leaf; this asks the processor, from
	 * the ring the leaf's U/S bit is for.  The data page is protected
	 * read-only through pmap_protect(), as fork's copy-on-write protects a
	 * parent's pages, and ring 3 reads it: the read must go through and the
	 * HLT after it come back.  A page fault on the read, with the data page
	 * in cr2, is a protect that took the page away from its own task.  Last,
	 * because nothing after it may need the page writable.
	 */
	{
		struct trap_record rd;

		pmap_protect(space, USER_PROBE_DATA_VA,
			     USER_PROBE_DATA_VA + PAGE_SIZE_4K, VM_PROT_READ);
		write_cr3(space->root_pa);
		user_probe_enter(USER_PROBE_READ_VA, USER_PROBE_STACK_TOP);
		rd = *trap_last();
		write_cr3(kernel_root);

		kputs("UrMach x86-64: ring 3 reading its data page after a "
		      "protect to read-only took ");
		kputs(trap_name(rd.vector));
		kputs(" at ");
		kputhex64(rd.rip);
		if (rd.vector == T_PAGE_FAULT) {
			kputs(", cr2 ");
			kputhex64(rd.cr2);
			kputs(", error ");
			kputhex64(rd.error);
		}
		kputs(rd.caught && rd.vector == T_GENERAL_PROTECTION
		      && rd.rip == USER_PROBE_READ_DONE_VA
		      ? " — the read went through and its HLT came back, "
			"PASS (#699)\r\n"
		      : rd.caught && rd.vector == T_PAGE_FAULT
		      && rd.cr2 == USER_PROBE_DATA_VA
		      ? " — WRONG, the read faulted: the protect took U/S "
			"away (#699)\r\n"
		      : " — WRONG, not the trap the read ends in (#699)\r\n");
	}

	/* Ends, not sizes (#612): see user_reachable_selftest(). */
	pmap_remove(space, USER_PROBE_CODE_VA, USER_PROBE_CODE_VA + PAGE_SIZE_4K);
	pmap_remove(space, USER_PROBE_DATA_VA, USER_PROBE_DATA_VA + PAGE_SIZE_4K);
	pmap_destroy(space);
	boot_frame_free(code_frame);
	boot_frame_free(data_frame);
}

/*
 * The descriptor table, checked against the arithmetic rather than against
 * its own comments (#411).
 *
 * SYSCALL and SYSRET are handed one number and derive four selectors from it
 * by addition.  That makes the table's order load-bearing in a way an
 * ordinary GDT's is not: there is no field naming the user code segment, only
 * an offset the processor will add.  Put the descriptors in a different order
 * and nothing complains — until the first return to user mode loads whichever
 * descriptor happens to live at the computed offset, which is how a program
 * in ring 3 ends up holding a kernel data segment.
 *
 * So the check does the processor's arithmetic and looks at what it lands on:
 * the right privilege level, the right kind of segment, and for the 64-bit
 * code selector the long-mode bit that makes it 64-bit at all.
 */
/*
 * What the processor, the hypervisor and the firmware say about the clocks,
 * before anything measures them (#508, phase 1).
 *
 * A census and nothing more: each value is printed as its source gave it,
 * under the name its specification gives it, and none is believed yet --
 * which is why no line here carries a verdict.  It is here so that which
 * sources the calibration trusts is decided from what the machines we have
 * actually answer (TCG and KVM, the CPU models, both boards), not from what
 * the manuals say a machine may answer.
 */
static void freq_census_putsig(const char *sig)
{
	for (int i = 0; i < 12 && sig[i] != '\0'; i++)
		kputc(sig[i] >= 0x20 && sig[i] < 0x7f ? sig[i] : '.');
}

static void freq_census(void)
{
	struct freq_cpuid	cpu;
	struct freq_hypervisor	hv;
	struct acpi_pm_timer	pm;
	struct acpi_hpet	hpet;

	freq_cpuid_read(&cpu);
	kputs("UrMach x86-64: frequency census: CPUID highest leaf ");
	kputhex64(cpu.max_leaf);
	if (cpu.has_15) {
		kputs("; 0x15 crystal ");
		kputdec(cpu.crystal_hz);
		kputs(" Hz, TSC/crystal ");
		kputdec(cpu.tsc_numerator);
		kputs("/");
		kputdec(cpu.tsc_denominator);
	} else {
		kputs("; 0x15 not offered");
	}
	if (cpu.has_16) {
		kputs("; 0x16 base ");
		kputdec(cpu.base_mhz);
		kputs(" max ");
		kputdec(cpu.max_mhz);
		kputs(" bus ");
		kputdec(cpu.bus_mhz);
		kputs(" MHz");
	} else {
		kputs("; 0x16 not offered");
	}
	kputs("\r\n");

	freq_hypervisor_read(&hv);
	kputs("UrMach x86-64: frequency census: ");
	if (!hv.present) {
		kputs("no hypervisor bit\r\n");
	} else {
		kputs("hypervisor \"");
		freq_census_putsig(hv.signature);
		kputs("\", highest leaf ");
		kputhex64(hv.max_leaf);
		if (hv.has_timing) {
			kputs("; 0x40000010 TSC ");
			kputdec(hv.tsc_khz);
			kputs(" kHz, bus ");
			kputdec(hv.bus_khz);
			kputs(" kHz");
		} else {
			kputs("; 0x40000010 not offered");
		}
		if (hv.is_kvm) {
			kputs("; KVM features ");
			kputhex64(hv.kvm_features);
			if (!hv.kvmclock_asked) {
				kputs("; kvmclock not offered");
			} else if (hv.kvmclock_version == 0) {
				kputs("; kvmclock asked, the host wrote nothing");
			} else {
				kputs("; kvmclock implies TSC ");
				kputdec(hv.kvmclock_tsc_hz);
				kputs(" Hz (mul ");
				kputhex64(hv.kvmclock_mul);
				kputs(", shift ");
				if (hv.kvmclock_shift < 0)
					kputc('-');
				kputdec(hv.kvmclock_shift < 0
					? -hv.kvmclock_shift : hv.kvmclock_shift);
				kputs(", flags ");
				kputhex64(hv.kvmclock_flags);
				kputs(")");
			}
		}
		kputs("\r\n");
	}

	acpi_pm_timer(&pm);
	kputs("UrMach x86-64: frequency census: ACPI PM timer: ");
	if (!pm.fadt_found) {
		kputs("no FADT\r\n");
	} else {
		kputs("PM_TMR_BLK ");
		kputhex64(pm.blk);
		kputs(", PM_TMR_LEN ");
		kputdec(pm.len);
		kputs(", ");
		kputdec(pm.width);
		kputs(" bits");
		if (pm.has_xblk) {
			kputs(", X_PM_TMR_BLK space ");
			kputdec(pm.xblk.space_id);
			kputs(" at ");
			kputhex64(pm.xblk.address);
		} else {
			kputs(", no X_PM_TMR_BLK (a table too short for it)");
		}
		if (pm.hw_reduced)
			kputs(" — hardware-reduced ACPI: no fixed timer");
		else if (pm.address == 0)
			kputs(" — the FADT states no timer");
		else {
			kputs(" — the timer is at ");
			kputs(pm.space_id == ACPI_GAS_IO ? "port " : "memory ");
			kputhex64(pm.address);
		}
		kputs("\r\n");
	}

	acpi_hpet(&hpet);
	kputs("UrMach x86-64: frequency census: HPET table: ");
	if (!hpet.found) {
		kputs("none\r\n");
	} else {
		kputs("base space ");
		kputdec(hpet.base.space_id);
		kputs(" at ");
		kputhex64(hpet.base.address);
		kputs(", REV_ID ");
		kputdec(hpet.block_id & 0xff);
		kputs(", NUM_TIM_CAP ");
		kputdec((hpet.block_id >> 8) & 0x1f);
		kputs(", COUNT_SIZE_CAP ");
		kputdec((hpet.block_id >> 13) & 1);
		kputs(", LEG_RT_CAP ");
		kputdec((hpet.block_id >> 15) & 1);
		kputs(", VENDOR_ID ");
		kputhex64(hpet.block_id >> 16);
		kputs(", number ");
		kputdec(hpet.number);
		kputs(", minimum tick ");
		kputdec(hpet.min_tick);
		kputs(", page protection ");
		kputdec(hpet.page_protection & 0xf);
		kputs("\r\n");
	}
}

/*
 * The kernel learns to measure time (#409).
 *
 * Everything proved on this target so far has been a conjunction of facts —
 * this happened, that value arrived — and never a duration, because there was
 * nothing to measure one with.  The local APIC timer needs one before it can
 * be programmed: it counts at a rate derived from a crystal the processor
 * does not reliably name, so the rate has to be measured against something
 * that does name itself, and the 8254 does.
 *
 * ⚠️ What this line proves, and what it does not.  Under emulation the
 * measured frequency is not the machine's: how fast the 8254 counts and how
 * fast the timestamp counter advances are two separate fictions, and their
 * ratio is invented.  What is established here is that the *mechanism* works
 * — the ruler counts down, the counter advances, the arithmetic is right,
 * and two independent measurements agree.  The number itself is a bare-metal
 * question.  Both runs are printed rather than only the verdict, because the
 * spread between them is the interesting part and a pass/fail would hide the
 * one number worth looking at.
 */
/*
 * Each exact source's statement, how far it is from what the rulers measured,
 * and what was made of it -- by the rules time/exact.c states.  A source that
 * contradicts the rulers is WRONG.  `all' names the sources that state
 * nothing as well, for a clock every source could have a rate for.
 */
static void exact_sources_print(const struct exact_choice *s, int all)
{
	unsigned	id;
	int		first = 1;

	for (id = 0; id < FREQ_EXACT; id++) {
		if (s->verdict[id] == EXACT_ABSENT && !all)
			continue;
		kputs(first ? "" : ", ");
		first = 0;
		kputs(freq_exact_name(id));
		if (s->verdict[id] == EXACT_ABSENT) {
			kputs(" states none");
			continue;
		}
		kputs(" ");
		kputdec(s->hz[id] / 1000);
		kputs(" kHz");
		switch (s->verdict[id]) {
		case EXACT_UNCHECKED:
			kputs(", not believed: nothing was measured to check it");
			break;
		case EXACT_ADOPTED:
			kputs(", ");
			kputdec(s->ppm[id]);
			kputs(" ppm from the rulers: adopted");
			break;
		case EXACT_AGREES:
			kputs(", agreeing with it");
			break;
		case EXACT_NOT_USED:
			kputs(", ");
			kputdec(s->apart_ppm[id]);
			kputs(" ppm from the adopted value: not used");
			break;
		case EXACT_CONTRADICTS:
			kputs(", WRONG: ");
			kputdec(s->ppm[id]);
			kputs(" ppm from the rulers, who allow ");
			kputdec(s->bound_ppm);
			break;
		}
	}
}

/*
 * Where the TSC's rate came from (#508): exact_sources_print() over the three
 * sources, then the rate and who gave it.
 */
static void tsc_source_selftest(void)
{
	const struct exact_choice	*s = tsc_source();
	unsigned			id;

	kputs("UrMach x86-64: the TSC's exact sources: ");
	exact_sources_print(s, 1);
	if (s->adopted >= 0) {
		kputs(" — the TSC runs at ");
		kputdec(tsc_hz() / 1000);
		kputs(" kHz, by ");
		kputs(freq_exact_name((unsigned)s->adopted));
		kputs("\r\n");
	} else if (s->measured != 0) {
		for (id = 0; id < FREQ_EXACT; id++)
			if (s->verdict[id] != EXACT_ABSENT)
				break;
		kputs(id == FREQ_EXACT ? " — none states a rate, so the rulers' "
				       : " — none agreed, so the rulers' ");
		kputdec(s->measured / 1000);
		kputs(" kHz stands\r\n");
	} else {
		kputs(" — nothing measured, nothing adopted\r\n");
	}
}

/*
 * What CPU_SPIN_BUDGET lasts here (#604).  The budget is a count of pauses,
 * and a pause lasts what the processor -- or the emulator -- makes it last,
 * so the only way to say what a wait gave up after is to time some.  A
 * hundred thousand of them against the calibrated clock, reported and not
 * judged: there is no right answer to hold it to.
 */
#define SPIN_SAMPLE	100000ULL

static void spin_budget_selftest(void)
{
	uint64_t hz = tsc_hz(), t0, t1, ticks;
	uint64_t i;

	t0 = rdtsc_ordered();
	for (i = 0; i < SPIN_SAMPLE; i++)
		cpu_pause();
	t1 = rdtsc_ordered();
	ticks = t1 - t0;

	kputs("UrMach x86-64: spin budget ");
	kputdec(CPU_SPIN_BUDGET);
	kputs(" pauses; ");
	kputdec(SPIN_SAMPLE);
	kputs(" of them took ");
	kputdec(ticks);
	kputs(" TSC ticks");
	if (hz < 1000) {
		kputs(", and with no calibrated rate that is all there is to "
		      "say\r\n");
		return;
	}
	kputs(", so a wait that runs out gave up after about ");
	kputdec(ticks * (CPU_SPIN_BUDGET / SPIN_SAMPLE) / (hz / 1000));
	kputs(" ms on this processor\r\n");
}

static void tsc_selftest(void)
{
	const struct rulers_verdict	*v;
	struct kernel_ruler		*k;
	uint64_t			w;
	unsigned			i, id, n = tsc_calibrate_runs();
	int				first = 1;

	(void) tsc_calibrate();
	v = rulers_verdict();
	k = rulers_get(RULER_8254);

	kputs("UrMach x86-64: timestamp counter measured against the 8254 at ");
	for (i = 0; i < n; i++) {
		kputs(i == 0 ? "" : (i + 1 == n ? " and " : ", "));
		kputdec((unsigned)(tsc_hz_run(i) / 1000000));
	}
	kputs(" MHz (ends within ");
	for (i = 0; i < n; i++) {
		kputs(i == 0 ? "" : (i + 1 == n ? " and " : ", "));
		kputdec(tsc_window_ppm(i));
	}
	kputs(" ppm), ");
	/* not judged here (#839) */
	kputs(tsc_is_invariant() ? "invariant" : "NOT invariant (#318)");
	/*
	 * No WRONG here even when this ruler found no median: the others vote
	 * without it, and the line below says whether the TSC was calibrated.
	 */
	if (k->tsc.hz == 0) {
		kputs(" — no median agreed with another run in ");
		kputdec(tsc_calibrate_attempts());
		kputs(" attempts\r\n");
	} else {
		kputs(" — the median, ");
		kputdec(k->tsc.hz / 1000);
		kputs(" kHz, on attempt ");
		kputdec(tsc_calibrate_attempts());
		if (tsc_set_aside() >= 0) {
			kputs(", run ");
			kputdec((unsigned)tsc_set_aside());
			kputs(" set aside as the one that disagreed");
		}
		kputs("\r\n");
	}

	/*
	 * The vote (#508, time/rulers.h): the TSC as every ruler measured it,
	 * each with its widest bracket, and what was believed.
	 */
	kputs("UrMach x86-64: the TSC against each ruler: ");
	for (id = 0; id < RULERS; id++) {
		k = rulers_get(id);
		if (!k->present)
			continue;
		kputs(first ? "" : ", ");
		first = 0;
		kputs(k->name);
		if (k->tsc.hz == 0) {
			kputs(" no median");
			continue;
		}
		w = 0;
		for (i = 0; i < RULER_RUNS; i++)
			if (k->tsc.run_hz[i] != 0 && k->tsc.run_ppm[i] > w)
				w = k->tsc.run_ppm[i];
		kputs(" ");
		kputdec(k->tsc.hz / 1000);
		kputs(" kHz (");
		kputdec(w);
		kputs(" ppm)");
	}
	if (v->hz == 0) {
		kputs(" — WRONG, no ruler produced a median, so the TSC is left "
		      "uncalibrated and its consumers say NOT ASKED (#586)\r\n");
		tsc_source_selftest();
		return;
	}
	if (v->answered == 1) {
		kputs(" — one ruler answered, so there was no vote: ");
	} else if (v->no_majority) {
		kputs(" — no two agree, so the ");
		kputs(rulers_get((unsigned)v->kept)->name);
		kputs("'s, whose ends were narrowest, is kept: ");
	} else if (v->dissenter >= 0) {
		kputs(" — the ");
		kputs(rulers_get((unsigned)v->dissenter)->name);
		kputs(" disagrees with the other two and is not used: ");
	} else {
		kputs(" — they agree: ");
	}
	kputdec(v->hz / 1000);
	kputs(" kHz\r\n");
	tsc_source_selftest();
}

/*
 * #318: the timebase's source, chosen from what the machine declares once the
 * TSC is calibrated, and why -- every boot, release kernels too, since it is
 * what the time is read from.  timebase_wrong() states the rule apart from
 * the code that applies it, and a source that is not the rule's is WRONG.
 */
static void timebase_begin(void)
{
	const char	*wrong;

	timebase_start(tsc_hz());
	kputs("UrMach x86-64: timebase: on ");
	kputs(timebase_source_name());
	kputs(" at ");
	kputdec(timebase_hz());
	kputs(" Hz");
	if (timebase_width() == 32)
		kputs(", read as a 32-bit count");
	kputs(" -- ");
	kputs(timebase_asked());
	kputs(timebase_why());
	wrong = timebase_wrong();
	if (wrong != (const char *) 0) {
		kputs(" -- WRONG, the rule names ");
		kputs(wrong);
	}
	kputs(" (#318)\r\n");
}

/*
 * #593, for #318's question: what one read of each clock costs, in TSC cycles
 * -- the least of sixteen, because the least is the read nothing interrupted.
 * A timebase is read on every clock_gettime(), and under an emulator a
 * device register is an exit to the host where the TSC is an instruction.
 */
static uint32_t tsc_read32(void)
{
	return (uint32_t)rdtsc();
}

static uint64_t read_cost(uint32_t (*rd)(void))
{
	uint64_t best = ~0ULL;

	for (unsigned i = 0; i < 16; i++) {
		uint64_t t0 = rdtsc_ordered();

		(void)rd();
		t0 = rdtsc_ordered() - t0;
		if (t0 < best)
			best = t0;
	}
	return best;
}

static void read_costs(void)
{
	kputs("UrMach x86-64: one read, in TSC cycles, the least of 16: the "
	      "TSC ");
	kputdec(read_cost(tsc_read32));
	if (pmtimer_present()) {
		kputs(", the PM timer ");
		kputdec(read_cost(pmtimer_read));
	}
	if (hpet_present()) {
		kputs(", the HPET ");
		kputdec(read_cost(hpet_read32));
	}
	kputs(" (#593, for #318)\r\n");
}

/*
 * The rulers the machine has besides the 8254 (#508): found, made readable,
 * and described.  What the TSC measures against each, and their vote, is
 * tsc_selftest()'s line -- which runs after this.
 */
static void rulers_selftest(void)
{
	rulers_find();

	kputs("UrMach x86-64: ACPI PM timer: ");
	if (!pmtimer_present()) {
		kputs("none — the FADT states no timer, or the platform is "
		      "hardware-reduced\r\n");
	} else {
		kputs(pmtimer_is_io() ? "port " : "memory ");
		kputhex64(pmtimer_address());
		kputs(", ");
		kputdec(pmtimer_width());
		kputs(" bits, ");
		kputdec(PMTIMER_HZ);
		kputs(" Hz by specification\r\n");
	}

	kputs("UrMach x86-64: HPET: ");
	if (!hpet_present()) {
		kputs("none — no table, or a block whose capability register "
		      "does not add up\r\n");
		read_costs();
		return;
	}
	kputs("at ");
	kputhex64(hpet_address());
	kputs(", period ");
	kputdec(hpet_period_fs());
	kputs(" fs (");
	kputdec(hpet_hz());
	kputs(" Hz), ");
	kputs(hpet_counter_64() ? "64" : "32");
	kputs("-bit counter, ");
	kputdec(hpet_comparators());
	kputs(" comparators, vendor ");
	kputhex64(hpet_vendor());
	kputs(hpet_started_here() ? ", started here" : ", already running");
	if (hpet_legacy_found_on())
		kputs("; LegacyReplacement was left on: switched off (#593)");
	if (hpet_comparators_found_on() != 0) {
		kputs("; comparators ");
		kputhex64(hpet_comparators_found_on());
		kputs(" (one bit each) were left interrupting: silenced (#593)");
	}
	kputs("\r\n");
	read_costs();
}

/*
 * delay() (#624, time/delay.c): each of its three waits, timed by a counter
 * other than its own, must last at least what it was asked.  Two counters
 * agree to the calibration's ppm and each reads to a fraction of a
 * microsecond, so a right wait can measure up to 0.1% and 1 us short; one
 * that returned early, or counted in the wrong unit, is far outside that.
 * The order of the counters is delay()'s own: the TSC, the HPET, the PM timer.
 *
 * 🔴 UNDER A HYPERVISOR THE TWO COUNTERS NEED NOT AGREE SO WELL (#658).  The
 * HPET and the PM timer run on the host's clock, which the host's NTP may be
 * slewing (time/exact.c), while the TSC's rate is the exact source's.  Every
 * pair here has the TSC on one side and a ruler on the other, so a right wait
 * can come out as far apart as this boot measured the rulers from that
 * source.  On OMEGA, with the host's timesyncd correcting over a noisy path,
 * that was 14374 ppm: the TSC's 2000 us took 1973 by the HPET, and the
 * HPET's and the PM timer's took 2031 by the TSC, where 2002 is the usual.
 * So under a hypervisor, with an exact source adopted, the floor also allows
 * that distance, and the starting line says how much.  On bare metal the
 * rulers are crystals, and the floor stays where it was.
 */
#define DELAY_TEST_US	2000

/*
 * #679: and a ceiling, where there was only the floor and a wait a thousand
 * times too long passed.  Four times what was asked: over the 884 boots of
 * GitHub's runners since 15/11, under TCG and KVM, the longest of 2652 waits
 * of 2000 us took 2967 by another counter, and the 99th in a hundred under
 * 2100.  A wait over it is asked once more before it is called long -- a host
 * that took the processor away for a while does not do it twice in a row
 * often, and a wait counted on the wrong scale is long every time.
 */
#define DELAY_TEST_CEILING	(4 * DELAY_TEST_US)

static const char *const delay_counter[] = {
	"the TSC", "the HPET", "the PM timer"
};

static int delay_counter_present(int c)
{
	switch (c) {
	case 0:		return tsc_hz() != 0;
	case 1:		return hpet_present();
	default:	return pmtimer_present();
	}
}

/*
 * #679: whether a counter that is there may be waited on, and time a wait --
 * the TSC with a rate, the HPET and the PM timer as delay() itself decides:
 * heard counting by the TSC's calibration, named by nothing since, and no
 * wait on it run out (time/delay.h).
 */
static int delay_counter_waitable(int c)
{
	switch (c) {
	case 0:		return tsc_hz() != 0;
	case 1:		return delay_counter_usable(RULER_HPET);
	default:	return delay_counter_usable(RULER_PM);
	}
}

static uint64_t delay_counter_read(int c)
{
	switch (c) {
	case 0:		return rdtsc_ordered();
	case 1:		return hpet_read32();
	default:	return pmtimer_read();
	}
}

static uint64_t delay_counter_us(int c, uint64_t from, uint64_t to)
{
	switch (c) {
	case 0:
		return (to - from) * 1000000 / tsc_hz();
	case 1:
		return (uint64_t)(uint32_t)(to - from) * 1000000 / hpet_hz();
	default:
		return (uint64_t)pmtimer_delta((uint32_t)from, (uint32_t)to) *
		    1000000 / PMTIMER_HZ;
	}
}

static void delay_selftest(void)
{
	static int (*const wait[])(unsigned) = {
		delay_tsc_us, delay_hpet_us, delay_pmtimer_us
	};
	const struct exact_choice *src = tsc_source();
	uint64_t	apart = 0;
	unsigned	floor, asked = 0, short_waits = 0, long_waits = 0, tries;
	uint64_t	first = 0, most = 0;
	int		waited = 0;
	uint64_t	t0, t1, us = 0, least = ~0ULL;
	int		w, by;

	if (freq_under_hypervisor() && src->adopted >= 0)
		apart = src->ppm[src->adopted];
	floor = DELAY_TEST_US - DELAY_TEST_US / 1000 - 1 -
	    (unsigned)(DELAY_TEST_US * apart / 1000000);

	kputs("delay: starting -- each of its waits timed by another counter (#624)");
	if (apart != 0) {
		kputs("; under a hypervisor the rulers were ");
		kputdec(apart);
		kputs(" ppm from the TSC's exact source, and a wait may come "
		      "out that much short (#658)");
	}
	kputs("\r\n");
	for (w = 0; w < 3; w++) {
		kputs("delay: [");
		kputdec(w + 1);
		kputs("] ");
		kputs(delay_counter[w]);
		if (!delay_counter_present(w)) {
			kputs(" is not there -- not asked\r\n");
			continue;
		}
		if (!delay_counter_waitable(w)) {
			kputs(" is there and not to be waited on: the TSC's"
			      " calibration did not hear it count, a vote or the"
			      " watchdog named it, or a wait on it ran out (#679)"
			      " -- not asked\r\n");
			continue;
		}
		for (by = 0; by < 3; by++)
			if (by != w && delay_counter_waitable(by))
				break;
		if (by == 3) {
			kputs(": nothing else to time its wait by -- not asked\r\n");
			continue;
		}
		for (tries = 0; tries < 2; tries++) {
			t0 = delay_counter_read(by);
			waited = wait[w](DELAY_TEST_US);
			t1 = delay_counter_read(by);
			us = delay_counter_us(by, t0, t1);
			if (tries == 0)
				first = us;
			if (!waited || us <= DELAY_TEST_CEILING)
				break;
		}
		if (!waited) {
			kputs("'s wait ran out its budget: the counter stopped on"
			      " the way (#679) -- not asked\r\n");
			continue;
		}
		asked++;
		if (us < least)
			least = us;
		if (us > most)
			most = us;
		kputs("'s ");
		kputdec(DELAY_TEST_US);
		kputs(" us took ");
		kputdec(us);
		kputs(" us by ");
		kputs(delay_counter[by]);
		if (us < floor) {
			short_waits++;
			kputs(" -- short");
		} else if (us > DELAY_TEST_CEILING) {
			long_waits++;
			kputs(" -- long, and ");
			kputdec(first);
			kputs(" us the time before (#679)");
		} else if (tries > 0) {
			kputs(", asked once more after a first wait of ");
			kputdec(first);
			kputs(" us (#679)");
		}
		kputs("\r\n");
	}
	if (long_waits != 0) {
		kputs("delay: WRONG -- ");
		kputdec(long_waits);
		kputs(" of ");
		kputdec(asked);
		kputs(" waits lasted more than four times what they were asked,"
		      " twice running (#679)\r\n");
	}
	if (short_waits != 0) {
		kputs("delay: WRONG -- ");
		kputdec(short_waits);
		kputs(" of ");
		kputdec(asked);
		kputs(" waits lasted less than they were asked\r\n");
	} else if (asked != 0 && long_waits == 0) {
		/* the value read, not the one asked: with the allowance they differ (#658) */
		kputs("delay: PASS -- ");
		kputdec(asked);
		kputs(" waits of ");
		kputdec(DELAY_TEST_US);
		kputs(" us lasted at least ");
		kputdec(least);
		kputs(" and at most ");
		kputdec(most);
		kputs(" us by another counter, the ceiling ");
		kputdec(DELAY_TEST_CEILING);
		kputs(" us (#679)");
		if (apart != 0) {
			kputs(", the floor ");
			kputdec(floor);
			kputs(" us with the rulers' distance allowed (#658)");
		}
		kputs("\r\n");
	} else if (asked == 0) {
		kputs("delay: NOT ASKED -- no counter's wait was made and timed"
		      " by another (#679)\r\n");
	}
}

/*
 * The rulers that are ports are the kernel's, and a claim cannot take them
 * (#508); nor the PCI configuration ports (#597).  Asked of device_md_io_reserved() itself -- the function
 * ds_master_device_io_port_claim() asks -- so this line cannot say a port is
 * kept while the claim path lets it go; io_claim_race's arm [5] asks the
 * same question from a task, through the claim.
 */
static void rulers_kept_one(unsigned int base, unsigned int count,
			    int *first)
{
	const char *owner = device_md_io_reserved(base, count);

	kputs(*first ? "" : ", ");
	*first = 0;
	kputhex64(base);
	if (count > 1) {
		kputs("..");
		kputhex64(base + count - 1);
	}
	kputs(" ");
	/* not judged here (#839) */
	kputs(owner ? owner : "NOT KEPT");
}

static void rulers_kept_selftest(void)
{
	int first = 1;
	int all = 1;

	kputs("UrMach x86-64: legacy ports the kernel keeps: ");
	rulers_kept_one(0x40, 4, &first);
	all &= device_md_io_reserved(0x40, 4) != 0;
	rulers_kept_one(0x61, 1, &first);
	all &= device_md_io_reserved(0x61, 1) != 0;
	if (pmtimer_present() && pmtimer_is_io()) {
		rulers_kept_one((unsigned int)pmtimer_address(), 4, &first);
		all &= device_md_io_reserved((unsigned int)pmtimer_address(),
					     4) != 0;
	}
	kputs(all ? "\r\n" : " — WRONG, a ruler can be claimed\r\n");

	/*
	 * #597: on a line of its own, because the rulers' line is already
	 * most of the console's 256 bytes.
	 */
	first = 1;
	kputs("UrMach x86-64: configuration ports the kernel keeps: ");
	rulers_kept_one(0xCF8, 8, &first);
	kputs(device_md_io_reserved(0xCF8, 8) != 0
	      ? "\r\n" : " — WRONG, a task can reach them\r\n");
}

/*
 * The tick (#409).
 *
 * Counted per processor, because the timer is per processor and a single
 * total could not tell a machine where every processor ticks from one where
 * the boot processor ticks eight times as often. That distinction is the
 * entire reason for preferring the local APIC timer to the 8254, so the
 * counter has to be able to express it.
 */
static volatile uint64_t ticks[SMP_MAX_CPUS];

/*
 * When the first and the last tick of a window happened, per processor, so
 * the rate can be measured against a clock that is not the one under test.
 *
 * ── Why the average and not the shortest gap ──────────────────────────
 *
 * The count says the timer fired; this says how *fast*. They are separated
 * because they are spoiled by different things: a host that takes the
 * emulator off the processor deletes ticks from a count, rarely but really —
 * five boots gave 99 of 100 and a sixth gave 96 — and no bound tight enough
 * to be worth having can also absorb that.
 *
 * ⚠️ The first attempt here took the *shortest* gap, on the reasoning that a
 * stall can only ever lengthen a gap, never make the timer run fast. That
 * reasoning is wrong on this emulator, and it was written into a comment
 * before the machine was asked: the measured minimum came back at 1.99, 2.71
 * and 2.95 million counter units against a period of 6.00 million. QEMU
 * catches up after a stall, so ticks do arrive closer together than one
 * period.
 *
 * The average over the whole window survives that, because a stall and the
 * catch-up that follows it cancel: whatever time was lost is still inside
 * the span being divided. What it does not survive is a *deleted* tick,
 * which inflates it by one period's share — a percent or two at this length,
 * and that is what the tolerance is for.
 */
static volatile uint64_t first_tsc[SMP_MAX_CPUS];
static volatile uint64_t last_tsc[SMP_MAX_CPUS];

/*
 * Every gap, for one processor, so the rate can be taken as a median.
 *
 * ⚠️ The average was the second attempt and it is wrong too, for a reason
 * the first version of this comment got backwards. It claimed a deleted tick
 * inflates the mean "by a percent or two". It does not: the mean is the span
 * divided by the gaps observed, so losing five ticks of a hundred inflates it
 * by 99/94 — five percent. Measured: 6319223 against a period of 6007462,
 * which is exactly that, and it tripped a five percent bound.
 *
 * So the count and the mean are not two independent views. The same stall
 * spoils both, and in the same proportion.
 *
 * A median is the right estimator here and the reason is the shape of the
 * contamination: a few gaps are much too long, because the host stalled, and
 * a few are much too short, because the emulator caught up afterwards. Both
 * kinds sit at the ends of the sorted order and neither moves the middle.
 */
#define TICK_MAX_GAPS	256

static volatile uint64_t gaps[TICK_MAX_GAPS];
static volatile unsigned ngaps;
static volatile uint32_t gap_cpu;

static void timer_tick(struct trap_frame *frame)
{
	uint32_t id = (uint32_t) cpu_number();	/* by number (#663) */
	uint64_t now = rdtsc();
	uint64_t prev = last_tsc[id];

	(void)frame;

	ticks[id]++;
	last_tsc[id] = now;

	/*
	 * The counter is read unordered on purpose: a handful of cycles of skew
	 * against a span of millions is not worth an lfence on every tick.
	 */
	if (prev == 0)
		first_tsc[id] = now;
	else if (id == gap_cpu && ngaps < TICK_MAX_GAPS)
		gaps[ngaps++] = now - prev;

	/*
	 * Acknowledged here and not by the caller. An interrupt that is never
	 * acknowledged does not repeat, so forgetting this gives exactly one
	 * tick and then a clock that has stopped — which reads as a timer that
	 * was never armed rather than as one that was.
	 */
	lapic_eoi();
}

/*
 * The tick, checked against the ruler that measured it.
 *
 * A timer verified against its own calibration would be checking arithmetic
 * against itself. This counts real interrupts over an interval measured by
 * the 8254, which is a different device from the one being tested, so the
 * two can disagree — and a rate that is wrong by a factor shows up as a
 * count that is wrong by the same factor.
 *
 * ── Why five hundred hertz and a fifth of a second ───────────────────
 *
 * Both numbers were measured rather than picked. One 8254 countdown reaches
 * about fifty-five milliseconds, so a longer window is several of them —
 * four here, which makes the phase error below a smaller fraction of the
 * count and lets the tolerance be tight.
 *
 * The rate is where the environment stops keeping up, found by sweeping it
 * under `-smp 4`:
 *
 *     100 Hz -> 19 of 20      500 Hz -> 99 of 100
 *     200 Hz -> 39 of 40     1000 Hz -> 193, 191, 191, 190 of 200
 *
 * Up to five hundred the deficit is exactly one, on every processor, every
 * time — that is phase and nothing else. At a thousand the emulator starts
 * losing interrupts, unevenly. So five hundred is the fastest rate this can
 * ask for and still be measuring the kernel rather than the emulator, and
 * asking for more would be building a test whose failures have to be
 * explained away.
 */
#define TICK_TEST_HZ	500u
#define TICK_TEST_US	50000u
#define TICK_TEST_WINDOWS	4u

static void tick_reset(void)
{
	for (unsigned id = 0; id < SMP_MAX_CPUS; id++) {
		ticks[id] = 0;
		first_tsc[id] = 0;
		last_tsc[id] = 0;
	}
	ngaps = 0;
	gap_cpu = (uint32_t) cpu_number();
}

/*
 * The middle value, by insertion sort in place.
 *
 * A hundred elements at boot, so the cost of the simplest algorithm that is
 * obviously right is nothing, and obviously right is what a measurement
 * everything else is checked against ought to be.
 */
static uint64_t median_gap(void)
{
	unsigned n = ngaps;

	if (n == 0)
		return 0;

	for (unsigned i = 1; i < n; i++) {
		uint64_t v = gaps[i];
		unsigned j = i;

		while (j > 0 && gaps[j - 1] > v) {
			gaps[j] = gaps[j - 1];
			j--;
		}
		gaps[j] = v;
	}

	return gaps[n / 2];
}

/* What one tick should measure, in counter units. Zero if the TSC did not
 * calibrate, in which case the period cannot be checked and says so (#586). */
static uint64_t tick_expected_period(void)
{
	return tsc_hz() ? tsc_hz() / TICK_TEST_HZ : 0;
}

static void tick_window(void)
{
	for (unsigned i = 0; i < TICK_TEST_WINDOWS; i++)
		pit_delay_us(TICK_TEST_US);
}

/*
 * #679: asked of a window the 8254 timed, before what it held is judged.  A
 * window pit_delay_us() never waited -- an 8254 whose channel 2 did not count
 * for the calibration, or whose output never rose -- held nothing, and an empty count from it
 * is not a wrong answer: the test says it did not ask, and why, by the
 * 8254's own words (time/pit.h).  Under QEMU's pit=off ten self-tests said
 * WRONG of such windows, every one of them a count of zero.  Returns 1 when
 * it said so.
 */
static int pit_not_asked(const char *question)
{
	const char *why = pit_refusal();

	if (why == 0)
		return 0;
	kputs("UrMach x86-64: NOT ASKED, ");
	kputs(why);
	kputs(" -- ");
	kputs(question);
	kputs(" (#679)\r\n");
	return 1;
}

/* How many ticks the window should hold, and how far out is still the rate. */
#define TICK_WANT	((uint64_t)TICK_TEST_HZ * TICK_TEST_US		\
			 * TICK_TEST_WINDOWS / 1000000u)
#define TICK_ALLOWED	(1 + TICK_WANT / 50)

static void timer_selftest(void)
{
	uint32_t rate = lapic_timer_calibrate();
	uint32_t me = (uint32_t) cpu_number();
	uint64_t got, off, want = TICK_WANT, period, expected;
	int had_interrupts;

	kputs("UrMach x86-64: the local APIC timer counts at ");
	for (unsigned i = 0; i < RULER_RUNS; i++) {
		kputs(i == 0 ? "" : (i + 1 == RULER_RUNS ? " and " : ", "));
		kputdec((unsigned)(lapic_timer_hz_run(i) / 1000));
	}
	kputs(" kHz after the divisor (ends within ");
	for (unsigned i = 0; i < RULER_RUNS; i++) {
		kputs(i == 0 ? "" : (i + 1 == RULER_RUNS ? " and " : ", "));
		kputdec(lapic_timer_window_ppm(i));
	}
	kputs(" ppm)");

	if (rate == 0) {
		kputs(" — WRONG, it never counted, or no median agreed with "
		      "another run\r\n");
		return;
	}
	kputs(", measured against the ");
	kputs(rulers_get(rulers_elected())->name);
	kputs(": the median, ");
	kputdec(lapic_timer_measured_hz() / 1000);
	kputs(" kHz");
	{
		const struct exact_choice *src = lapic_timer_source();

		/*
		 * #594: every source that states a rate, after the divisor.
		 * KVM's clock never does -- it implies a TSC, not a bus -- so
		 * the ones that state none are not listed.
		 */
		for (unsigned id = 0; id < FREQ_EXACT; id++)
			if (src->verdict[id] != EXACT_ABSENT) {
				kputs("; after the divisor ");
				exact_sources_print(src, 0);
				break;
			}
	}
	if (lapic_timer_set_aside() >= 0) {
		kputs(", run ");
		kputdec((unsigned)lapic_timer_set_aside());
		kputs(" set aside as the one that disagreed");
	}

	/*
	 * And how many tries that took (#464).
	 *
	 * Printed only when it took more than one, so the ordinary boot reads
	 * exactly as it always did -- but printed, because a retry nobody can
	 * see is one nobody can tell from an absent one.  Every line of this
	 * kind here is a boot that used to end in "no usable timer backend" on
	 * a machine whose timer was fine.
	 */
	if (lapic_timer_calibrate_attempts() > 1) {
		kputs(" (agreed on attempt ");
		kputdec(lapic_timer_calibrate_attempts());
		kputs(" — an earlier window was interfered with, #464)");
	}
	kputs("\r\n");

	trap_set_handler(LAPIC_TIMER_VECTOR, timer_tick);
	tick_reset();

	had_interrupts = interrupts_enabled();
	interrupts_enable();

	if (!lapic_timer_start(TICK_TEST_HZ, LAPIC_TIMER_VECTOR)) {
		kputs("UrMach x86-64: the timer refused the requested tick — WRONG\r\n");
		return;
	}

	tick_window();

	lapic_timer_stop();
	if (!had_interrupts)
		interrupts_disable();

	if (pit_not_asked("the tick's count over 200 ms, and the median gap"
			  " between its ticks"))
		return;

	got = ticks[me];
	off = got > want ? got - want : want - got;
	period = median_gap();
	expected = tick_expected_period();

	/*
	 * One tick, plus two percent.
	 *
	 * The one is not slack, it is arithmetic: a window of duration T
	 * contains either floor(T/P) or ceil(T/P) periods depending on the
	 * phase it is opened at, and nothing here controls that phase. The
	 * count is systematically one short in practice, because the window
	 * opens just after the timer is armed and closes just before the tick
	 * that would land on its edge.
	 *
	 * The two percent is for the oscillators: the interval and the tick
	 * are measured by different clocks and neither is disciplined to the
	 * other.
	 *
	 * ⚠️ This is *tighter* than the tenth it replaces, not looser. At fifty
	 * ticks a tenth would have accepted a rate wrong by five percent; this
	 * accepts four percent at most, and less as the count grows. The first
	 * version of this line failed at 49 of 50 and the temptation was to
	 * widen the tolerance until it passed — which would have been fitting
	 * the test to the answer.
	 *
	 * A wrong rate and a machine that cannot service the rate look
	 * different, and the difference is worth knowing: a wrong divisor or
	 * countdown is out by a factor and in either direction, while a machine
	 * falling behind is only ever short and gets shorter as more is asked
	 * of it. Measured here: every rate to 1000 Hz was exact to within the
	 * phase, and 2000 Hz returned 91 of 100 — that is the emulator, not
	 * the timer.
	 */
	/*
	 * Two claims, kept apart because they can fail for different reasons
	 * and only one of them can be decided tightly here.
	 *
	 * The count says the timer kept firing. Its bound is loose on purpose:
	 * a host that deschedules the emulator deletes ticks, and no bound
	 * worth having absorbs that. What it can still catch is a timer that
	 * stopped, or one out by a factor.
	 *
	 * 🔑 Losing ticks is not an emulator defect to be worked around — it
	 * happens on real hardware too, and every system that keeps time has
	 * had to answer for it. An interval with interrupts disabled, a burst
	 * of higher-priority work, or a system-management interrupt the kernel
	 * cannot even observe will each swallow one. The emulator only makes
	 * it frequent enough to see in a twenty-second boot.
	 *
	 * Which is why counting them must never become timekeeping. The tick
	 * is a scheduling event; the time comes from a counter that is read,
	 * not from events that are counted, because a counter that is read
	 * cannot be missed. That is the whole argument of #318, and this is
	 * the measurement behind it.
	 */
	kputs("UrMach x86-64: asked for ");
	kputdec((unsigned)want);
	kputs(" ticks in 200 ms and took ");
	kputdec((unsigned)got);
	kputs(got >= want - want / 10 && got <= want + TICK_ALLOWED
	      ? " — it kept firing\r\n"
	      : " — WRONG, the tick stopped or ran away\r\n");

	/*
	 * The period says how fast, taken as the middle of every gap measured.
	 * Tightly decided, because the middle of the distribution is where the
	 * host's interference is not — and it compares two independent clocks,
	 * the counter against the APIC timer, which the count does not.
	 */
	kputs("UrMach x86-64: the median gap between ticks is ");
	kputdec((unsigned)period);
	kputs(" counter units, one period is ");
	kputdec((unsigned)expected);

	/*
	 * #586: an uncalibrated TSC is a question that cannot be posed, not a
	 * wrong answer.  tsc_calibrate() declines when no attempt finds a
	 * median another run agrees with (#508; before it, two disagreeing runs
	 * gave up the boot about once in 260), and then there is nothing to hold
	 * the gap against.  Every other consumer of tsc_hz()
	 * says NOT ASKED for the same reason (#563); this said WRONG and failed
	 * boots that had done everything right.  The count above still decided
	 * whether the tick kept firing: it needs no TSC.
	 */
	if (expected == 0) {
		kputs(" — NOT ASKED, the TSC did not calibrate, so the gap has no "
		      "ruler (#586)\r\n");
		return;
	}
	if (period == 0) {
		kputs(" — WRONG, fewer than two ticks, so there was no gap to "
		      "measure\r\n");
		return;
	}

	/*
	 * 🔑 The bound is *derived*, not chosen: one part in thirty-two, which
	 * is the sum of the two calibrations' own tolerances.
	 *
	 * Each clock is accepted when the median of its runs agrees with
	 * another run within one part in sixty-four (#508). So each of the two
	 * numbers going into this ratio is permitted to be that far out, and the
	 * ratio of two such numbers is permitted to be twice that. A tighter bound here would be
	 * asserting an accuracy the inputs do not promise — it would fail on
	 * calibrations that were accepted as good, which is a test contradicting
	 * its own premises rather than catching a defect.
	 *
	 * Measured, and this is why a tighter number was tried and rejected:
	 * sixteen boots put the median within ±0.35% of the period except one
	 * at +0.93%, and that boot's two timer calibrations were 62739 and
	 * 62546 kHz — 0.31% apart and duly accepted. The outlier is calibration
	 * noise arriving where the design says it may.
	 *
	 * Which also says where to look if this ever needs to be tighter: not
	 * here, but at the two calibrations feeding it.  #508 looked: 62739 kHz
	 * was 0.38% above the timer's true 62500, the cost of programming the
	 * 8254 inside the interval it timed.  Measured edge to edge the timer
	 * reads within 64 ppm of it, and the measured period is within 0.05%
	 * under KVM over ten boots.
	 */
	off = period > expected ? period - expected : expected - period;
	kputs(off <= expected / 32
	      ? " — the tick runs at the rate it was told\r\n"
	      : " — WRONG, the tick is not at the rate it was told\r\n");
}

/*
 * The kernel can hear as well as speak (#428).
 *
 * Every line the kernel has ever produced went out of COM1 and nothing came
 * back. That is enough to narrate a boot and not enough for a debugger,
 * which is a conversation.
 *
 * The receive path cannot be tested by anybody typing, because a kernel
 * whose console is deaf looks exactly like a kernel nobody has typed at. So
 * the port is asked to talk to itself: the 16550 will connect its
 * transmitter to its own receiver, and a byte that makes that trip has
 * proved the half of the port that has never been used.
 *
 * A recognisable byte rather than a zero, and checked for equality rather
 * than for arrival: a receiver returning a stuck value would satisfy
 * "something came back" without having received anything.
 */
#define CONS_PROBE_BYTE	0xA5

static void cons_selftest(void)
{
	uint8_t wrote, read;
	int got;

	/*
	 * 🔑 FIRST WHETHER THERE IS A PORT AT ALL (#670).
	 *
	 * With no UART at COM1 every inb returns 0xFF: LSR reads all ones, so
	 * THR_EMPTY appears set and the write does not hang, DATA_READY appears
	 * set too, and the byte read back is 0xFF rather than the 0xA5 sent --
	 * WRONG, for a machine that simply has no serial port.  The scratch
	 * register tells the two apart (cons_uart_present()).  A machine without
	 * one could not be asked the question, which is NOT ASKED (#563), said
	 * with what the register gave back.
	 *
	 * This kept WRONG until #670, because nobody could have read the other
	 * answer: the log left through the very port whose absence it would
	 * report.  #666 ended that.  With -f the screen draws what was printed
	 * before it existed, and pavillion, omen and OMEGA, none of which has a
	 * UART at COM1, drew this line saying WRONG.
	 */
	if (!cons_uart_present(&wrote, &read)) {
		kputs("UrMach x86-64: did not send 0xa5 to the serial port's own "
		      "receiver — NOT ASKED, no UART answers at COM1: its scratch "
		      "register gave back ");
		kputhex64(read);
		kputs(" for ");
		kputhex64(wrote);
		kputs(" (#670)\r\n");
		return;
	}

	got = cons_loopback_probe(CONS_PROBE_BYTE);

	kputs("UrMach x86-64: sent 0xa5 to the serial port's own receiver and got ");
	if (got < 0)
		kputs("nothing");
	else
		kputhex64((uint64_t)got);

	/*
	 * And with a UART there, WRONG means what it says: a chip that keeps
	 * what is written in its scratch register and does not hear its own
	 * transmitter.
	 */
	kputs(got == CONS_PROBE_BYTE
	      ? " — the console can hear\r\n"
	      : " — WRONG, the receive path does not work\r\n");
}

/*
 * The kernel can name its own functions (#428).
 *
 * The symbols arrive with the kernel: GRUB passes the ELF section headers
 * back in the boot information, and `.symtab` and `.strtab` are among them.
 * No file to build, no module to load — only somebody reading them.
 *
 * The check asks the lookup about *this function*, so the answer names the
 * test: a table read from the wrong place, or a string table belonging to a
 * different section, gives a name that is a real string from somewhere else,
 * which reads as a symbol and is not. Comparing against a name known at
 * compile time is what tells those apart.
 */
static int name_is(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == 0 && *b == 0;
}

/*
 * Two frames deep, so the claim is about a *chain* and not about one lookup.
 *
 * A return address is the instruction after a call, which is inside the
 * caller — so naming it is what a backtrace does at every frame, and checking
 * two of them checks the walk rather than the table.
 *
 * ⚠️ Two things here are load-bearing and both were found by getting them
 * wrong. `noinline`, or these collapse into one function and the test passes
 * by having nothing to walk. And each level does work *after* its call, which
 * is what stops the compiler turning `call` plus `ret` into a `jmp`: a tail
 * call reuses the caller's frame, so the frame simply is not there, and no
 * walk based on frame pointers can show a frame that does not exist. The
 * first version of this asked for two levels from one place and got
 * "ksym_selftest then x86_64_boot" — the middle frame had been optimised
 * away, and the test was wrong rather than the kernel.
 *
 * That is worth knowing beyond this test: a backtrace on an optimised build
 * is complete, but a function that ends in a tail call is not a frame.
 */
static const char *bt_caller;
static const char *bt_caller_of_caller;
static volatile int bt_sink;

__attribute__((noinline)) static void bt_leaf(void)
{
	bt_caller = ksym_lookup((uint64_t)(uintptr_t)__builtin_return_address(0),
				0);
	bt_sink++;
}

__attribute__((noinline)) static void bt_middle(void)
{
	bt_leaf();
	bt_caller_of_caller =
		ksym_lookup((uint64_t)(uintptr_t)__builtin_return_address(0), 0);
	bt_sink++;
}

static void ksym_selftest(void)
{
	uint64_t off = ~0ULL;
	const char *self = ksym_lookup((uint64_t)(uintptr_t)&ksym_selftest, &off);

	kputs("UrMach x86-64: ");
	kputdec(ksym_count());
	kputs(" symbols, and this function calls itself ");
	kputs(self ? self : "(nothing)");
	kputs(self && name_is(self, "ksym_selftest") && off == 0
	      ? " — the kernel can name its own code\r\n"
	      : " — WRONG, the symbol table is not the one it should be\r\n");

	/*
	 * And an address no function covers must come back with nothing.
	 * Without this the lookup could be returning the nearest symbol at any
	 * distance, which would put a confident name on every wild address a
	 * broken backtrace produced.
	 */
	kputs("UrMach x86-64: an address in no function resolves to ");
	{
		const char *none = ksym_lookup(0x1000, 0);

		kputs(none ? none : "nothing");
		kputs(none ? " — WRONG, a name was invented for it\r\n"
			   : " — nothing, which is the honest answer\r\n");
	}

	/* And the same lookup applied the way a backtrace applies it. */
	bt_middle();

	kputs("UrMach x86-64: two frames up from a leaf are ");
	kputs(bt_caller ? bt_caller : "(nothing)");
	kputs(" then ");
	kputs(bt_caller_of_caller ? bt_caller_of_caller : "(nothing)");
	kputs(bt_caller && bt_caller_of_caller
	      && name_is(bt_caller, "bt_middle")
	      && name_is(bt_caller_of_caller, "ksym_selftest")
	      ? " — a walk names every frame, not just the first\r\n"
	      : " — WRONG, the chain does not resolve\r\n");

	/*
	 * ── The frame the two above could not reach (#409) ────────────────
	 *
	 * Everything so far returns to the middle of its caller, which is where
	 * a lookup cannot go wrong.  The case that does is a function whose
	 * LAST instruction is a call: the return address is then the first byte
	 * past the function, and naming it directly names the next one — or,
	 * with padding in between, nothing, and the fallback was a label a
	 * quarter of a megabyte below.
	 *
	 * That shape is the scheduler's normal one, so the wrong name was in
	 * the backtrace of every idle processor on every boot from the first
	 * one.  It was printed 130 times a run and never read, because
	 * `<thread_frame_return+0x3c516>' does not look like an error.
	 *
	 * Checked over every function in the image rather than the one that
	 * showed it, since which functions end in a call is a property of the
	 * build and changes under us.
	 */
	{
		unsigned checked = 0, bad;
		uint64_t worst = 0;

		bad = ksym_tailcall_check(&checked, &worst);

		kputs("UrMach x86-64: ");
		kputdec(checked);
		kputs(" functions, return address past the end names its own in ");
		kputdec(checked - bad);
		kputs(", worst stray offset ");
		kputhex64(worst);
		kputs(bad == 0 && worst < 0x10000
		      ? " — a tail call is attributed to the caller\r\n"
		      : " — WRONG, a frame is named after the wrong function\r\n");
	}
}

/*
 * What the firmware says about device interrupts (#409).
 *
 * Reported before anything is programmed, because the two facts here are the
 * ones that cannot be guessed and whose absence is silence rather than a
 * fault: which controller owns which pins, and which legacy lines are not
 * where their number says.
 *
 * The second is the trap worth naming. The ISA interrupts were numbered when
 * there was one controller and the number *was* the pin; in the global space
 * the firmware wires them wherever it likes, and IRQ 0 is almost always on
 * pin 2. A kernel that programmed pin 0 for the timer would be programming a
 * pin nobody drives — and the symptom is a timer that never fires, with
 * nothing on the wire to say why.
 */
static void ioapic_madt_selftest(void)
{
	unsigned n = acpi_ioapic_count();
	unsigned overrides = acpi_override_count();
	int ok = n >= 1;

	kputs("UrMach x86-64: ");
	kputdec(n);
	kputs(" I/O APIC");
	kputs(n == 1 ? " at " : "s, first at ");

	if (n == 0) {
		/*
		 * 🔑 WHICH OF THE TWO SILENCES (#563).
		 *
		 * ioapic_init() has exactly ONE way to fail: acpi_ioapic(0) yielded
		 * nothing, which is the MADT saying this machine has no I/O APIC.
		 * It does not fail for a mapping that went wrong or a version
		 * register that read back oddly -- there is one `return 0' in it.
		 *
		 * So the only question left is whether the table was READ at all,
		 * and the same walk answers it: the processor census comes from
		 * there too (#438, #432).  A parse that found processors and no I/O
		 * APIC describes a board; one that found neither did not happen,
		 * and keeps the word for a defect.  Two halves of one table, and
		 * they have to agree.
		 */
		if (acpi_cpu_count() > 0)
			kputs("— NOT ASKED, the firmware describes no interrupt"
			      " controller on this board\r\n");
		else
			kputs("— WRONG, the firmware describes neither an"
			      " interrupt controller nor a processor, so the"
			      " MADT was never read\r\n");
		return;
	}

	kputhex64(acpi_ioapic(0)->address);
	kputs(", pins from ");
	kputdec(acpi_ioapic(0)->gsi_base);

	/*
	 * The first controller must start the global space at zero: the legacy
	 * lines live at the bottom of it, and a machine whose lowest pin is not
	 * zero has nowhere to put them.
	 */
	ok = ok && acpi_ioapic(0)->address != 0 && acpi_ioapic(0)->gsi_base == 0;

	for (unsigned i = 0; i < n; i++)
		ok = ok && acpi_ioapic(i)->address != 0;

	kputs(ok ? " — the interrupt space starts where the legacy lines are\r\n"
		 : " — WRONG, no controller owns the bottom of the space\r\n");

	/*
	 * And the corrections. Printed one by one rather than counted: which
	 * line moved where is the whole content, and a count would say only
	 * that the firmware had opinions.
	 */
	kputs("UrMach x86-64: ");
	kputdec(overrides);
	kputs(" correction");
	kputs(overrides == 1 ? "" : "s");
	kputs(" from the firmware:");

	for (unsigned i = 0; i < overrides; i++) {
		const struct acpi_irq_override *o = acpi_override(i);
		uint16_t trigger = o->flags & ACPI_TRIGGER_MASK;
		uint16_t polarity = o->flags & ACPI_POLARITY_MASK;

		kputs(" irq ");
		kputdec(o->source);

		/*
		 * Only say "moved" when it moved. Most of these do not change
		 * the pin at all — they change the electrical arrangement,
		 * which is the other half of what an override carries and the
		 * half that cannot be guessed. Calling all of them relocations
		 * would misdescribe four out of five here.
		 */
		if (o->gsi != o->source) {
			kputs("->pin ");
			kputdec((unsigned)o->gsi);
		}

		kputs(trigger == ACPI_TRIGGER_LEVEL ? "(level"
		      : trigger == ACPI_TRIGGER_EDGE ? "(edge" : "(bus");
		kputs(polarity == ACPI_POLARITY_LOW ? ",low)"
		      : polarity == ACPI_POLARITY_HIGH ? ",high)" : ",bus)");
	}

	/*
	 * Two properties, and both are about the lookup rather than the table:
	 * a line the firmware moved must resolve to where it was moved, and a
	 * line it did not mention must resolve to itself. The second is the one
	 * that would be missed — an absent override is not missing information,
	 * it is the statement that the number is right.
	 */
	int lookup_ok = 1;

	for (unsigned i = 0; i < overrides; i++) {
		const struct acpi_irq_override *o = acpi_override(i);

		if (acpi_irq_to_gsi(o->source) != o->gsi)
			lookup_ok = 0;
		if (o->source >= 16)
			lookup_ok = 0;		/* not a legacy line at all */
	}

	for (unsigned irq = 0; irq < 16; irq++) {
		int moved = 0;

		for (unsigned i = 0; i < overrides; i++)
			if (acpi_override(i)->source == irq)
				moved = 1;

		if (!moved && acpi_irq_to_gsi((uint8_t)irq) != irq)
			lookup_ok = 0;
	}

	kputs(lookup_ok
	      ? " — and every other one resolves to itself\r\n"
	      : " — WRONG, the lookup disagrees with the table\r\n");

	/* The timer line by name, because it is the one that will be used. */
	kputs("UrMach x86-64: the timer line, irq 0, is on pin ");
	kputdec((unsigned)acpi_irq_to_gsi(0));
	kputs("\r\n");
}

/*
 * A device interrupt, routed and actually delivered (#409).
 *
 * The 8254's channel 0 is the signal generator — the only legacy device
 * guaranteed to exist, so the only one that can be made to raise an
 * interrupt on demand. It is not becoming the clock; the tick is the local
 * APIC timer's, and this is stopped again at the end.
 *
 * ── The control is already in the machine ─────────────────────────────
 *
 * The 8259 was remapped and masked before any of this ran, so it cannot
 * deliver. That means an interrupt arriving on a vector this test programmed
 * has exactly one path it could have taken. But the stronger control is run
 * explicitly anyway: the device is started with the pin still masked, and
 * nothing may arrive. Without that, "the count went up after we unmasked"
 * would also be true of a kernel where the count had been going up all
 * along.
 *
 * ⚠️ And it exercises the #381 trap in the direction that is safe. The pin
 * is edge triggered here, and the fronts that arrive while it is masked are
 * *gone* rather than deferred — the I/O APIC does not hold them the way the
 * 8259's request register did. That is precisely why the second phase has to
 * count new interrupts rather than a backlog.
 */
#define IRQ0_TEST_HZ	1000u

static volatile uint64_t device_irqs;

static void device_irq(struct trap_frame *frame)
{
	(void)frame;

	device_irqs++;
	lapic_eoi();
}

/*
 * Configuration space: which mechanism, and does it answer? (#457)
 *
 * 🔑 The init chooses between ECAM and the port pair, and this is the init
 * proving what it chose actually works rather than reporting that it chose.
 * The host bridge is at 00:00.0 on every PC there has ever been, so its
 * vendor is a value that can be checked without knowing the machine -- and
 * the wrong answer is not silence but 0xFFFFFFFF, which is what the bus
 * returns for a function that is not there and what a mechanism pointed at
 * the wrong place produces.
 *
 * ⚠️ Both boards are covered, and they take different paths: an i440FX has no
 * MCFG and goes through the ports, a Q35 has one and goes through memory.
 * Neither is the fallback; see cpu/pci_cfg.h.
 */
static void pci_cfg_selftest(void)
{
	uint32_t id;

	pci_cfg_init();

	id = pci_cfg_read(0, 0, 0, 0, 0x00);

	kputs("UrMach x86-64: configuration space through ");
	kputs(pci_cfg_is_ecam() ? "ECAM" : "0xCF8/0xCFC");
	kputs(", host bridge at 00:00.0 reads ");
	kputhex64(id);
	/*
	 * 🔑 KEEPS WRONG (#563): here the absence IS the subject.  What this
	 * asks is whether the configuration mechanism -- ECAM or the two ports
	 * -- reaches the bus at all, so "nothing answered" is the failure it
	 * was written to catch, not a board declining to have PCI.  There is
	 * nothing to cross-check it against either: on a CF8/CFC machine no
	 * table describes the host bridge, and this read is the only witness.
	 */
	kputs(id != 0xFFFFFFFFu && id != 0
	      ? " — a vendor answered, so the mechanism reaches the bus\r\n"
	      : " — WRONG, nothing answered where the host bridge has to be\r\n");

	/*
	 * #598's C21: the command register written with its status half zero.
	 * Asked of the arithmetic, because no device QEMU emulates sets a
	 * status error bit that a careless write could be seen to clear.  The
	 * statuses are every error bit set, and the capability list's.
	 */
	{
		unsigned ok = 0;

		ok += pci_cfg_command_dword(0xF9100002u, PCI_CMD_BUS_MASTER, 0)
		      == 0x00000006u;
		ok += pci_cfg_command_dword(0xF9100406u, 0,
					    PCI_CMD_INTX_DISABLE)
		      == 0x00000006u;
		kputs("UrMach x86-64: the command register written with its"
		      " status half zero, ");
		kputdec(ok);
		kputs(ok == 2 ? " of 2 — a pending error stays pending\r\n"
			      : " of 2 — WRONG, a write would clear the"
				" device's pending errors\r\n");
	}

	/*
	 * #1181: the first register past what this machine reaches, of every
	 * function bus 0 has room for: nothing answers for it.  The function's
	 * own register 0 did through the two ports, and through ECAM the
	 * function's beside it, which on a Q35 is asked at 00:1f.2.
	 */
	{
		uint16_t past = pci_cfg_bytes();
		unsigned answered = 0;

		for (unsigned fn = 0; fn < 256; fn++)
			if (pci_cfg_read(0, 0, (uint8_t)(fn >> 3),
					 (uint8_t)(fn & 7), past) != 0xFFFFFFFFu)
				answered++;
		kputs("UrMach x86-64: register ");
		kputhex64(past);
		kputs(", past what it reaches, answered for by ");
		kputdec(answered);
		kputs(answered == 0
		      ? " of bus 0's 256 functions — it is nobody's (#1181)\r\n"
		      : " of bus 0's 256 functions — WRONG, another register is"
			" read and written in its place (#1181)\r\n");
	}
}

/*
 * The capability list, and what the network card keeps in it (#457).
 *
 * 🔑 The two boards must answer DIFFERENTLY, and that is what makes this a
 * test rather than a print.  QEMU puts a different network card on each:
 *
 *   default (i440FX)  8086:100e, an 82540EM — MSI, and no MSI-X
 *   -machine q35      8086:10d3, an 82574L  — MSI-X, five vectors
 *
 * So a walk that always answered "found" and one that always answered
 * "absent" would each be wrong on exactly one board, and neither could hide.
 * ⚠️ Both halves of that are checked here for the same reason: a capability
 * that is genuinely absent has to be reported absent, or the first thing this
 * is used for is programming a table a device does not have.
 *
 * ⚠️ And the host bridge is asked as well, because it has no capability list
 * at all — PCI_STATUS says so — and a walk that read 0x34 without consulting
 * the status bit would follow whatever the vendor left there.
 */
#define	PCI_CAP_SEEN_MAX	16

/*
 * #610: the bridges, out of a configuration space written in pci_tree.c: most
 * boards booted here have a PCI Express port or no bridge at all, and what a
 * conventional bridge or a PCI Express to PCI one does to an id would be asked
 * of none.
 */
static void pci_tree_selftest(void)
{
	unsigned ran = 0, wrong = 0;
	int ok = pci_tree_check(&ran, &wrong);

	kputs("UrMach x86-64: pci tree: ");
	kputdec(ran);
	kputs(" questions of a literal configuration space, ");
	kputdec(wrong);
	kputs(" wrong");
	kputs(ok ? " — the buses behind each bridge, the id a function's"
		   " requests carry past it (#610), the windows it does not"
		   " send up (#1181), and the way to an address (#1109)\r\n"
		 : " — WRONG, a function whose requests carry another's id would"
		   " be given a domain its DMA does not go through (#610), a"
		   " buffer an address its bridge does not send up (#1181), or"
		   " the screen the wrong functions (#1109)\r\n");
}

/*
 * #1181: requests between devices turned up towards the root complex, on two
 * literal configuration spaces: no board QEMU has offers a port without it, or
 * a device of several functions with it.
 */
static void pci_acs_selftest(void)
{
	unsigned ran = 0, wrong = 0;
	int ok = pci_acs_check(&ran, &wrong);

	kputs("UrMach x86-64: pci access control: ");
	kputdec(ran);
	kputs(" questions of two literal configuration spaces, ");
	kputdec(wrong);
	kputs(" wrong");
	kputs(ok ? " — what is turned on, read back, and which devices nothing"
		   " keeps apart (#1181)\r\n"
		 : " — WRONG, devices that reach each other round the engine would"
		   " be said to be kept apart (#1181)\r\n");
}

static void pci_cap_selftest(void)
{
	unsigned	listed = 0;	/* capabilities the devices list  */
	unsigned	agreed = 0;	/*   ... the walk found, at the
					 *       offset they were listed at */
	unsigned	repeated = 0;	/* ids a device lists more than once */
	unsigned	wrongly_found = 0;
	unsigned	with_a_list = 0;
	unsigned	devices = 0;
	unsigned	msix_devices = 0;
	unsigned	msix_vectors = 0;

	/*
	 * ⚠️ THE WHOLE BUS, and not a device chosen in advance.  The first
	 * version of this asked the network card, because that is the card
	 * with MSI-X -- and QEMU's 82540EM on the default board turns out to
	 * expose no capability list at all, so on that board the test had no
	 * positive control and reported a walk failure for a device that has
	 * nothing to walk.  Which device carries capabilities is a property of
	 * the machine; that the walk agrees with whatever does is not.
	 */
	for (unsigned dev = 0; dev < 32; dev++) {
		for (unsigned fn = 0; fn < 8; fn++) {
			uint8_t		seen_id[PCI_CAP_SEEN_MAX];
			uint16_t	seen_at[PCI_CAP_SEEN_MAX];
			unsigned	n_seen = 0;
			unsigned	absent_id;
			uint16_t	offset, msix;
			uint32_t	vendor;
			uint16_t	status;

			vendor = pci_cfg_read(0, 0, (uint8_t)dev, (uint8_t)fn,
					      PCI_VENDOR_ID);
			if (vendor == 0xFFFFFFFFu)
				continue;

			devices++;

			/*
			 * ⚠️ The test consults the status bit for the same
			 * reason the subject does, and separately: without it
			 * this walk would follow whatever 0x34 holds on a
			 * device that has no list, and then report the subject
			 * wrong for correctly finding nothing.
			 */
			status = pci_cfg_read16(0, 0, (uint8_t)dev,
						(uint8_t)fn, PCI_STATUS);
			if (status == 0xFFFFu || !(status & PCI_STATUS_CAP_LIST))
				offset = 0;
			else
				offset = pci_cfg_read8(0, 0, (uint8_t)dev,
						       (uint8_t)fn,
						       PCI_CAP_POINTER) & 0xFCu;

			/*
			 * ⚠️ The test's OWN walk, deliberately.  Asking
			 * pci_cfg_find_cap() what a list contains and then
			 * checking it against itself would pass on any walk
			 * that is wrong the same way twice.  Here the test
			 * enumerates and the subject searches -- two shapes
			 * over the same bytes.
			 */
			while (offset >= 0x40u && n_seen < PCI_CAP_SEEN_MAX) {
				seen_at[n_seen] = offset;
				seen_id[n_seen] = pci_cfg_read8(0, 0,
						(uint8_t)dev, (uint8_t)fn,
						offset);
				n_seen++;
				offset = pci_cfg_read8(0, 0, (uint8_t)dev,
						(uint8_t)fn,
						(uint16_t)(offset + 1)) & 0xFCu;
			}

			if (n_seen > 0)
				with_a_list++;
			listed += n_seen;

			/*
			 * 🔴 The FIRST offset each id was listed at, because
			 * that is what pci_cfg_find_cap() answers and a device
			 * may list an id more than once -- which PCI permits
			 * and vendor-specific capabilities do routinely.
			 *
			 * ⚠️ This asked about every occurrence until QEMU's
			 * amd-iommu device turned up listing one twice, and
			 * then reported the walk wrong for correctly answering
			 * the first.  The walk was right; the expectation had
			 * never been written down, on either side.  It is now
			 * in <cpu/pci_cfg.h>, where the guarantee belongs.
			 */
			for (unsigned i = 0; i < n_seen; i++) {
				unsigned j;

				for (j = 0; j < i; j++)
					if (seen_id[j] == seen_id[i])
						break;

				if (j < i) {
					repeated++;
					continue;
				}

				if (pci_cfg_find_cap(0, 0, (uint8_t)dev,
						     (uint8_t)fn, seen_id[i])
				    == seen_at[i])
					agreed++;
			}

			/*
			 * And one this device does NOT list must not be found.
			 * Chosen from what the enumeration saw rather than
			 * picked in advance: an id the device happens to have
			 * would make the check pass for the wrong reason.
			 */
			for (absent_id = 1; absent_id < 0x40u; absent_id++) {
				unsigned i;

				for (i = 0; i < n_seen; i++)
					if (seen_id[i] == absent_id)
						break;
				if (i == n_seen)
					break;
			}
			if (pci_cfg_find_cap(0, 0, (uint8_t)dev, (uint8_t)fn,
					     (uint8_t)absent_id) != 0)
				wrongly_found++;

			msix = pci_cfg_find_cap(0, 0, (uint8_t)dev, (uint8_t)fn,
						PCI_CAP_ID_MSIX);
			if (msix != 0) {
				msix_devices++;
				msix_vectors += (pci_cfg_read16(0, 0,
						(uint8_t)dev, (uint8_t)fn,
						(uint16_t)(msix + PCI_MSIX_CONTROL))
						 & PCI_MSIX_CTL_TABLE_SIZE) + 1u;
			}

			if (fn == 0
			    && !(pci_cfg_read(0, 0, (uint8_t)dev, 0,
					      PCI_HEADER_TYPE) & 0x00800000u))
				break;	/* not multi-function */
		}
	}

	kputs("UrMach x86-64: bus 0 lists ");
	kputdec(listed);
	kputs(" capabilities across ");
	kputdec(with_a_list);
	kputs(" devices (");
	kputdec(repeated);
	kputs(" a repeated id); the walk found ");
	kputdec(agreed);
	kputs(" at the listed offset and invented ");
	kputdec(wrongly_found);
	/*
	 * ⚠️ The positive control used to be asked only of the board that had
	 * one.  Not one device on QEMU's bare i440FX exposes a capability list
	 * -- measured, not assumed -- so demanding `listed > 0' there reported
	 * a walk failure for a bus with nothing to walk, which is the first
	 * thing this test did.  The agreement was required on both boards and
	 * held vacuously on that one.
	 *
	 * 🔑 A vacuous half is a check that did not run, and it stopped being
	 * necessary the moment this target booted off a virtio disk (#520):
	 * that device lists capabilities on whichever board it is plugged
	 * into, so `listed > 0' is now a demand both boards can meet.  It is
	 * made of both, because a walk over an empty bus agrees with the
	 * devices about everything.
	 */
	if (agreed != listed - repeated || wrongly_found != 0)
		kputs(" — WRONG, the walk and the devices disagree about the"
		      " list\r\n");
	/*
	 * 🔑 NOT ASKED (#563), and the sentence already said why: the walk
	 * agreed about NOTHING.  Which devices sit on this bus is a property
	 * of the command line, not of the kernel -- the comment above says as
	 * much, that the demand is one "both boards can meet" because of what
	 * is plugged in.  A walk with nothing to walk has not disagreed.
	 */
	else if (listed == 0)
		kputs(" — NOT ASKED, not one device on this bus lists a"
		      " capability, so the walk agreed about nothing\r\n");
	else
		kputs(" — every id a device lists, where it lists it, and"
		      " nothing else\r\n");

	/*
	 * ── Both answers must be exercised, and the board does not decide
	 *    which ──────────────────────────────────────────────────────────
	 *
	 * 🔴 MSI-X IS A PROPERTY OF THE DEVICE, NOT OF THE CHIPSET.  This test
	 * said it the other way round: MSI-X is a 2009 feature and the default
	 * board models a chipset from 1996, so finding a table there was
	 * reported WRONG.  The negative half of the claim was collected on
	 * i440fx and the positive half on q35, and each board checked one.
	 *
	 * ⚠️ Which held only while nothing modern was plugged in.  The run that
	 * booted this target off a virtio disk (#520) put a device with an
	 * MSI-X table on the 1996 board, and a test whose subject was correct
	 * began to fail -- on i440fx alone, in the one configuration that
	 * attached the disk.
	 *
	 * 🔑 The vector count named the culprit before anything else did: two
	 * on one processor and five on four.  That is virtio-blk's config
	 * vector plus one per queue, and a chipset's own devices do not gain
	 * vectors when you add processors.  A number that moves with something
	 * the claim says it does not depend on is the claim being wrong.
	 *
	 * So the claim is now made about the devices, which is what the loop
	 * above was counting all along.  Both outcomes are required on BOTH
	 * boards -- strictly more than before -- and a walk stuck on either
	 * answer fails everywhere instead of passing on one board in two.
	 *
	 * ⚠️ The absent case is the half that is easy to lose, and the one that
	 * costs: the first thing this gets used for is programming a table,
	 * and programming one that is not there writes into whatever the BAR
	 * it names actually points at.
	 */
	kputs("UrMach x86-64: ");
	kputdec(msix_devices);
	kputs(" of ");
	kputdec(devices);
	kputs(" device(s) offer MSI-X, ");
	kputdec(msix_vectors);
	kputs(" vectors in total");
	/*
	 * 🔑 THE FIRST TWO ARE NOT ASKED, THE THIRD IS WRONG (#563).
	 *
	 * This test wants a bus carrying both kinds of device, and whether it
	 * gets one is decided by the `-device' lines, not by the kernel: "never
	 * asked to find one" and "went unexercised" are the two sentences
	 * saying so, and both carried the word for a wrong answer.  A table
	 * found with no vectors in it is a different thing entirely, and keeps
	 * it.
	 */
	if (msix_devices == 0)
		kputs(" — NOT ASKED, no device on this bus has a table, so the"
		      " walk was never asked to find one\r\n");
	else if (msix_devices >= devices)
		kputs(" — NOT ASKED, every device answered yes, so the absent"
		      " case went unexercised\r\n");
	else if (msix_vectors < msix_devices)
		kputs(" — WRONG, a table found with no vectors in it\r\n");
	else
		kputs(" — found on the devices that have one and absent on"
		      " the devices that do not, from the same walk\r\n");
}

/*
 * What this machine has to police DMA with (#432, stage 1).
 *
 * 🔴 THE ONE SENTENCE THIS EXISTS TO MAKE SAYABLE: a userspace driver on a
 * machine with no remapping hardware can reach all of physical memory, because
 * it is handed the physical address of its buffer and the device writes
 * wherever it is told.  Until this ran, the kernel could not tell you which
 * kind of machine it was on — so every isolation property claimed for the
 * driver model was enforced by the driver being well behaved, and nothing
 * anywhere could say so out loud.
 *
 * ⚠️ Nothing here changes how any device reaches memory.  It reads two kinds
 * of thing that are easy to confuse and are kept apart on purpose:
 *
 *	the TABLE     — what the firmware says the machine has
 *	the REGISTERS — what each engine says about itself
 *
 * A misparsed table produces plausible numbers by construction: they are real
 * bytes from a real table, read one field over.  Reading the engine's own
 * version register is the cheapest thing that cannot be fooled that way, and
 * it is why the register base is followed rather than merely printed.
 *
 * ⚠️ Absence is a real answer here, and on both boards it is the one we get:
 * QEMU builds a DMAR only when asked for `-device intel-iommu'.  Which means
 * this check does NOT discriminate on an ordinary run — it is confirmed by the
 * run that has one, and the line it prints says which kind of run this was so
 * that a green board is never mistaken for a walk that worked.
 *
 * ── Which of these lines discriminate, measured rather than assumed ──────
 *
 * Moving one engine's register base a megabyte off, with everything else left
 * alone, changed FOUR of them: the registers stopped answering, the two
 * cross-checks below both fired, and the verdict went to "only in part".
 *
 * 🔑 And one line did NOT move: "the walk consumed the table exactly" stayed
 * true with a base address that named nothing.  That is the limit of that
 * check and it is worth knowing rather than discovering — it compares where
 * the structures END, so it catches a misread LENGTH and cannot catch a
 * misread FIELD.  The register read is what catches the second, which is why
 * both are here and neither is enough.
 */

/*
 * A function's bus, device and function, BB:DD.F in hexadecimal, as the lines
 * of the kernel's own printf name one: these were decimal, and one boot called
 * a device 0:20.0 and 00:14.0 (#610).
 */
static void kputbdf(unsigned bus, unsigned dev, unsigned func)
{
	static const char digit[] = "0123456789abcdef";
	const char name[] = {
		digit[(bus >> 4) & 0xFu], digit[bus & 0xFu], ':',
		digit[(dev >> 4) & 0xFu], digit[dev & 0xFu], '.',
		digit[func & 0xFu], 0
	};

	kputs(name);
}

/* #1181: a function for the list below: there, no bridge, and not function 0
 * once more under another number, which a device of one function may answer to. */
static int pci_acs_listed(unsigned f)
{
	uint8_t bus = (uint8_t)(f >> 8), dev = (uint8_t)((f >> 3) & 0x1F);
	uint32_t head = pci_cfg_read(0, bus, dev, (uint8_t)(f & 7), PCI_HDR_DWORD);

	if (head == 0xFFFFFFFFu
	    || (PCI_HEADER_TYPE_OF(head) & PCI_HEADER_TYPE_MASK)
	       != PCI_HEADER_TYPE_NORMAL)
		return 0;
	return (f & 7u) == 0
	    || (PCI_HEADER_TYPE_OF(pci_cfg_read(0, bus, dev, 0, PCI_HDR_DWORD))
		& PCI_HEADER_MULTIFUNC) != 0;
}

/* #1181: the functions of `set' from `f' on, where it has two or more: its
 * bridges are left out, for nobody claims one. */
static void pci_acs_say_set(unsigned set, unsigned f)
{
	uint16_t first = 0;
	unsigned members = 0;

	for (; f < 0x10000u; f++) {
		if (pci_acs_set((uint16_t)f) != set) {
			f |= 7u;
			continue;
		}
		if (!pci_acs_listed(f))
			continue;
		if (++members == 1) {
			first = (uint16_t)f;
			continue;
		}
		if (members == 2) {
			kputs("UrMach x86-64:   these may reach each other's"
			      " registers, and no engine sees it: ");
			kputbdf(first >> 8, (first >> 3) & 0x1Fu, first & 7u);
		}
		kputs(" ");
		kputbdf(f >> 8, (f >> 3) & 0x1Fu, f & 7u);
	}
	if (members > 1)
		kputs(" (#1181)\r\n");
}

/*
 * #1181: and on this machine, now that an engine translates.  What could not be
 * kept apart is named, and so is each port behind which a device may send under
 * an id that is not its own.
 */
static void pci_acs_turned_on(void)
{
	struct pci_acs_count n;
	const struct pci_above *above = pci_tree();

	pci_acs_enable(iommu_vendor() == IOMMU_INTEL, &n);
	kputs("UrMach x86-64:   requests between devices: access control turned on"
	      " in ");
	kputdec(n.have - n.refused);
	kputs(" of ");
	kputdec(n.have);
	kputs(" function(s) that have it, as read back; ");
	kputdec(n.ports);
	kputs(" port(s), ");
	kputdec(n.unvalidated);
	kputs(" of which pass on any id (#1181)\r\n");

	/* A bus's set has its first bus's number, and a device's its own. */
	for (unsigned f = 0; f < 0x10000u; f += 8) {
		unsigned set = pci_acs_set((uint16_t)f);

		if (set == PCI_ACS_ONE_DEVICE + (f >> 3) || set << 8 == f)
			if (set != 0)
				pci_acs_say_set(set, f);
	}
	for (unsigned bus = 1; bus < PCI_TREE_BUSES; bus++) {
		uint16_t port = above[bus].bridge;

		if (above[bus].kind != PCI_ABOVE_PORT
		    || !pci_acs_passes_any_id(port))
			continue;
		kputs("UrMach x86-64:   a device behind ");
		kputbdf(port >> 8, (port >> 3) & 0x1Fu, port & 7u);
		kputs(" may send under another's id: the port does not check"
		      " (#1181)\r\n");
	}
}

/*
 * #1181: and no buffer is given an address that is behind a root port, which
 * would not send it up to the engine.  Below 4 GiB none is, and what firmware
 * put above is said.
 */
static void pci_windows_avoided(void)
{
	const struct pci_above *above = pci_tree();

	for (unsigned bus = 1; bus < PCI_TREE_BUSES; bus++) {
		uint16_t port = above[bus].bridge;

		if (above[bus].kind == PCI_ABOVE_NONE
		    || above[port >> 8].kind != PCI_ABOVE_NONE)
			continue;	/* its root port's cover it */
		for (int prefetched = 0; prefetched < 2; prefetched++) {
			uint64_t first, last;

			if (!pci_window(port, prefetched, &first, &last)
			    || last < IOMMU_IOVA_BASE)
				continue;
			iommu_avoid_window(first, last);
			kputs("UrMach x86-64:   no buffer is given an address from ");
			kputhex64(first);
			kputs(" to ");
			kputhex64(last);
			kputs(", which ");
			kputbdf(port >> 8, (port >> 3) & 0x1Fu, port & 7u);
			kputs(" would not send up (#1181)\r\n");
		}
	}
}

/*
 * A scope's device after a space, or, of a range, as AMD's tables give one, its
 * first and its last (#610): it read as its first device alone.
 */
static void scope_say(const struct iommu_scope *sc)
{
	kputs(" ");
	kputbdf(sc->bus, sc->dev, sc->func);
	if (sc->last_bus == sc->bus && sc->last_dev == sc->dev
	    && sc->last_func == sc->func)
		return;
	kputs("-");
	kputbdf(sc->last_bus, sc->last_dev, sc->last_func);
}

/*
 * #598: waits sent through each intel queue once it is on, one submission each
 * -- more than the 256 slots of its ring, so the tail goes round it on the real
 * engine at least once.
 */
#define	QUEUE_TRIP	300u

/*
 * #619: two lines in every boot, on every board, whatever the command line:
 * whether a claimed device is confined to what its driver is granted, and
 * whether its messages are; and where not, why.
 *
 * 🔴 A BOOT WHOSE ENGINES WERE LEFT OFF SAID NOTHING OF IT, and one with a word
 * to turn them off and no engine was not told that the word had done nothing.
 * Asked last, once everything that could change the answer has run, and of the
 * same function that answers the DMA path (iommu_open_why()).
 */
static void iommu_state_said(unsigned remapping, int asked, const char *why)
{
	const char *open = iommu_open_why();

	if (iommu_word_unknown())
		kputs("UrMach x86-64: iommu= was given a word that is none of on,"
		      " dma, interrupts and off, WRONG — it takes nothing back"
		      " (#619)\r\n");

	kputs("UrMach x86-64: interrupt remapping ");
	if (remapping != 0) {
		kputs(iommu_vendor() == IOMMU_AMD
		      ? "IS ON — every pin and message-signalled"
			" slot through an entry this kernel wrote,"
			" and a message with no entry refused\r\n"
		      : "IS ON — every pin and message-signalled"
			" slot through an entry this kernel wrote\r\n");
	} else {
		kputs(asked ? "COULD NOT BE TURNED ON — WRONG, " : "is off — ");
		kputs(why);
		kputs("\r\n");
	}

	kputs("UrMach x86-64: dma isolation ");
	if (open != 0) {
		kputs("is off — ");
		kputs(open);
		kputs(": a driver can reach ALL of physical memory through its"
		      " device (#619)\r\n");
	} else if (iommu_dma_wanted()) {
		kputs("IS ON — a claimed device reaches what its driver is"
		      " granted, and nothing else (#619)\r\n");
	} else {
		/*
		 * #684: AMD's engine, on to remap interrupts, made
		 * iommu_can_isolate() say yes, and every driver's first DMA
		 * allocation confined its device in a boot that had not asked.
		 */
		kputs("IS ON, WRONG — iommu= took it back (#684)\r\n");
	}
}

static void iommu_selftest(void)
{
	const char		*why = "iommu= asked for it";	/* #619 */
	int			asked = 0;
	unsigned		remaps = 0;
	unsigned		units;
	unsigned		answered = 0;
	unsigned		remapping = 0;

	/*
	 * ⚠️ Asked twice on purpose.  iommu_discover() answers what it found,
	 * and iommu_vendor() answers what it RECORDED, and everything after
	 * this stage will only ever see the second -- so the reading below is
	 * taken through the accessor a later caller would use rather than
	 * through the return value only this one can see.
	 */
	iommu_discover();
	units = iommu_unit_count();

	/*
	 * ⚠️ FIRST, AND ON EVERY BOARD — including the ones with no remapping
	 * hardware, which is most of them.  Everything below this line depends
	 * on the decode being right, and everything below this line is silent
	 * on a machine with nothing to decode.  This is not.
	 */
	{
		unsigned ran = 0, wrong = 0;
		const char *which = 0;
		int ok = iommu_decode_check(&ran, &wrong, &which);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" iommu words decoded and encoded, ");
		kputdec(wrong);
		kputs(" wrong");
		if (ok) {
			kputs(" — one read off real amd silicon, and the two"
			      " vendors' empty entries still mean opposite"
			      " things\r\n");
		} else {
			/* #611: and which part, the first wrong */
			kputs(" — WRONG, the kernel disagrees with the"
			      " specifications: ");
			kputs(which ? which : "a word");
			kputs("\r\n");
		}
	}

	/*
	 * #681: and the IVRS's device entries, walked out of literal blocks on
	 * every board -- pavillion's four ACPI-named UARTs among them, which
	 * this walk once stepped 32 bytes at a time into a device no table
	 * named.  An AMD machine is not needed to read an AMD table wrong.
	 */
	{
		unsigned ran = 0, wrong = 0;
		const char *which = 0;
		int ok = iommu_ivrs_check(&ran, &wrong, &which);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" literal IVHD blocks walked, ");
		kputdec(wrong);
		kputs(" wrong");
		if (ok) {
			kputs(" — each entry stepped by its own length, an ACPI"
			      "-named device by its UID, no device named"
			      " that the entries do not name (#681), each"
			      " with the pass bits its entry gives (#684), and"
			      " with the id an alias entry says it sends as"
			      " (#610)\r\n");
		} else {
			kputs(" — WRONG, the walk misread ");
			kputs(which ? which : "a block");
			kputs(" (#681)\r\n");
		}
	}

	/*
	 * #683: and the DMAR's remapping structures, walked out of literal
	 * blocks on every board: QEMU's DMAR has one DRHD of Size 0 on segment
	 * 0, so a short structure, a reserved bit of Size and a second segment
	 * are asked of blocks written in iommu.c.
	 */
	{
		unsigned ran = 0, wrong = 0;
		const char *which = 0;
		int ok = iommu_dmar_check(&ran, &wrong, &which);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" literal DMAR blocks walked, ");
		kputdec(wrong);
		kputs(" wrong");
		if (ok) {
			kputs(" — a DRHD or RMRR short of its fixed part makes"
			      " the walk inexact, a DRHD's size is read from its"
			      " four bits, each engine keeps its PCI segment"
			      " (#683), and a scope's path is followed through"
			      " its bridges to the device (#610)\r\n");
		} else {
			kputs(" — WRONG, the walk misread ");
			kputs(which ? which : "a block");
			kputs(" (#683)\r\n");
		}
	}

	/*
	 * #610: and AMD's memory definition blocks, which no board here has:
	 * a region's flags, its segment and "for every device" were all
	 * dropped, so one no device may reach read as one its devices must.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_ivmd_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" literal IVMD blocks read, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a region with its segment, its devices or every"
			   " one, and what they may do there, never included"
			   " (#610)\r\n"
			 : " — WRONG, a region no device may reach would be"
			   " mapped for one, or one it must would not (#610)"
			   "\r\n");
	}

	/*
	 * #683: and an engine's register window, reckoned for literal engines:
	 * every engine booted so far -- omen's two, QEMU's -- keeps its IOTLB
	 * registers and its fault records inside its DRHD's Size, so the
	 * window's growth is asked of engines written in iommu.c.
	 */
	{
		unsigned ran = 0, wrong = 0;
		const char *which = 0;
		int ok = iommu_vtd_window_check(&ran, &wrong, &which);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" register windows reckoned for literal engines, ");
		kputdec(wrong);
		kputs(" wrong");
		if (ok) {
			kputs(" — an engine's registers are mapped to its DRHD's"
			      " size at the least, and past it to the end of its"
			      " IOTLB registers and of its last fault record,"
			      " where its IRO and FRO put them (#683)\r\n");
		} else {
			kputs(" — WRONG, the window is wrong for ");
			kputs(which ? which : "an engine");
			kputs(" (#683)\r\n");
		}
	}

	/*
	 * #683: and whether engines' largest address widths differ, judged for
	 * literal sets of engines: translation is declined where they do, the
	 * one root table carrying one pass-through width, and every machine
	 * booted so far has had engines of one width.
	 */
	{
		unsigned ran = 0, wrong = 0;
		const char *which = 0;
		int ok = iommu_vtd_widths_check(&ran, &wrong, &which);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" sets of literal engines judged for one pass-through"
		      " width, ");
		kputdec(wrong);
		kputs(" wrong");
		if (ok) {
			kputs(" — engines whose largest address widths differ"
			      " are told apart from engines of one largest width,"
			      " and an engine with no width is not compared"
			      " (#683)\r\n");
		} else {
			kputs(" — WRONG, the widths were misjudged for ");
			kputs(which ? which : "a set of engines");
			kputs(" (#683)\r\n");
		}
	}

	/*
	 * #681: and the test an AMD engine's registers pass before the engine
	 * is recorded -- that they answered, which is what decides, the
	 * capability's Enable bit being one QEMU's engine never sets.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_amd_answer_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" amd register answers judged, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — an engine is believed when its registers answer,"
			   " and not when they read all ones (#681)\r\n"
			 : " — WRONG, an engine would be believed or doubted"
			   " against what its registers say (#681)\r\n");
	}

	/*
	 * ⚠️ AND HERE TOO, ON EVERY BOARD.  A page table is arithmetic and
	 * memory: both vendors' formats are built and walked back on every
	 * machine, including the ones with no engine to read them.  Otherwise
	 * each format is only ever exercised where its silicon is, and the
	 * format that is wrong is the one this machine cannot run.
	 */
	{
		unsigned walked = 0, wrong = 0;
		int ok = iommu_domain_check(&walked, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(walked);
		kputs(" iommu page-table walks, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — both formats built and read back, their entries"
			   " where an engine looks for them (#610), each damaged"
			   " in every way its own format allows, and amd's"
			   " level skipping followed once and refused once\r\n"
			 : " — WRONG, a table this kernel built does not read"
			   " back the way it was written, or its entries are"
			   " not where an engine looks for them\r\n");
	}

	/* #598's C7, on every board for the same reason. */
	{
		unsigned expected = 0, made = 0;
		int ok = iommu_flush_check(&expected, &made);

		kputs("UrMach x86-64: a scratch domain's one page flushed ");
		kputdec(made);
		kputs(" of ");
		kputdec(expected);
		kputs(ok ? " lines an engine with ECAP.C clear would read — each"
			   " new table whole, and each entry written\r\n"
			 : " lines an engine with ECAP.C clear would read — WRONG,"
			   " it would walk a line still in the caches\r\n");
	}

	/*
	 * ⚠️ AND THIS ONE ESPECIALLY ON EVERY BOARD (#432 stage 3d).  A fault
	 * record is read exactly when something has already gone wrong, so on
	 * a machine whose drivers behave the reader is never exercised at all
	 * — and the first time it runs would be the first time anybody needed
	 * it.  The words below were written from the two figures, and several
	 * are records neither engine we can run would ever produce.
	 */
	{
		unsigned ran = 0, wrong = 0;
		const char *which = 0;
		int ok = iommu_fault_decode_check(&ran, &wrong, &which);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" iommu fault records decoded, ");
		kputdec(wrong);
		kputs(" wrong");
		if (ok) {
			kputs(" — intel's two type bits told apart, amd's"
			      " direction refused where the entry does not"
			      " carry one, and a refused interrupt read as one,"
			      " on amd only at an interrupt address\r\n");
		} else {
			/* #681: and which record, the first read wrong */
			kputs(" — WRONG, a refusal would be reported as"
			      " something it is not: ");
			kputs(which ? which : "a record");
			kputs("\r\n");
		}
	}

	/*
	 * #417: the low IOVA window, for a device that cannot reach the one
	 * from 4 GiB, ends below the RAM under 4 GiB as the loader's map says
	 * it -- above that lie the PCI windows, where a transfer may reach
	 * another device before any engine, and the interrupt range.  Then the
	 * placement itself, on scratch domains: like the decode, on every
	 * board, since it needs no engine to be asked.
	 */
	{
		uint64_t top = mb2_top_of_ram_below(mb2_info(),
						    IOMMU_IOVA_BASE);
		unsigned ran = 0, wrong = 0;
		int ok;

		iommu_set_low_window(top);
		kputs("UrMach x86-64: the low IOVA window is ");
		kputhex64(IOMMU_IOVA_LOW_BASE);
		kputs(" up to the top of the RAM below 4 GiB, ");
		kputhex64(top);
		kputs(top > IOMMU_IOVA_LOW_BASE
		      ? ", for a device whose DMA cannot reach 4 GiB (#417)\r\n"
		      : " -- none: a device that cannot reach 4 GiB is refused"
			" (#417)\r\n");

		ok = iommu_iova_check(&ran, &wrong);
		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" IOVA placement cases, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a reach short of 4 GiB is placed from 1 MiB,"
			   " where a freed address comes back only after the"
			   " window has gone round and never over a live one;"
			   " the table's depth bounds the window, an"
			   " identity frame is held to the reach (#417, #610),"
			   " and a bridge's windows are gone round (#1181)\r\n"
			 : " — WRONG, a device would be given an address it"
			   " cannot reach, or one in use (#417), or one its"
			   " bridge does not send up (#1181)\r\n");
	}

	/*
	 * #610: what a revoke takes back, on scratch domains in both formats:
	 * the scatter-gather grant whose first frame lies just below the
	 * interrupt range was refused whole, and its pages freed still mapped.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_grant_take_back_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" grants taken back from scratch domains, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — every page of each out of the device's reach and"
			   " the page beside it still within it, a"
			   " scatter-gather grant whose first frame lies just"
			   " below the interrupt range among them (#610)\r\n"
			 : " — WRONG, a revoke would leave a device reaching"
			   " pages that are freed next, or take a page it was"
			   " not given (#610)\r\n");
	}

	/*
	 * #610: a grant that fails once it has mapped, which no boot that goes
	 * well makes a device's own do.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_failed_grant_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" grants on scratch domains, their flush or their third"
		      " page refused, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — what each had mapped is out of the device's reach"
			   " and then flushed, and one that could not be taken"
			   " back stands until a revoke takes it (#610)\r\n"
			 : " — WRONG, a grant that failed would leave a device"
			   " reaching pages that are freed next (#610)\r\n");
	}

	/*
	 * #610: the domain ids -- pass-through's was the first device
	 * domain's, and a domain opened after a release took a live one's.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_domain_id_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" domain id cases, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a new domain's id is never zero, pass-through's"
			   " or a live one's, and never one its engines cannot"
			   " hold by their CAP.ND (#610)\r\n"
			 : " — WRONG, two domains would share an id, and an"
			   " engine serve one of them the other's cached"
			   " translations (#610)\r\n");
	}

	/*
	 * #610: and the memory firmware reserves for a device, which was
	 * recorded, printed below, and in no domain.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_region_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" reserved-region cases on literal tables, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a device's own are mapped one to one in its"
			   " domain, no address or grant lies over them, a"
			   " release leaves them, and one a domain cannot hold"
			   " leaves the device without a domain (#610)\r\n"
			 : " — WRONG, a device given a domain would lose the"
			   " memory its firmware runs it in, or reach memory it"
			   " never may (#610)\r\n");
	}

	/*
	 * #619: and what iommu= on a command line takes back, on lines written
	 * in iommu.c: one word each, the first that is there, and nothing for a
	 * word that is none of the four.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_words_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" command lines read for iommu=, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — off takes both halves back, dma and interrupts"
			   " leave their own, and a word misspelled takes"
			   " nothing (#619)\r\n"
			 : " — WRONG, a boot would leave its devices open, or"
			   " close them, against its command line (#619)\r\n");
	}

	/*
	 * #610: which engine covers a function -- an I/O APIC's, an HPET's or
	 * a namespace's scope, or a route's first hop, counted as covering.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_coverage_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" coverage cases on literal tables, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a function is covered by the scope that names it,"
			   " a range, a bridge above it or the rest of its"
			   " segment, and not by an I/O APIC's, an HPET's or a"
			   " namespace's numbers, nor by a route that ends"
			   " nowhere (#610)\r\n"
			 : " — WRONG, a device behind no engine would be given a"
			   " domain no engine reads, its DMA reaching physical"
			   " memory at the address it was told (#610)\r\n");
	}

	/*
	 * #610: and which ids pass through a translating engine before anybody
	 * claims their device: all of a bus's did, and AMD's 65536.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_ids_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" questions of which ids pass through, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a function's, the one it sends as and one the"
			   " tables name by itself, and no other (#610)\r\n"
			 : " — WRONG, a device sending under an id nobody has"
			   " would go round its domain (#610)\r\n");
	}

	/*
	 * #610: and whose id its requests carry, by the IVRS's alias entries
	 * and past a bridge: such a function was given a domain of its own.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_alias_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" questions of whose id a function sends as, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — another's by an alias entry or past a bridge, and"
			   " its own where nothing else sends it (#610)\r\n"
			 : " — WRONG, a function would be given a domain that its"
			   " own requests do not go through (#610)\r\n");
	}

	/*
	 * #1179: and which are then one device to an engine, and share a domain:
	 * one left out would have requests that do not go through it.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_groups_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" questions of what is one device to an engine, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — all whose requests may carry an id in common, by the"
			   " bridges above them and by an alias entry (#1179)\r\n"
			 : " — WRONG, a function would be left out of the domain"
			   " that its own requests go through (#1179)\r\n");
	}

	/*
	 * #1179: and two of them in that domain, each with its own grants.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_shared_domain_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" questions of two devices in one scratch domain, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — what one was granted goes with it, and the other's"
			   " stays (#1179)\r\n"
			 : " — WRONG, a device would lose a buffer it was granted,"
			   " or one would stay behind its driver (#1179)\r\n");
	}

	/*
	 * #610: an attach whose invalidation failed left the new entry in
	 * place, and its id free for the next domain.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_attach_undo_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" attaches whose invalidation fails, on entries of the"
		      " boot's own, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — the entry that was there is back and forgotten,"
			   " and an attach that cannot be sure of it says so"
			   " (#610)\r\n"
			 : " — WRONG, a device would be left in a domain nobody"
			   " records, its id given to the next (#610)\r\n");
	}

	/* #599: the per-device refusal count, on a scratch table. */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_fault_ledger_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" fault-log cases, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a device's refusals only ever go up, a group's"
			   " are one device's, and one the log has no room to"
			   " name is counted as unplaced\r\n"
			 : " — WRONG, a driver asking whether it was refused"
			   " could be told no\r\n");
	}

	/* #599: the drains, on fabricated engines. */
	{
		unsigned ran = 0, wrong = 0, failed = 0;
		int ok = iommu_fault_drain_check(&ran, &wrong, &failed);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" fault-drain cases on fabricated engines, ");
		kputdec(wrong);
		kputs(" wrong");
		if (!ok) {
			/* #599: bit n is the (n+1)th case; A6 has two */
			kputs(" (bits: A1-A6, A6 again, A7, A8, V1-V3, A9; failed mask ");
			kputdec(failed);
			kputs(")");
		}
		kputs(ok ? " — a full log, an overflow flag and an entry never"
			   " written are each counted as a possible loss\r\n"
			 : " — WRONG, refusals could go missing and nothing say"
			   " so\r\n");
	}

	/* #683: and the takeover's part, on a fabricated engine. */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_fault_takeover_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" takeover cases on a fabricated engine, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a predecessor's fault records freed unread and none"
			   " of them logged, its overflow cleared after them, and"
			   " an engine with none left alone (#683)\r\n"
			 : " — WRONG, a predecessor's faults could be read as this"
			   " kernel's, or its overflow keep the engine from"
			   " recording (#683)\r\n");
	}

	/*
	 * #683: and protected memory a predecessor left on, turned off on a
	 * fabricated engine: QEMU's has no PMEN, and omen's firmware leaves it
	 * off.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_vtd_pmen_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" protected-memory cases on a fabricated engine, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — protected memory a predecessor left on turned off"
			   " where the engine has it, its reserved bits kept, an"
			   " engine without it left alone, and one still protecting"
			   " counted as left on (#683)\r\n"
			 : " — WRONG, protected memory a predecessor left on could"
			   " go on blocking dma unreported, or a register an engine"
			   " does not have be written (#683)\r\n");
	}

	/*
	 * #611: an AMD command ring its engine stopped, restarted -- asked of a
	 * fabricated engine on every board, QEMU's never stopping.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_amd_command_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" command-ring cases on a fabricated engine, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a ring its engine stopped is restarted as Rev"
			   " 3.11 section 2.4 says, CmdBufEn off and then on,"
			   " and a running one left alone (#611)\r\n"
			 : " — WRONG, a ring its engine stopped would stay"
			   " stopped, or a running one be restarted (#611)\r\n");
	}

	/*
	 * ⚠️ AND THE WORDS INTERRUPT REMAPPING IS MADE OF, ON EVERY BOARD
	 * (#598).  An entry is written once and read only by an engine, so a
	 * wrong bit is not a wrong answer here: it is an interrupt delivered
	 * to the wrong processor, or one that any device can trigger.  Intel's
	 * invalidation descriptors are checked here too, and a wrong bit in
	 * one leaves an entry or a translation cached after the kernel takes
	 * it as forgotten, or a wait that never sees its own answer -- the
	 * WRONG says all three, where it named only the interrupt and the
	 * IOTLB's case with #682's drains failed under it (#682).
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_interrupt_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" interrupt remapping words encoded and decoded, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — both vendors' empty entries refuse, an intel"
			   " entry that accepts any source is not one of"
			   " ours, and an index's sixteenth bit travels"
			   " apart\r\n"
			 : " — WRONG, an interrupt would go somewhere the"
			   " kernel did not send it, an invalidation leave"
			   " cached what it was sent to forget, or a wait"
			   " never see its own answer\r\n");
	}

	/*
	 * ⚠️ AND THE QUEUE THOSE WORDS WILL BE FORGOTTEN THROUGH (#598), on a
	 * fabricated engine, so it is asked here too and not only where an
	 * intel engine exists.
	 */
	{
		unsigned ran = 0, wrong = 0;
		int ok = iommu_queue_check(&ran, &wrong);

		kputs("UrMach x86-64: ");
		kputdec(ran);
		kputs(" invalidation-queue cases on a fabricated engine, ");
		kputdec(wrong);
		kputs(" wrong");
		kputs(ok ? " — a full ring writes nothing, the end wraps to"
			   " slot zero, only a wait's own number answers it,"
			   " and an IOTLB invalidation asks a version-1 engine"
			   " for the drains its CAP offers (#682)\r\n"
			 : " — WRONG, the engine would read a descriptor nobody"
			   " wrote, a wait would end before its work, or a"
			   " revoked page take a write already translated"
			   " (#682)\r\n");
	}

	if (iommu_vendor() == IOMMU_NONE) {
		iommu_state_said(0, 0, !iommu_dma_wanted()
				       || !iommu_interrupts_wanted()
				 ? "no engine remaps here, and iommu= had none to"
				   " turn off (#619)"
				 : "no engine remaps here (#619)");
		return;
	}

	/*
	 * ⚠️ A machine describing itself twice, if it ever happens.  The first
	 * reader to find its table ends the search, so without this the second
	 * table would go unmentioned and the choice would look like there had
	 * been nothing to choose.
	 */
	if (iommu_both_tables())
		/* not judged here (#839) */
		kputs("UrMach x86-64: BOTH VENDORS' TABLES ARE PRESENT — this"
		      " machine describes itself twice, and only one was"
		      " read\r\n");

	kputs("UrMach x86-64: dma remapping by ");
	kputs(iommu_vendor() == IOMMU_INTEL ? "vt-d" : "amd-vi");
	kputs(", ");
	kputdec(units);
	kputs(" engine(s), platform address width ");
	kputdec(iommu_platform_address_bits());
	kputs(" bits");
	if (iommu_x2apic_discouraged())
		kputs(", firmware asks for no x2apic");
	if (iommu_dma_remapping_discouraged())		/* #683 */
		kputs(", firmware asks for no dma remapping, which is honoured");
	kputs("\r\n");

	for (unsigned i = 0; i < units; i++) {
		const struct iommu_unit *u = iommu_unit(i);

		kputs("UrMach x86-64:   engine ");
		kputdec(i);
		kputs(" segment ");
		kputdec(u->segment);
		kputs(" at ");
		kputhex64(u->register_base);
		/*
		 * ⚠️ The window SIZE is printed, and it is not decoration.
		 *
		 * In a DRHD the flags byte and the size byte are adjacent, and
		 * reading them the wrong way round produces a result that
		 * looks entirely reasonable from every other line here: the
		 * base address is still right, so the registers still answer,
		 * and the only two symptoms are a `covers everything' that is
		 * missing and a window twice the size it should be.  One of
		 * those is invisible without the other, so both are shown.
		 */
		/*
		 * ⚠️ "not stated" and "zero bytes" are different answers and
		 * must not print the same.  A DRHD gives a base and an extent;
		 * an IVHD gives only a base, so a number here on an AMD
		 * machine would be the reader's guess sitting in a field whose
		 * other filler puts the firmware's statement.
		 */
		if (u->register_size) {
			kputs(" window ");
			kputdec(u->register_size);
			kputs(" bytes, ");
		} else {
			kputs(" window size not stated, ");
		}

		kputs(u->covers_rest ? "covering everything else and "
				     : "covering ");
		kputdec(u->scope_count);
		kputs(" named device(s)\r\n");

		/*
		 * And which ones.  Named rather than counted because stage 3
		 * has to put each of them in a domain, and a device that was
		 * counted and not named is a device nobody puts anywhere.
		 */
		if (u->scope_count) {
			kputs("UrMach x86-64:    ");
			for (unsigned s = 0; s < u->scope_count; s++) {
				const struct iommu_scope *sc
					= iommu_scope(u->scope_first + s);

				scope_say(sc);
				if (sc->kind == IOMMU_SCOPE_IOAPIC)
					kputs("(ioapic)");
				else if (sc->kind == IOMMU_SCOPE_HPET)
					kputs("(hpet)");
				else if (sc->kind == IOMMU_SCOPE_BRIDGE)
					kputs("(bridge)");
				/*
				 * Named in AML, by a HID or an ANDD, and
				 * sending as this DeviceID (#681): said, so
				 * that four UARTs sharing one id do not read
				 * as one device listed four times.
				 */
				else if (sc->kind == IOMMU_SCOPE_NAMESPACE)
					kputs("(acpi)");
				/*
				 * A path longer than one hop was followed to
				 * the device; where a bridge of it is not
				 * there, the bus above is where the ROUTE
				 * starts (#610).  Said, because the two look
				 * identical.
				 */
				if (!sc->located)
					kputs("(a route that ends nowhere)");
				else if (sc->depth > 1)
					kputs("(behind bridges)");
				if (sc->below_first != 0) {
					kputs("(buses ");
					kputdec(sc->below_first);
					kputs("-");
					kputdec(sc->below_last);
					kputs(")");
				}
				if (sc->aliased) {
					kputs("(sends as ");
					kputdec(sc->alias >> 8);
					kputs(":");
					kputdec((sc->alias >> 3) & 0x1F);
					kputs(".");
					kputdec(sc->alias & 7);
					kputs(")");
				}
				/*
				 * #684: what its IVRS entry says it may
				 * assert -- Table 106's INITPass, EIntPass,
				 * NMIPass, Lint0Pass and Lint1Pass, bits 0-2,
				 * 6 and 7 -- which its interrupt word passes
				 * where interrupts are remapped, rather than
				 * target-aborting.
				 */
				if (sc->setting & 0xC7u) {
					kputs("[passes");
					if (sc->setting & 0x01u)
						kputs(" init");
					if (sc->setting & 0x02u)
						kputs(" extint");
					if (sc->setting & 0x04u)
						kputs(" nmi");
					if (sc->setting & 0x40u)
						kputs(" lint0");
					if (sc->setting & 0x80u)
						kputs(" lint1");
					kputs("]");
				}
			}
			kputs("\r\n");
		}

		if (!u->answered) {
			/*
			 * The table gave an address and nothing was there.
			 * This is the failure the register read exists to
			 * catch, so it is named rather than folded into a
			 * count — a wrong base address and a missing engine
			 * look identical from the table's side.
			 */
			kputs("UrMach x86-64:     ITS REGISTERS DID NOT ANSWER, WRONG"
			      " — the table's address names nothing\r\n");
			continue;
		}

		answered++;
		if (u->interrupt_remapping)
			remapping++;

		/*
		 * 🔴 Zero page levels is a REFUSAL, not an absence: the
		 * engine reported an encoding its reader does not know, and
		 * the reader declined to invent the safest-looking width.
		 * Said in its own words, because "48 bits", "0 bits" and
		 * "nobody could read it" are three answers and the third must
		 * not be rendered as the second.
		 */
		/*
		 * #684: and zero levels from an engine whose IVHD says HATDis
		 * is no refusal: it translates nothing, by its own description,
		 * and remaps interrupts.  QEMU's dma-translation=off.
		 */
		if (u->page_levels == 0 && iommu_vendor() == IOMMU_AMD
		    && iommu_amd_hat_disabled(i)) {
			kputs("UrMach x86-64:     translates nothing — HATDis,"
			      " its ivhd says host translation is not supported"
			      " — and remaps interrupts (#684)\r\n");
			continue;
		}
		if (u->page_levels == 0) {
			/* not judged here (#839) */
			kputs("UrMach x86-64:     ITS FEATURE REGISTER USES AN"
			      " ENCODING THIS KERNEL DOES NOT KNOW\r\n");
			kputs("UrMach x86-64:     caps ");
			kputhex64(u->vendor_caps[0]);
			kputs(" ");
			kputhex64(u->vendor_caps[1]);
			kputs("\r\n");
			continue;
		}

		/*
		 * ⚠️ AMD has no version register, so zero here is "there was
		 * nothing to read" and not "version 0.0".  Its engine was
		 * identified by the capability comparison instead, which is a
		 * stronger claim than a version number.
		 */
		if (u->version) {
			kputs("UrMach x86-64:     version ");
			kputdec(u->version >> 4);
			kputs(".");
			kputdec(u->version & 0xF);
			kputs(",");
		} else {
			kputs("UrMach x86-64:     no version register,");
			/*
			 * #681: and on AMD whether the capability's Enable bit
			 * was set -- said, not asked: QEMU's engine leaves it
			 * clear and its registers answered all the same, and
			 * one whose registers did not was not recorded.
			 */
			if (iommu_vendor() == IOMMU_AMD && !iommu_amd_cap_enabled(i))
				kputs(" its capability's Enable bit clear and"
				      " its registers answering all the same,");
		}
		kputs(" translates ");
		kputdec(u->address_bits);
		kputs(" bits, page tables");
		for (unsigned l = 0; l < 8; l++)
			if (u->page_levels & (1u << l)) {
				kputs(" ");
				kputdec(l);
				kputs("-level");
			}
		/*
		 * #598's C7: on AMD the control register's Coherent bit is the
		 * device table's, not the walks' -- those follow a DTE's SD,
		 * clear in every entry written here.
		 */
		if (iommu_vendor() == IOMMU_AMD)
			kputs(iommu_amd_devtab_snooped(i)
			      ? ", page walks snooped (sd clear), the device"
				" table too, as its ivhd recommends"
			      /* not judged here (#839) */
			      : ", page walks snooped (sd clear), the device"
				" table NOT, as its ivhd recommends");
		else
			kputs(u->coherent_walk ? ", coherent walks"
					       /* not judged here (#839) */
					       : ", NON-coherent walks");

		/*
		 * ⚠️ What remapping interrupts would need, said before anything
		 * tries to turn it on (#598).  An engine that cannot forget an
		 * entry is said in capitals because the specification rules it
		 * out, and one that blocks every message while remapping is
		 * off is said because it makes the order of the boot matter.
		 */
		if (!u->interrupt_remapping) {
			kputs(", no interrupt remapping\r\n");
		} else {
			kputs(", remaps interrupts to ");
			kputs(u->interrupt.x2apic ? "32-bit" : "8-bit");
			kputs(" apic ids");
			if (!u->interrupt.can_forget)
				/* not judged here (#839) */
				kputs(" BUT CANNOT BE MADE TO FORGET AN ENTRY");
			if (u->interrupt.x2apic_required)
				kputs(", in x2apic mode only");
			if (u->interrupt.required)
				kputs(", and blocks every interrupt until it"
				      " remaps");
			kputs("\r\n");
		}

		kputs("UrMach x86-64:     caps ");
		kputhex64(u->vendor_caps[0]);
		kputs(" ");
		kputhex64(u->vendor_caps[1]);
		kputs("\r\n");

		/*
		 * #682: what this kernel's IOTLB invalidations ask of the
		 * engine -- the drains a version-1 engine offers, which it does
		 * only when asked (iommu_unit_drains()).  Said in every boot:
		 * every revoke and detach goes through them.
		 */
		if (iommu_vendor() == IOMMU_INTEL && u->version != 0) {
			unsigned d = iommu_unit_drains(i);

			kputs("UrMach x86-64:     its IOTLB invalidations ");
			if (((u->version >> 4) & 0xF) >= 2)
				kputs("drain without being asked, version 2 or"
				      " later");
			else if (d == (IOMMU_VTD_DRAIN_READS
				       | IOMMU_VTD_DRAIN_WRITES))
				kputs("ask for reads and writes drained, as its"
				      " CAP.DRD and CAP.DWD offer");
			else if (d == IOMMU_VTD_DRAIN_READS)
				kputs("ask for reads drained, as its CAP.DRD"
				      " offers, and cannot ask for writes");
			else if (d == IOMMU_VTD_DRAIN_WRITES)
				kputs("ask for writes drained, as its CAP.DWD"
				      " offers, and cannot ask for reads");
			else
				kputs("cannot ask for a drain, its CAP.DRD and"
				      " CAP.DWD clear");
			kputs(" (#682)\r\n");
		}
	}

	for (unsigned i = 0; i < iommu_reserved_count(); i++) {
		const struct iommu_reserved *r = iommu_reserved(i);

		/*
		 * The regions firmware left devices running in, one by one and
		 * each with whose it is, because each is in the domain any of
		 * them is given (#610): it said how many devices, and not which.
		 */
		kputs("UrMach x86-64:   reserved ");
		kputhex64(r->base);
		kputs("..");
		kputhex64(r->limit);
		kputs(" for ");
		if (r->every) {
			kputs("every device");
		} else {
			kputdec(r->scope_count);
			kputs(" device(s)");
			for (unsigned s = 0; s < r->scope_count; s++)
				scope_say(iommu_scope(r->scope_first + s));
		}

		/*
		 * #610: an AMD block can say the opposite of the two others,
		 * and all three were said to be memory a device must reach.
		 */
		if (r->access == 0)
			kputs(", which must never reach it (#610)");
		else if (r->access == IOMMU_RESERVED_READ)
			kputs(", which must keep reading it");
		else if (r->access == IOMMU_RESERVED_WRITE)
			kputs(", which must keep writing it");
		else
			kputs(", which must keep reaching it");
		if (iommu_reserved_refusal(i) != 0) {
			kputs(" -- and ");
			kputs(iommu_reserved_refusal(i));
			kputs(": a device it is for is given no domain (#610)");
		}
		kputs("\r\n");
	}

	/*
	 * ⚠️ The two independent statements about where the structures end.
	 * See iommu_walk_exact(): it compares this reader's arithmetic against
	 * a number the firmware wrote -- and a misparsed table CAN pass it by
	 * accident.  pavillion's did, its last four entries misread into a
	 * device and still ending on the block's end (#681).  How each entry
	 * is stepped is checked by iommu_ivrs_check(), above, on every board.
	 */
	kputs("UrMach x86-64:   the walk ");
	kputs(iommu_walk_exact()
	      ? "consumed the table exactly"
	      : "DID NOT ADD UP, WRONG — structures were misread");
	kputs(iommu_truncated() ? ", and there was more than fits\r\n"
				: "\r\n");

	/*
	 * The table's claim against the silicon's.  A disagreement is a
	 * finding and not a formality: #457 programs MSI-X tables from the
	 * kernel precisely because nothing polices what a device writes to
	 * 0xFEE00000, and whether that can ever become enforced rather than
	 * conventional is exactly this bit.
	 *
	 * ⚠️ EVERY answered engine, not one of them.  The first version asked
	 * whether any engine agreed, which on a machine with four engines and
	 * one that remaps would have read as agreement -- and the devices
	 * behind the other three would have had their interrupts unpoliced
	 * with nothing said.  A machine that claims nothing has to have no
	 * engine that does; a machine that claims it has to have them all.
	 */
	{
		int claim = iommu_platform_interrupt_remapping();

		kputs("UrMach x86-64:   interrupt remapping: firmware ");
		kputs(claim < 0 ? "does not say" : (claim ? "says yes"
							  : "says no"));
		kputs(", ");
		kputdec(remapping);
		kputs(" of ");
		kputdec(answered);
		kputs(" engine(s) support it");

		/*
		 * ⚠️ No comparison when the table said nothing.  AMD's carries
		 * no platform flag, and the first version recorded that as
		 * "no" -- so every AMD boot reported a disagreement between
		 * the firmware and the engines where there were not two
		 * statements to disagree.
		 */
		if (claim < 0)
			kputs("\r\n");
		else
			kputs((claim ? (answered > 0 && remapping == answered)
				     : (remapping == 0))
			      ? "\r\n" : " — THEY DISAGREE, WRONG\r\n");

		/*
		 * ── AND THE DECISION #432 ASKED FOR, TAKEN ───────────────
		 *
		 * That issue's scope says to decide whether interrupt
		 * remapping belongs to it or to a follow-on, "but decide
		 * rather than forget".  It does not belong to it, and the
		 * reason is not effort:
		 *
		 * An MSI is a DMA WRITE to 0xFEE00000, so the hole #432 closes
		 * for buffers is open for interrupts — and both specifications
		 * put that range OUTSIDE any domain this issue builds.  Intel
		 * Rev 5.20 §3.15 and AMD Rev 3.11 §2.1.4.2 both say a write
		 * there is an interrupt request and is "not subjected to DMA
		 * remapping (even if translation structures specify a mapping
		 * for this range)".  So no arrangement of the page tables
		 * built here could police it: it is a DIFFERENT mechanism with
		 * its own table, its own enable bit, and its own interaction
		 * with the APIC — the same size of bring-up risk as turning
		 * translation on was, and not a finishing touch on it.
		 *
		 * 🔑 AND THE PROPERTY IS ALREADY ENFORCED ANOTHER WAY, which
		 * is what makes deferring it a decision rather than a gap.
		 * #457 put the MSI-X table in the KERNEL: device_msi_register
		 * takes a bus/device/function and answers a slot number, and
		 * no address crosses that interface in either direction.  What
		 * defeats it is device_mmio_map, which will map any physical
		 * page — so a driver holding the master port can map the MSI-X
		 * BAR and write its own entry.  Closing THAT is #511 and #513,
		 * it is needed whether or not the hardware ever remaps, and it
		 * is where the work went.
		 *
		 * #598 is the follow-on: the interrupt tables are built below
		 * on every boot, and remapping is turned on where every engine
		 * can (#619).  Where it is not, this line is still the whole
		 * answer.
		 */
		kputs("UrMach x86-64:   a message-signalled interrupt is a"
		      " write the hardware exempts from every domain (#432):"
		      " where no engine remaps it, what keeps the table honest"
		      " is that the kernel writes it (#511, #513)\r\n");
	}

	/*
	 * The other place the table and the silicon can disagree, and the one
	 * that costs a driver rather than an interrupt: how far an address may
	 * travel on this machine against how far an engine can translate.  An
	 * engine narrower than its platform is a device that can be handed an
	 * address it will happily reach and no engine can police -- which is
	 * the exact hole #432 exists to close, reappearing inside the thing
	 * that closes it.
	 */
	{
		unsigned widths_read = 0, untranslating = 0;

		/*
		 * #684: an engine with HATDis has no width to read -- it
		 * translates nothing -- and is not asked.
		 */
		for (unsigned i = 0; i < units; i++) {
			if (!iommu_unit(i)->answered)
				continue;
			if (iommu_vendor() == IOMMU_AMD
			    && iommu_amd_hat_disabled(i))
				untranslating++;
			else if (iommu_unit(i)->address_bits)
				widths_read++;
		}

		if (untranslating != 0 && untranslating == answered) {
			kputs("UrMach x86-64:   no engine translates, every one"
			      " with HATDis, so no address width is asked"
			      " (#684)\r\n");
		} else {
			kputs("UrMach x86-64:   every engine reaches the"
			      " platform's ");
			kputdec(iommu_platform_address_bits());
			kputs(" bits");

			/*
			 * ⚠️ Three outcomes and not two.  An engine whose
			 * width was never decoded makes
			 * iommu_address_bits_ok() answer no -- correctly,
			 * since it refuses to promise what nobody read -- and
			 * printing that as "an engine is narrower" would report
			 * a hardware finding where there is only an unfinished
			 * reader.
			 */
			if (widths_read < answered - untranslating)
				/* not judged here (#839) */
				kputs(" — UNKNOWN, engine widths not decoded on"
				      " this vendor\r\n");
			else
				kputs(iommu_address_bits_ok(
					      iommu_platform_address_bits())
				      ? "\r\n"
				      /* not judged here (#839) */
				      : " — NO, AN ENGINE IS NARROWER THAN THE"
					" MACHINE\r\n");
		}
	}

	/*
	 * 🔴 AND WHO IS COVERED BY NOBODY, which is the question stage 3 has to
	 * answer before it can promise anything.  The engines are asked about
	 * every function actually on the bus rather than the other way round:
	 * a scope list read back to itself would agree with itself, and what
	 * matters is the devices that appear in NO list.
	 *
	 * ⚠️ It is not a hypothetical.  QEMU's IVRS under KVM names seven
	 * devices, has no catch-all, and does not mention the I/O APIC — while
	 * the same QEMU under TCG does.  Measured both ways with the same
	 * binary, so it is the accelerator and not this reader (#516).
	 */
	{
		unsigned on_bus = 0, uncovered = 0;

		for (unsigned d = 0; d < 32; d++)
			for (unsigned f = 0; f < 8; f++) {
				uint32_t vendor = pci_cfg_read(0, 0, (uint8_t)d,
							       (uint8_t)f,
							       PCI_VENDOR_ID);

				if (vendor == 0xFFFFFFFFu)
					continue;

				on_bus++;
				if (iommu_unit_for(0, 0, (uint8_t)d,
						   (uint8_t)f) < 0) {
					if (uncovered == 0)
						/* not judged here (#839) */
						kputs("UrMach x86-64:   NO"
						      " ENGINE COVERS:");
					uncovered++;
					kputs(" 0:");
					kputdec(d);
					kputs(".");
					kputdec(f);
				}

				/*
				 * ⚠️ ALL EIGHT FUNCTIONS, ALWAYS.  The usual
				 * rule is to skip 1 through 7 unless the
				 * header type says multi-function, and every
				 * other walk here does that.  Not this one:
				 * its job is to name devices NOBODY polices,
				 * and a device it never looked at is a device
				 * it cannot report.  Erring toward extra
				 * configuration reads at boot costs nothing;
				 * erring the other way is an unpoliced device
				 * that this line calls covered.
				 *
				 * It is not hypothetical — the first version
				 * counted five functions on a bus with seven.
				 */
			}

		if (uncovered)
			kputs("\r\n");

		kputs("UrMach x86-64:   ");
		kputdec(on_bus - uncovered);
		kputs(" of ");
		kputdec(on_bus);
		kputs(" devices on bus 0 have an engine responsible for them");
		kputs(uncovered ? " — the rest are unpoliced\r\n" : "\r\n");
	}

	/* #1179: and what no engine can tell apart, by its ids. */
	{
		const struct iommu_groups *g = iommu_groups();

		for (unsigned i = 0; i < g->n; i++) {
			if (i == 0 || g->group[i] != g->group[i - 1])
				kputs("UrMach x86-64:   one device to an engine:");
			kputs(" ");
			kputbdf(g->id[i] >> 8, (g->id[i] >> 3) & 0x1Fu,
				g->id[i] & 7u);
			if (i + 1 == g->n || g->group[i + 1] != g->group[i])
				kputs(" — ids that one function may send under, so"
				      " they have one domain (#1179)\r\n");
		}
		if (g->more)
			kputs("UrMach x86-64:   and more than there is room for:"
			      " what shares an id is given no domain"
			      " (#1179)\r\n");
	}

	/*
	 * Stage 2a: the tables that would be programmed, built and read back.
	 *
	 * 🔴 NOTHING IS PROGRAMMED.  This allocates, fills and verifies, and
	 * writes not one engine register — so a machine that booted before it
	 * boots after it.  Enabling translation is the next step and the first
	 * one in #432 that can stop a machine, which is why it does not arrive
	 * in the same boot as the arithmetic it depends on.
	 */
	{
		uint64_t flushed = iommu_table_lines_flushed();
		int ok = iommu_build_passthrough();
		const struct iommu_tables *t = iommu_tables();

		kputs("UrMach x86-64:   passthrough tables ");
		if (!ok) {
			kputs("COULD NOT BE BUILT, WRONG — no frames, or an engine"
			      " that cannot pass through\r\n");
		} else {
			kputs("at ");
			kputhex64(t->root);
			kputs(", ");
			kputdec(t->devices);
			kputs(" entries in ");
			kputdec(t->frames);
			kputs(" frames, every one read back");

			/*
			 * #598's C7: and every line of every frame out of the
			 * caches, on an engine whose walks do not snoop them --
			 * counted, so a frame the build forgot is a number short.
			 */
			uint64_t want = iommu_tables_uncached()
					? (uint64_t)t->frames * 64u
					: iommu_amd_devtab_uncached()
					? t->root_bytes / 64u : 0;

			flushed = iommu_table_lines_flushed() - flushed;
			if (want == 0)
				kputs("\r\n");
			else if (flushed == want) {
				kputs(" and out of the caches, ");
				kputdec((unsigned)flushed);
				kputs(iommu_vendor() == IOMMU_AMD
				      ? " lines — the device table is read"
					" without snooping, as the ivhd"
					" recommends\r\n"
				      : " lines — the walks do not snoop them"
					" (ECAP.C clear)\r\n");
			} else {
				kputs(" — WRONG, ");
				kputdec((unsigned)flushed);
				kputs(" of ");
				kputdec((unsigned)want);
				kputs(" lines left the caches, and the engine"
				      " does not snoop them\r\n");
			}
		}

		/*
		 * #598: and the interrupt tables the same way — built, every
		 * entry written refusing and read back, nothing pointed at
		 * them.  Pointing the engines at them comes after, and is the
		 * first step that can stop an interrupt.
		 */
		{
			int built = iommu_build_interrupt_tables();
			const struct iommu_interrupt_tables *it =
				iommu_interrupt_tables();

			kputs("UrMach x86-64:   interrupt remapping ");
			if (it->engines == 0) {
				kputs("tables not built — no engine remaps"
				      " interrupts\r\n");
			} else if (iommu_vendor() == IOMMU_AMD) {
				kputs("tables: ");
				kputdec(it->tables);
				kputs(" of 256 entries, ");
				kputdec(it->entries);
				kputs(" read back not present, ");
				kputdec(it->wrong);
				kputs(" wrong — ");
				kputdec(it->named);
				kputs(" for the sources the ivrs names, a table"
				      " per device id (");
				kputdec(it->ioapics);
				kputs(" i/o apic, ");
				kputdec(it->hpets);
				kputs(" hpet)");
				kputs(built ? " and 1 closed for every other device,"
					      " nothing points at them yet\r\n"
					    : " — WRONG, no frame or no room, or an"
					      " entry nobody wrote would be read as"
					      " one\r\n");
				if (built && it->ioapics == 0)
					kputs("UrMach x86-64:   the ivrs names no i/o"
					      " apic — its pins could not be remapped"
					      " here\r\n");
			} else if (it->tables == 0) {
				kputs("table COULD NOT BE BUILT, WRONG — no frame\r\n");
			} else {
				kputs("table at ");
				kputhex64(it->intel_table);
				kputs(", ");
				kputdec(it->entries);
				kputs(" entries read back not present, ");
				kputdec(it->wrong);
				kputs(" wrong, for ");
				kputdec(it->engines);
				kputs(" engine(s) to share — IRTA_REG will be ");
				kputhex64(it->intel_irta);
				kputs(built ? ", nothing points at it yet\r\n"
					    : " — WRONG, an entry nobody wrote would"
					      " be read as one\r\n");
			}
		}

		/*
		 * #598: and whether the HPET's FSB message could be remapped --
		 * only through an entry of its own, which needs a table naming
		 * the HPET, the DMAR's scope or the IVRS's special entry, for
		 * the requester id it carries; where none does, -H with
		 * interrupts remapped takes the HPET's I/O APIC pin
		 * (time/hpet_event.c).  On every boot, with how many
		 * comparators can send the message at all: otherwise only a -H
		 * boot would say either.
		 */
		if (iommu_interrupt_tables()->engines != 0 && hpet_present()) {
			struct hpet_comparator_caps caps;
			unsigned fsb = 0;
			uint16_t source;
			int named = iommu_hpet_source(hpet_number(), &source);

			for (unsigned n = 0; n < hpet_comparators(); n++) {
				hpet_comparator_caps(n, &caps);
				if (caps.fsb)
					fsb++;
			}
			kputs("UrMach x86-64:   HPET ");
			kputdec(hpet_number());
			kputs(named ? " is named in the " : " is not named in the ");
			kputs(iommu_vendor() == IOMMU_AMD ? "ivrs" : "dmar");
			kputs(", and ");
			kputdec(fsb);
			kputs(" of its ");
			kputdec(hpet_comparators());
			kputs(" comparators can send an FSB message");
			kputs(fsb == 0 ? " — no message to remap (#598)\r\n"
			      : named ? " — with interrupts remapped, -H sends it"
					" through an entry of its own (#598)\r\n"
			      : " — with interrupts remapped it could not be"
				" sent, and -H takes its I/O APIC pin"
				" (#598)\r\n");
		}

		/*
		 * #683: every Intel engine taken over as found, in every boot
		 * and before anything below programs one: protected memory a
		 * predecessor left on blocks DMA and reports nothing, an
		 * unmasked fault message goes out on a vector this kernel never
		 * claimed, and its queue errors and fault records stop the queue
		 * and fill the first poll.  Said with what it found, and WRONG of
		 * whatever is still set once it is done.
		 */
		if (iommu_vendor() == IOMMU_INTEL) {
			struct iommu_takeover to;

			iommu_take_over(&to);
			kputs("UrMach x86-64:   ");
			kputdec(to.engines);
			kputs(" engine(s) taken over as found: protected memory ");
			if (to.pmen_found != 0) {
				kputs("was on in ");
				kputdec(to.pmen_found);
				kputs(", turned off; ");
			} else {
				kputs("off; ");
			}
			kputs("the fault message ");
			if (to.fectl_found != 0) {
				kputs("unmasked in ");
				kputdec(to.fectl_found);
				kputs(", masked; ");
			} else {
				kputs("masked; ");
			}
			if (to.errors_found + to.records + to.overflows == 0) {
				kputs("no queue error, fault record or overflow a"
				      " predecessor left (#683)\r\n");
			} else {
				kputdec(to.errors_found);
				kputs(" engine(s) with queue errors, ");
				kputdec(to.records);
				kputs(" fault record(s) and ");
				kputdec(to.overflows);
				kputs(" overflow(s) a predecessor left, cleared"
				      " (#683)\r\n");
			}
			if (to.queues_off != 0) {
				kputs("UrMach x86-64:   a predecessor's invalidation"
				      " queue quiesced and turned off in ");
				kputdec(to.queues_off);
				kputs(" engine(s), ");
				kputdec(to.corrected);
				kputs(" descriptor(s) it had refused corrected first"
				      " (#683)\r\n");
			}
			if (to.queues_left != 0) {
				kputs("UrMach x86-64:   a predecessor's invalidation"
				      " queue still on in ");
				kputdec(to.queues_left);
				kputs(" engine(s) after the takeover — WRONG, this"
				      " kernel cannot start its own there (#683)\r\n");
			}
			if (to.pmen_left != 0) {
				kputs("UrMach x86-64:   protected memory still on in ");
				kputdec(to.pmen_left);
				kputs(" engine(s) after the takeover — WRONG, DMA to"
				      " its regions refused and never reported"
				      " (#683)\r\n");
			}
			if (to.fectl_left != 0) {
				kputs("UrMach x86-64:   the fault message still unmasked"
				      " in ");
				kputdec(to.fectl_left);
				kputs(" engine(s) after the takeover — WRONG, a fault"
				      " would send it on a vector this kernel never"
				      " claimed (#683)\r\n");
			}
			if (to.errors_left != 0) {
				kputs("UrMach x86-64:   a queue error or a fault still"
				      " set in ");
				kputdec(to.errors_left);
				kputs(" engine(s) after the takeover — WRONG, its queue"
				      " stopped or its first poll a predecessor's"
				      " (#683)\r\n");
			}
		}

		/*
		 * #598: what remapping must do before translation is on.  On
		 * AMD that is every device table entry's interrupt half, which
		 * an engine already running could have cached; on Intel there
		 * is nothing.  Whether it worked is asked again by the turning
		 * on below, which says so.
		 */
		if (iommu_interrupts_wanted())
			(void) iommu_prepare_interrupt_remapping();

		/*
		 * 🔴 AND ONLY NOW.  Translation was behind `-I' until #619, and
		 * is on now wherever the tables read back and the firmware does
		 * not ask otherwise.  iommu=off or iommu=interrupts enables
		 * nothing here, so a machine this cannot survive can still be
		 * booted to find out why — and the same kernel, the same image
		 * and the same boot run twice is what makes #432's "measure the
		 * cost rather than assume it" a thing anyone can do.
		 */
		if (ok && iommu_dma_wanted()
		    && iommu_translation_declined() == 0) {
			int on = iommu_enable_translation();	/* #684 */

			kputs("UrMach x86-64:   translation ");
			kputs(on ? "IS ON — and the hardware says so\r\n"
				 : "COULD NOT BE ENABLED, WRONG — the engine did not"
				   " confirm it\r\n");
			if (on) {
				unsigned unknown;

				kputs("UrMach x86-64:   ");
				kputdec(iommu_ids_passing(&unknown));
				kputs(" of 65536 ids pass through, each until its"
				      " device is claimed, and ");
				kputdec(unknown);
				kputs(unknown == 0
				      ? " of them are sent by nothing known (#610)\r\n"
				      : " of them are sent by nothing known, WRONG —"
					" a device that comes to send under one goes"
					" round its domain (#610)\r\n");
				pci_acs_turned_on();		/* #1181 */
				pci_windows_avoided();
			}

			/*
			 * #683: what a predecessor left translating, turned off
			 * before the root table was set (VT-d 5.20 §6.6); and,
			 * refused, whether an engine the enable reached still
			 * translates -- every one is to be off again, as AMD's
			 * enable leaves them.
			 */
			if (iommu_translation_found_on() != 0) {
				kputs("UrMach x86-64:   translation was on in ");
				kputdec(iommu_translation_found_on());
				kputs(" engine(s), left by whoever ran before:"
				      " turned off before its root table was set"
				      " (#683)\r\n");
			}
			if (!on && iommu_vendor() == IOMMU_INTEL) {
				unsigned left = iommu_engines_translating();

				kputs("UrMach x86-64:   refused: translation ");
				if (left != 0) {
					kputs("still ON in ");
					kputdec(left);
					kputs(" engine(s) — WRONG, engines this"
					      " kernel counts off (#683)\r\n");
				} else {
					kputs("off again in every engine the"
					      " enable reached (#683)\r\n");
				}
			}

			/*
			 * #611: and every AMD engine told to forget what a
			 * firmware's run left in its caches, right after
			 * IommuEn -- read off its ring, whose first command is
			 * the one the enable sent: INVALIDATE_IOMMU_ALL (08h)
			 * where the engine has IASup, else the long form, which
			 * starts with INVALIDATE_DEVTAB_ENTRY (02h) for 00:00.0.
			 */
			if (on && iommu_vendor() == IOMMU_AMD)
				for (unsigned i = 0; i < iommu_unit_count(); i++) {
					uint64_t first = iommu_amd_ring_slot(i, 0);

					kputs("UrMach x86-64:   unit ");
					kputdec(i);
					if (first >> 60 == 8)
						kputs(" was told to forget every"
						      " cache from before this"
						      " kernel: INVALIDATE_IOMMU_ALL,"
						      " its ring's first command"
						      " (#611)\r\n");
					else if (first == (2ULL << 60))
						kputs(" was told to forget every"
						      " cache from before this"
						      " kernel, entry by entry and"
						      " domain by domain: it has no"
						      " INVALIDATE_IOMMU_ALL (#611)\r\n");
					else
						kputs(" — WRONG, its ring's first"
						      " command is no invalidation:"
						      " caches from before this"
						      " kernel may live on (#611)\r\n");
				}

			/*
			 * #598: and how each intel engine is told to forget —
			 * through its queue once that is on, which is then the
			 * only way it may be told, or through two registers on
			 * an engine that has no queue.
			 *
			 * ⚠️ And the queue taken round its ring on the real
			 * engine: QUEUE_TRIP waits, one submission each, are
			 * more than its 256 slots.  The fabricated check asks
			 * the arithmetic; only an engine can say what its head
			 * reads after it wraps.  Counted, not assumed.
			 */
			if (on && iommu_vendor() == IOMMU_INTEL)
				for (unsigned i = 0; i < iommu_unit_count(); i++) {
					struct iommu_queue_counts c;
					uint64_t turns;
					unsigned back;

					kputs("UrMach x86-64:   unit ");
					kputdec(i);
					if (!iommu_queue_counts(i, &c)) {
						kputs(" forgets through its registers —"
						      " it has no invalidation queue\r\n");
						continue;
					}

					turns = c.turns;
					back = iommu_queue_exercise(i, QUEUE_TRIP);
					(void) iommu_queue_counts(i, &c);

					kputs(" forgets through its invalidation"
					      " queue: ");
					kputdec(back);
					kputs(" of ");
					kputdec(QUEUE_TRIP);
					kputs(" waits sent one by one came back, and"
					      " its ring went round ");
					kputdec((unsigned)(c.turns - turns));
					kputs(back == QUEUE_TRIP && c.turns > turns
					      ? " time(s)\r\n"
					      : " time(s) — WRONG, the queue did not"
						" carry them all round\r\n");
				}

			/*
			 * 🔴 AND THE FIRST QUESTION AFTER TURNING IT ON IS
			 * WHETHER ANYTHING WAS REFUSED (#432 stage 3d).  Under
			 * pass-through the answer must be NONE — every device
			 * reaches everything, so a fault here means an engine
			 * is translating by a description this kernel did not
			 * write.  The number is worth printing precisely
			 * because it is expected to be zero: it is the
			 * baseline the first real domain will be compared
			 * against, and a reporter first read on the day it
			 * matters is a reporter nobody trusts.
			 */
			if (on) {
				unsigned faults = iommu_fault_poll();

				kputs("UrMach x86-64:   ");
				kputdec(faults);
				kputs(" dma refusals recorded so far");
				if (iommu_fault_lost() != 0)
					kputs(" — and some may have gone "
					      "uncounted (see iommu_fault_lost)");
				kputs(faults == 0
				      ? " — which under pass-through is the"
					" only right answer\r\n"
				      : " — WRONG, UNDER PASS-THROUGH, so an engine is"
					" using a description this kernel did"
					" not write\r\n");
			}

			/*
			 * Whether a device could be confined, which is what a
			 * driver's DMA path asks, is said at the end, with its
			 * reason (iommu_state_said()).
			 */
		} else {
			/*
			 * #683: no engine is programmed here, and one a
			 * predecessor left translating -- pre-boot DMA
			 * protection does -- keeps every device translating
			 * through tables this kernel never read: turned off, as
			 * #659 turns off a remapping, and read back.  Before
			 * any device is programmed, the drivers coming later.
			 * Also where the tables could not be built, which
			 * leaves the engines to this branch.
			 */
			if (iommu_vendor() == IOMMU_INTEL) {
				unsigned left;

				iommu_turn_off_inherited_translation();
				left = iommu_engines_translating();
				if (!iommu_dma_wanted())
					kputs("UrMach x86-64:   taken back by iommu=:"
					      " translation ");
				else if (ok && iommu_translation_declined() != 0) {
					kputs("UrMach x86-64:   declined, ");
					kputs(iommu_translation_declined());
					kputs(": translation ");
				} else
					kputs("UrMach x86-64:   not run: translation ");
				if (left != 0) {
					kputs("still ON in ");
					kputdec(left);
					kputs(" engine(s) — WRONG, every device"
					      " translating by tables this kernel"
					      " did not write (#683)\r\n");
				} else if (iommu_translation_found_on() != 0) {
					kputs("was on in ");
					kputdec(iommu_translation_found_on());
					kputs(" engine(s), left by whoever ran"
					      " before: turned off, nothing here"
					      " programming them (#683)\r\n");
				} else {
					kputs("off in every engine, as found"
					      " (#683)\r\n");
				}
			}
		}

		/*
		 * #598 phase 4: interrupt remapping, after translation, so that
		 * a queue translation started is the one it uses.
		 * Every source is programmed after this point — the I/O
		 * APIC's pins, the HPET, each driver's MSI-X — so each one
		 * goes through an entry from its first message.  The
		 * controller was masked before it, and turning remapping on
		 * refuses, WRONG, if it was not or if a pin is routed already.
		 */
		if (iommu_interrupts_wanted()) {
			int was_on = iommu_translating();
			const struct acpi_ioapic *io = acpi_ioapic(0);
			uint16_t sid;

			remaps = iommu_enable_interrupt_remapping(&why, &asked);
			if (remaps != 0 && !was_on && iommu_translating())
				kputs("UrMach x86-64:   the engine is on to remap"
				      " interrupts, every device passing through —"
				      " amd-vi remaps only with it on\r\n");

			/* #659: only a firmware can leave one on; QEMU never does. */
			if (remaps != 0 && iommu_remapping_found_on() != 0) {
				kputs("UrMach x86-64:   remapping was already on in ");
				kputdec(iommu_remapping_found_on());
				kputs(" engine(s), left by whoever ran before:"
				      " turned off before this kernel's table was"
				      " given (#659)\r\n");
			}

			if (remaps == 0 && asked) {
				/*
				 * #677: and the engines as a refusal left them,
				 * read from their own registers.  One still on
				 * is one this kernel says is not: an AMD engine
				 * a refusal left with IommuEn set -- what
				 * #659's amd_engines_off() prevents -- goes on
				 * with the entries it cached before the
				 * undoing, which nothing invalidates while this
				 * kernel counts it off.  QEMU reads each entry
				 * afresh, so there the pins arrive all the same
				 * and only this says it.
				 */
				unsigned left = iommu_engines_remapping();

				if (left != 0) {
					kputs("UrMach x86-64:   refused, and ON in ");
					kputdec(left);
					kputs(" engine(s) all the same — WRONG,"
					      " remapping this kernel says is not on"
					      " (#677)\r\n");
				}
			} else if (remaps != 0) {
				for (unsigned i = 0; i < iommu_unit_count(); i++) {
					kputs("UrMach x86-64:   unit ");
					kputdec(i);
					if (!iommu_unit_remaps(i)) {
						kputs(" does not remap — WRONG\r\n");
						continue;
					}
					kputs(" remaps interrupts");
					/*
					 * #684: and what its CFIS read once IRE
					 * was set.  The line said "a message in
					 * the old format refused" from a bit read
					 * before IRE, and QEMU passes such a
					 * message whatever the bit says
					 * (vtd_interrupt_remap_msi()): what the
					 * engine was told is said, not what it
					 * does with it.
					 */
					if (iommu_unit_cfis(i) == 0)
						kputs(", CFIS read clear with IRE"
						      " set: a message in the old"
						      " format is to be refused"
						      " (#684)");
					else if (iommu_unit_cfis(i) == 1)
						kputs(", CFIS read SET with IRE set"
						      " — WRONG, a message in the old"
						      " format passes (#684)");
					kputs("\r\n");
				}
				/*
				 * #659: what the entries' destinations
				 * hold, which the local APIC's mode must
				 * match once lapic_choose_mode() switches.
				 */
				kputs("UrMach x86-64:   entries for ");
				if (iommu_remaps_x2apic())
					kputs(iommu_vendor() == IOMMU_AMD
					      ? "32-bit apic ids, XTEn and GAEn"
						" read back set: the local apic is"
						" planned for x2APIC mode (#659)\r\n"
					      : "32-bit apic ids, EIME read back"
						" set: the local apic is planned"
						" for x2APIC mode (#659)\r\n");
				else if (lapic_x2apic_planned())
					kputs("8-bit apic ids: the local apic is"
					      " planned for x2APIC mode, and an"
					      " engine cannot carry its ids"
					      " (#659)\r\n");
				else
					kputs("8-bit apic ids: the local apic"
					      " stays in xAPIC mode (#659)\r\n");
				if (io != 0 && iommu_ioapic_source(io->id, &sid)) {
					int amd = iommu_vendor() == IOMMU_AMD;

					kputs(amd ? "UrMach x86-64:   the i/o"
						    " apic's table belongs to "
						  : "UrMach x86-64:   the i/o"
						    " apic's entries accept only ");
					kputdec(sid >> 8);
					kputs(":");
					kputdec((sid >> 3) & 0x1F);
					kputs(".");
					kputdec(sid & 0x7);
					kputs(amd ? ", its deviceid in the ivrs, and"
						    " its entry n delivers vector n"
						    "\r\n"
						  : ", its source-id in the dmar"
						    "\r\n");
				}
			}
		}

		if (remaps == 0) {
			/*
			 * #659: with nothing remapped, whether iommu= took it
			 * back or no engine could (#619: that second kind of
			 * boot was not looked at), every pin and MSI-X slot
			 * below is sent in the old format, and an engine left
			 * remapping blocks that format when EIME is set or CFIS
			 * clear (VT-d 5.20 §5.1.4) -- the state a firmware that
			 * hands over in x2APIC mode leaves, having turned
			 * remapping on with EIME first (SDM 13.12.7).  Turned
			 * off, then read from the engines' status, not from
			 * this kernel.
			 *
			 * #677: and an AMD engine a predecessor left on, which
			 * would remap them through a device table nobody here
			 * wrote.  This branch was Intel's alone, so the AMD
			 * half of #677 was written and never reached.
			 */
			unsigned on, required = 0;

			/*
			 * #684: an Intel engine that reports IRREQ blocks every
			 * interrupt request while its remapping is off (VT-d
			 * 5.20 §5.1.4: "If Interrupt Remapping Required is
			 * reported as Set (ECAP_REG.IRREQ=1), the interrupt
			 * request is blocked"), and every pin and slot below
			 * is routed in the old format: said, WRONG, before the
			 * first pin is.  The listing above said the engine
			 * "blocks every interrupt until it remaps", and then
			 * nothing acted on it.
			 */
			for (unsigned i = 0; i < iommu_unit_count(); i++)
				if (iommu_unit(i)->interrupt.required)
					required++;

			iommu_turn_off_inherited_remapping();
			on = iommu_engines_remapping();
			kputs("UrMach x86-64:   no interrupt is remapped:"
			      " the engines' remapping ");
			if (on != 0) {
				kputs("still ON in ");
				kputdec(on);
				kputs(" engine(s) — WRONG, a message in the old"
				      " format may be refused (#659)\r\n");
			} else if (required != 0) {
				kputs("off, and required by ");
				kputdec(required);
				kputs(" engine(s), which block every interrupt"
				      " until it is on — WRONG, every pin and"
				      " slot below is sent in the old format"
				      " (#684)\r\n");
			} else if (iommu_remapping_found_on() != 0) {
				kputs("was on in ");
				kputdec(iommu_remapping_found_on());
				kputs(" engine(s), left by whoever ran before:"
				      " turned off, the old format being what"
				      " every pin and slot here is sent in"
				      " (#659)\r\n");
			} else {
				kputs("off in every engine, as found (#659)\r\n");
			}
		}
	}

	/*
	 * And the sentence at the top, now that it can be said with evidence.
	 */
	if (answered != units || units == 0 || !iommu_walk_exact())
		/* not judged here (#839) */
		kputs("UrMach x86-64:   this machine could enforce driver"
		      " isolation ONLY IN PART — see the lines above\r\n");
	iommu_state_said(remaps, asked, why);
}

/*
 * A claimed message-signalled vector, and what a processor can prove about one
 * without a device (#457, corrected under KVM by #432).
 *
 * 🔴 A PROCESSOR CANNOT RING ITS OWN DOORBELL, AND THIS TEST USED TO.
 *
 * It asked msi_claim_vector() for the address and the value a device would be
 * programmed to write, and then wrote them itself — on the argument that the
 * local APIC answers a physical address and does not care who put the bytes on
 * the bus.  That argument is wrong, and the reason is worth more than the test
 * was: 0xFEE00000 is BOTH the region the interrupt fabric decodes as messages
 * AND the page the local APIC keeps its own registers in.  Which one a write
 * lands on depends on where it came from.  A device's transaction arrives from
 * the bus and is a message; a processor's store to its own APIC page is a
 * register access, and the register at offset zero is the read-only APIC id.
 *
 * So the store was dropped, and this reported an interrupt anyway — because
 * QEMU under TCG accepts it as a message.  Under KVM, whose local APIC is the
 * host kernel's, it does not, and the same boot showed both halves in three
 * lines: the processor's store ran the handler 0 times, and the 82574L's own
 * write to the address this kernel put in its table ran it twice.
 *
 * ⚠️ THAT IS THE FINDING, AND IT OUTLIVES THE FIX.  Every MSI result this port
 * has recorded before now was TCG, and one of them was measuring the emulator.
 * 🔑 A device raising an interrupt and a processor pretending to be one are not
 * the same experiment, and only one of them was ever a claim about hardware.
 *
 * What is left here is what a processor genuinely can establish about a
 * claimed slot, and it is in two parts that are kept apart:
 *
 *	the ENCODING — that the address and value handed out are the ones a
 *	device must be given, checked against the APIC base ACPI reported and
 *	the id the APIC reports for itself.  Two sources, neither of them the
 *	arithmetic being checked.
 *
 *	the VECTOR — that it is installed, reaches the handler with its slot
 *	number, and is held by SPL_DEVICE.  Raised with a self-IPI, which is
 *	how a processor raises a vector on real hardware and works on one
 *	processor.
 *
 * ⚠️ And the third part is NOT here and cannot be: that a write to that address
 * becomes an interrupt is a claim only a device can make, and msix_table_selftest()
 * below is where it is made.  On a board with no MSI-X device it goes unmade,
 * which that test says out loud rather than passing quietly.
 */
static volatile uint64_t	msi_hits;
static volatile int		msi_slot_seen;

static void msi_handler(int slot)
{
	msi_hits++;
	msi_slot_seen = slot;
}

static void msi_selftest(void)
{
	unsigned int		slot = 0, data = 0;
	unsigned long long	addr = 0, expect;
	uint64_t		held, deferred_before;
	int			had_interrupts;
	spl_t			old;

	if (!msi_claim_vector(msi_handler, &slot, &addr, &data)) {
		kputs("UrMach x86-64: no message-signalled interrupt to claim"
		      " — WRONG\r\n");
		return;
	}

	/*
	 * The encoding, against two things that are not this arithmetic: the
	 * APIC base the firmware reported through ACPI, and the id the local
	 * APIC gives for itself.  A message reaches a processor by naming it in
	 * bits 19:12 of the address, so an encoder that got the base right and
	 * the id wrong would aim every device at processor zero -- which on a
	 * uniprocessor is indistinguishable from working.
	 */
	expect = acpi_lapic_base() | ((unsigned long long)lapic_id() << 12);

	kputs("UrMach x86-64: slot ");
	kputdec(slot);
	kputs(" answers address ");
	kputhex64(addr);
	kputs(" value ");
	kputhex64(data);
	kputs(addr == expect && data >= 0x50u && data <= 0x5Fu
	      ? " — this apic's own address, and a vector in the message"
		" class\r\n"
	      : " — WRONG, not the address a device must be given\r\n");

	msi_hits = 0;
	msi_slot_seen = -1;
	had_interrupts = interrupts_enabled();
	interrupts_enable();

	/*
	 * The vector, raised the way a processor raises one.  ⚠️ NOT by storing
	 * to the message address: see the note above -- that store lands on
	 * this processor's own APIC registers, and the only reason it ever
	 * looked like an interrupt is that TCG let it.
	 */
	lapic_send_self((uint8_t)data);

	for (unsigned spin = 0; spin < 1000000u && msi_hits == 0; spin++)
		cpu_pause();

	kputs("UrMach x86-64: raising it ran the handler ");
	kputdec((unsigned)msi_hits);
	kputs(" time, which saw slot ");
	kputdec((unsigned)msi_slot_seen);
	kputs(msi_hits == 1 && msi_slot_seen == (int)slot
	      ? " — the claimed vector reaches the claimed slot\r\n"
	      : " — WRONG, the vector and the slot do not match\r\n");

	/*
	 * And it obeys the priority level, which on this machine is not a
	 * separate claim: the vector's class IS its priority, so an MSI at
	 * class five is held by SPL_DEVICE exactly as a pinned line at class
	 * four is.  ⚠️ Worth asking rather than deducing, because SPL_DEVICE
	 * was FOUR until #457 and four would have let these through -- a level
	 * named for devices that stopped one kind and not the other.
	 *
	 * ⚠️ The count is reset first so that "ran while held" is a count and
	 * not a difference.  It used to be `before - 1', which on the boot
	 * where the first delivery failed printed 4294967295 -- an unsigned
	 * subtraction going the wrong way, in the line whose job was to report
	 * the failure.
	 */
	msi_hits = 0;
	deferred_before = spl_deferred_count();
	old = splx(SPL_DEVICE);
	lapic_send_self((uint8_t)data);
	for (unsigned spin = 0; spin < 1000000u; spin++)
		cpu_pause();
	held = msi_hits;
	splx(old);

	kputs("UrMach x86-64: at the device level it was deferred ");
	kputdec((unsigned)(spl_deferred_count() - deferred_before));
	kputs(" time, ran ");
	kputdec((unsigned)held);
	kputs(" while held and ");
	kputdec((unsigned)(msi_hits - held));
	kputs(" on lowering");
	kputs(spl_deferred_count() - deferred_before == 1
	      && held == 0 && msi_hits == 1
	      ? " — SPL_DEVICE covers the messages too, which is why it is"
		" five\r\n"
	      : " — WRONG, the device level does not hold a message\r\n");

	if (!had_interrupts)
		interrupts_disable();
	device_md_msi_unregister(slot);

	/*
	 * And a message after the slot is given back (#598).  A device can have
	 * one on its way when its driver lets go -- the card in irq_claim_test's
	 * [12] did, under KVM -- and msi_release_vector() promises it is
	 * acknowledged and lost.  It used to take the vector away instead, and
	 * an unclaimed vector halts the machine.  So the released vector is
	 * raised once more, the way the first was.
	 */
	{
		uint64_t	before = msi_hits;

		had_interrupts = interrupts_enabled();
		interrupts_enable();
		lapic_send_self((uint8_t)data);
		for (unsigned spin = 0; spin < 1000000u; spin++)
			cpu_pause();
		if (!had_interrupts)
			interrupts_disable();

		kputs("UrMach x86-64: a message after slot ");
		kputdec(slot);
		kputs(" was given back ran its handler ");
		kputdec((unsigned)(msi_hits - before));
		kputs(msi_hits == before
		      ? " times — acknowledged and lost, not a halt\r\n"
		      : " times — WRONG, a slot given back still runs its"
			" handler\r\n");
	}
}

/*
 * A real device's MSI-X table, programmed from this side (#457).
 *
 * The test above proved the vector, the encoding and the delivery, and said
 * plainly that it proved nothing about a device's table.  This is that second
 * claim, and it is a different one: finding the table means decoding a base
 * address register, following a three-bit BAR index and an offset, and
 * mapping the result — and every one of those can be wrong in a way that
 * lands the store on real memory and reports success.
 *
 * 🔑 So the entry is READ BACK out of the device's own table.  A store that
 * went somewhere is not a table that was written, and the only thing that can
 * tell them apart is the device answering with what it was given.
 *
 * ⚠️ q35 only, and not as a limitation: the default board is an i440FX and
 * MSI-X is a 2009 property.  The board that has none must say so rather than
 * report a test that did not run as one that passed.
 *
 * ⚠️ THIS BOOT SPENDS THREE OF SIXTEEN MSI SLOTS, one here, one in the test
 * above and one in irq_reach_selftest() (#659), and never gets them back.
 * That is not a leak but the rule in
 * device_md_msi_unregister(): a slot is spent because this side cannot know
 * whether some device is still programmed to write to it.  Here it CAN know,
 * because the disarm below is what makes it so -- and the interface has no way
 * to be told.  Naming the cost rather than absorbing it: the day a machine
 * wants all sixteen, reclaiming one honestly means the kernel owning the
 * device's table, which is where #457 is going anyway.
 */
static volatile uint32_t	*msix_card_regs;	/* #659: an 82574L's */
static unsigned			 msix_card_dev;		/* ... at 00:dev.0  */

static void msix_table_selftest(void)
{
	struct pci_msix		m;
	unsigned int		slot = 0, data = 0;
	unsigned long long	addr = 0;
	uint64_t		back_addr = 0;
	uint32_t		back_data = 0, back_ctl = 0;
	uint16_t		control;
	unsigned		found = 0, dev, nic = 0;
	uint32_t		id_of_msix_device = 0;
	uint64_t		msix_regs_base = 0;

	/* Whichever device on bus 0 has one; which device it is belongs to
	 * the machine, and only that some device does belongs to us. */
	for (dev = 0; dev < 32 && !found; dev++)
		if (pci_cfg_find_cap(0, 0, (uint8_t)dev, 0, PCI_CAP_ID_MSIX)) {
			nic = dev;
			found = 1;
		}

	if (!found) {
		kputs("UrMach x86-64: no device on this board offers MSI-X"
		      " — nothing to program, which is what a 1996 chipset"
		      " should say\r\n");
		return;
	}

	id_of_msix_device = pci_cfg_read(0, 0, (uint8_t)nic, 0, PCI_VENDOR_ID);

	/*
	 * BAR 0 is where this family keeps its registers.  Read raw and
	 * decoded, because a base address register is not an address until it
	 * has been (#427).
	 */
	{
		uint32_t		slots[PCI_NUM_BAR_SLOTS];
		struct pci_bar_region	r[PCI_NUM_BAR_SLOTS];
		unsigned int		n, i;

		for (i = 0; i < PCI_NUM_BAR_SLOTS; i++)
			slots[i] = pci_cfg_read(0, 0, (uint8_t)nic, 0,
						PCI_BAR(i));
		n = pci_bars_decode(slots, PCI_NUM_BAR_SLOTS, r,
				    PCI_NUM_BAR_SLOTS);
		for (i = 0; i < n; i++)
			if (r[i].slot == 0 && !(r[i].flags & PCI_REGION_IO))
				msix_regs_base = r[i].base;
	}

	/*
	 * 🔑 KEEPS WRONG (#563).  `nic' was not assumed: it is a device this
	 * very function found by SCANNING for the MSI-X capability, and the
	 * board that offers none is already skipped cleanly above.  So a probe
	 * that cannot find the table on a device whose capability was just read
	 * is the probe, not the board.  The same goes for the two
	 * msi_claim_vector() refusals nearby: the vector pool is this kernel's
	 * own resource, fresh at boot, and running out of it at this point
	 * would be a leak rather than a machine.
	 */
	if (!pci_msix_probe(0, 0, (uint8_t)nic, 0, &m)) {
		kputs("UrMach x86-64: the MSI-X table could not be found"
		      " — WRONG\r\n");
		return;
	}

	/*
	 * #598's C11: the same table probed again is the same mapping.  The
	 * device region gives nothing back, so a probe that mapped each time
	 * would run a driver registering in a loop out of it.
	 */
	{
		struct pci_msix again;
		int same = pci_msix_probe(0, 0, (uint8_t)nic, 0, &again)
			   && again.table == m.table;

		kputs(same ? "UrMach x86-64: its MSI-X table probed twice and"
			     " mapped once — the device region spent on it"
			     " once\r\n"
			   : "UrMach x86-64: its MSI-X table probed twice — WRONG,"
			     " mapped twice, and the device region gives nothing"
			     " back\r\n");
	}

	if (!msi_claim_vector(msi_handler, &slot, &addr, &data)) {
		kputs("UrMach x86-64: no message-signalled slot left to give"
		      " the device — WRONG\r\n");
		return;
	}

	/*
	 * #598: through the slot's remapping entry when interrupts are
	 * remapped, as every programmer of a device must (<cpu/pci_msix.h>).
	 * This test armed the old format without asking, and QEMU's
	 * intel-iommu let it through only because it refuses nothing in that
	 * format.
	 */
	if (!msi_remap_vector(slot, 0, nic, 0, &addr, &data)) {
		kputs("UrMach x86-64: the slot could not be given a remapping"
		      " entry — WRONG\r\n");
		device_md_msi_unregister(slot);
		return;
	}

	pci_msix_arm(&m, 0, addr, data);
	pci_msix_read(&m, 0, &back_addr, &back_data, &back_ctl);
	pci_msix_enable(&m);

	control = pci_cfg_read16(0, 0, (uint8_t)nic, 0,
				 (uint16_t)(m.cap + PCI_MSIX_CONTROL));

	kputs("UrMach x86-64: 00:");
	kputdec(nic);
	kputs(".0 has a ");
	kputdec(m.vectors);
	kputs("-entry table, and entry 0 reads back address ");
	kputhex64(back_addr);
	kputs(" value ");
	kputhex64(back_data);
	kputs(back_addr == addr && back_data == data
	      && (back_ctl & PCI_MSIX_ENTRY_MASKED) == 0
	      ? " — the device holds what the kernel gave it, unmasked\r\n"
	      : " — WRONG, the write did not reach the table\r\n");

	kputs("UrMach x86-64: its control word is now ");
	kputhex64(control);
	kputs((control & PCI_MSIX_CTL_ENABLE)
	      && !(control & PCI_MSIX_CTL_FUNC_MASK)
	      ? " — enabled and not function-masked, so the entry is the only"
		" thing still deciding\r\n"
	      : " — WRONG, the device will not use the table it was given\r\n");

	/*
	 * ── And now the device raises it ──────────────────────────────────
	 *
	 * 🔑 The third claim, and the one the other two cannot make: that the
	 * DEVICE writes the address it was given.  Everything so far was this
	 * side writing — the message test wrote the doorbell itself and the
	 * table test read back its own store.  Neither shows a device using
	 * the table.
	 *
	 * ⚠️ Register offsets are the 82574L's and this is gated on its vendor
	 * id, because they are numbers out of one device's datasheet and not a
	 * standard.  A board that puts a different card here must say it does
	 * not know how to ring that card's bell rather than write 0x00E4 on
	 * something else and call the silence a result.
	 *
	 *   IVAR  0x00E4  which MSI-X vector each cause uses, with a valid bit
	 *                 per cause.  All of them to entry 0, because entry 0
	 *                 is the one that was armed.
	 *   IMS   0x00D0  the causes allowed to interrupt
	 *   ICS   0x00C8  raise a cause, which is what makes this a test and
	 *                 not a wait for a packet nobody is sending
	 */
	if (id_of_msix_device == 0x10D38086u) {
		volatile uint32_t	*regs;
		uint64_t		before = msi_hits;

		/* #612: the device region is a bump that never gives back,
		 * and it is not the VM's range: this mapping stays, as every
		 * driver's does. */
		regs = (volatile uint32_t *)(uintptr_t)
		       pmap_map_device(msix_regs_base, 0x20000);
		if (regs == 0) {
			kputs("UrMach x86-64: the card's registers could not be"
			      " mapped — WRONG\r\n");
			device_md_msi_unregister(slot);
			return;
		}
		msix_card_regs = regs;		/* #659: rung again later */
		msix_card_dev = nic;

		regs[0x00E4 / 4] = 0x00080808u;	/* every cause -> entry 0  */
		regs[0x00D0 / 4] = 0x01000004u;	/* link change, and Other  */
		(void) regs[0x00C0 / 4];	/* ICR reads clear         */

		regs[0x00C8 / 4] = 0x00000004u;	/* ring it                 */

		for (unsigned spin = 0; spin < 5000000u
		     && msi_hits == before; spin++)
			cpu_pause();

		/*
		 * ⚠️ At least one, not exactly one.  A cause the card raises
		 * may bring others with it, and how many times a device
		 * interrupts is the device's business; that it interrupted at
		 * all, on the slot this kernel gave it, is the claim.
		 *
		 * 🔑 And the SLOT is what makes it that claim.  The message
		 * test above rang slot 16 by writing the doorbell itself; this
		 * is slot 17, and the only thing on the machine that knows the
		 * number 17 is the table entry the kernel wrote.
		 */
		kputs("UrMach x86-64: the card was asked to raise a link"
		      " change, and slot ");
		kputdec((unsigned)msi_slot_seen);
		kputs(" ran ");
		kputdec((unsigned)(msi_hits - before));
		kputs(" times");
		kputs(msi_hits - before >= 1 && msi_slot_seen == (int)slot
		      /* not judged here (#839) */
		      ? " — a DEVICE wrote the address the kernel put in its"
			" table, and it arrived as an interrupt\r\n"
		      : " — WRONG, the table is programmed and the device does"
			" not use it\r\n");

		regs[0x00D8 / 4] = 0xFFFFFFFFu;	/* IMC: and be quiet again */
	} else {
		kputs("UrMach x86-64: the MSI-X device here is not an 82574L,"
		      " so there is no bell this test knows how to ring"
		      " — the table is programmed and unproven\r\n");
	}

	/*
	 * 🔴 DISARM BEFORE RELEASING, and in this order.
	 *
	 * device_md_msi_unregister() takes the handler away and can do nothing
	 * else: it does not know which device was programmed with the address.
	 * A card left armed at a vector with no handler raises an interrupt
	 * nobody claims -- and an unclaimed vector falls through
	 * trap_dispatch() into the fault machinery and halts the machine.
	 *
	 * ⚠️ The IMC write above is NOT this.  That masks the causes in the
	 * card's own registers, which is a bit the next thing to touch that
	 * card may set again -- and hal_server now scans this bus.  This is a
	 * bit in the table the kernel owns, and it stops the write at source.
	 */
	pci_msix_disarm(&m, 0);
	{
		/*
		 * #684: what the forget answered against the entry read back
		 * from the table -- they have to agree, and a forget whose
		 * failure was dropped says gone of an entry still live.
		 */
		int forgot = msi_unremap_vector(slot, 0, nic, 0);
		int live = msi_entry_live(slot, 0, nic, 0);

		if (forgot && live)
			kputs("UrMach x86-64: the 82574L's slot's remapping"
			      " entry is still live, and its forget said it was"
			      " gone — WRONG (#684)\r\n");
		else if (!forgot)
			kputs(live ? "UrMach x86-64: the 82574L's slot's"
				     " remapping entry could not be forgotten,"
				     " and it is still live — WRONG (#684)\r\n"
				   : "UrMach x86-64: the 82574L's slot's"
				     " remapping entry is gone, and its forget"
				     " said it failed — WRONG (#684)\r\n");
	}
	device_md_msi_unregister(slot);
}

/*
 * ── #977: a plain MSI, given and rung ─────────────────────────────────
 *
 * The capability without a table, which device_md_msi_register() gives a
 * function that has no MSI-X.  Asked through it, as a driver's registration
 * is, of QEMU's educational device: run-x86_64.sh's --edu, vendor 1234h and
 * device 11e8h, docs/specs/edu.rst in QEMU 11.1.2.  It has MSI with one
 * message and no MSI-X table, and raises an interrupt when its register 60h
 * is written: the value is in its status, 24h, until it is written to 64h.
 * Nothing else here can be asked for a message without a table, so a board
 * without it says so.
 *
 * Three claims, as the test above makes them for a table: the function holds
 * the message, enabled and one; the device writes it, and the slot it was
 * given runs; and once given back it is disabled, read back from the device.
 *
 * ⚠️ It spends a fourth message-signalled slot on a board that has the
 * device, for the reason msi_release_vector() gives.
 */
#define	EDU_ID			0x11E81234u	/* device 11e8h, vendor 1234h */
#define	EDU_INTR_STATUS		0x24
#define	EDU_INTR_RAISE		0x60
#define	EDU_INTR_ACK		0x64
#define	EDU_INTR_VALUE		0x977u

static void msi_plain_selftest(void)
{
	struct pci_msix		table;
	struct pci_msi		p;
	unsigned int		slot = 0;
	unsigned		dev, edu = 0, found = 0;
	uint64_t		back_addr = 0, regs_base = 0, before;
	uint32_t		back_data = 0, status;
	uint16_t		control = 0;
	volatile uint32_t	*regs;

	for (dev = 0; dev < 32 && !found; dev++)
		if (pci_cfg_read(0, 0, (uint8_t)dev, 0, PCI_VENDOR_ID)
		    == EDU_ID) {
			edu = dev;
			found = 1;
		}
	if (!found) {
		kputs("UrMach x86-64: plain MSI: no edu device on this board,"
		      " so no device here can be asked for a message without"
		      " a table (#977)\r\n");
		return;
	}

	kputs("UrMach x86-64: plain MSI: the edu device at 00:");
	kputdec(edu);
	kputs(".0");
	if (pci_msix_probe(0, 0, (uint8_t)edu, 0, &table)) {
		kputs(" has an MSI-X table, which this test of a message"
		      " without one cannot use — WRONG\r\n");
		return;
	}
	if (!pci_msi_probe(0, 0, (uint8_t)edu, 0, &p)) {
		kputs(" has no MSI capability — WRONG\r\n");
		return;
	}

	/* BAR 0, its registers, decoded: a slot is not a region (#427). */
	{
		uint32_t		slots[PCI_NUM_BAR_SLOTS];
		struct pci_bar_region	r[PCI_NUM_BAR_SLOTS];
		unsigned int		n, i;

		for (i = 0; i < PCI_NUM_BAR_SLOTS; i++)
			slots[i] = pci_cfg_read(0, 0, (uint8_t)edu, 0,
						PCI_BAR(i));
		n = pci_bars_decode(slots, PCI_NUM_BAR_SLOTS, r,
				    PCI_NUM_BAR_SLOTS);
		for (i = 0; i < n; i++)
			if (r[i].slot == 0 && !(r[i].flags & PCI_REGION_IO))
				regs_base = r[i].base;
	}
	regs = regs_base == 0 ? 0 : (volatile uint32_t *)(uintptr_t)
				    pmap_map_device(regs_base, 0x1000);
	if (regs == 0) {
		kputs(" has registers that could not be mapped — WRONG\r\n");
		return;
	}

	if (device_md_msi_register(0, edu, 0, 0, msi_handler, &slot) !=
	    KERN_SUCCESS) {
		kputs(" was given no slot by device_md_msi_register() — WRONG,"
		      " a function with MSI and no table got no message\r\n");
		return;
	}

	pci_msi_read(&p, &back_addr, &back_data, &control);
	kputs(" was given slot ");
	kputdec(slot);
	kputs(", and its capability reads back address ");
	kputhex64(back_addr);
	kputs(" data ");
	kputhex64(back_data);
	kputs(" control ");
	kputhex64(control);
	kputs((control & PCI_MSI_CTL_ENABLE) && !(control & PCI_MSI_CTL_MME)
	      && (back_addr >> 20) == 0xFEEu
	      ? " — enabled, one message, at the local APICs' address\r\n"
	      : " — WRONG, the device will not send a message to the"
		" processors\r\n");

	/*
	 * And now the device sends it.  At least once, as the test above says
	 * of a table, and on the slot device_md_msi_register() gave: nothing
	 * else on the machine knows that number but the message it wrote.
	 */
	before = msi_hits;
	regs[EDU_INTR_RAISE / 4] = EDU_INTR_VALUE;
	for (unsigned spin = 0; spin < 5000000u && msi_hits == before; spin++)
		cpu_pause();
	status = regs[EDU_INTR_STATUS / 4];
	regs[EDU_INTR_ACK / 4] = status;	/* and lower it */

	kputs("UrMach x86-64: plain MSI: edu was asked to raise ");
	kputhex64(EDU_INTR_VALUE);
	kputs(", its status read ");
	kputhex64(status);
	kputs(", and slot ");
	kputdec((unsigned)msi_slot_seen);
	kputs(" ran ");
	kputdec((unsigned)(msi_hits - before));
	kputs(" times");
	kputs(msi_hits - before >= 1 && msi_slot_seen == (int)slot
	      && (status & EDU_INTR_VALUE) == EDU_INTR_VALUE
	      ? " — a device wrote the message the kernel put in its"
		" capability, and it arrived as an interrupt\r\n"
	      : " — WRONG, the capability is written and the device's message"
		" did not arrive on its slot\r\n");

	/*
	 * The function has one message, so a second registration is refused
	 * rather than given another vector over the first -- whose driver
	 * would wait on a slot the device no longer writes.
	 */
	{
		unsigned int second = 0;

		if (device_md_msi_register(0, edu, 0, 0, msi_handler,
					   &second) == KERN_SUCCESS) {
			kputs("UrMach x86-64: plain MSI: asked again, the same"
			      " function was given a second slot, ");
			kputdec(second);
			kputs(" — WRONG, its one message pointed at another"
			      " vector over the first\r\n");
			device_md_msi_unregister(second);
		} else {
			kputs("UrMach x86-64: plain MSI: asked again, the same"
			      " function was refused a second slot — its one"
			      " message is the first slot's\r\n");
		}
	}

	device_md_msi_unregister(slot);
	pci_msi_read(&p, 0, 0, &control);
	kputs("UrMach x86-64: plain MSI: given back, its control word reads ");
	kputhex64(control);
	kputs(!(control & PCI_MSI_CTL_ENABLE)
	      ? " — disabled, so the device can no longer send it\r\n"
	      : " — WRONG, given back and still enabled\r\n");
}

/* #598's C12: a handler for the line the range question claims. */
static void c12_irq(int irq)
{
	(void)irq;
}

static void ioapic_selftest(void)
{
	uint32_t gsi = acpi_irq_to_gsi(0);
	uint16_t flags = acpi_irq_flags(0);
	uint64_t while_masked, after_routing;
	int routed;			/* #684 */
	int had_interrupts;

	if (!ioapic_present()) {
		/*
		 * 🔑 WHICH OF THE TWO SILENCES (#563).
		 *
		 * ioapic_init(), which ran before iommu_selftest() (#598), has
		 * exactly ONE way to fail: acpi_ioapic(0) yielded nothing, which
		 * is the MADT saying this machine has no I/O APIC.  It does not
		 * fail for a mapping that went wrong or a version register that
		 * read back oddly -- there is one `return 0' in it.
		 *
		 * So the only question left is whether the table was READ at all,
		 * and the same walk answers it: the processor census comes from
		 * there too (#438, #432).  A parse that found processors and no I/O
		 * APIC describes a board; one that found neither did not happen,
		 * and keeps the word for a defect.  Two halves of one table, and
		 * they have to agree.
		 */
		if (acpi_cpu_count() > 0)
			kputs("UrMach x86-64: NOT ASKED, the firmware describes"
			      " no I/O APIC to route through\r\n");
		else
			kputs("UrMach x86-64: no I/O APIC to route through and"
			      " no processor either, so the MADT was never"
			      " read — WRONG\r\n");
		return;
	}

	kputs("UrMach x86-64: I/O APIC ");
	kputdec(ioapic_id());
	kputs(", version ");
	kputhex64(ioapic_version());
	kputs(", ");
	kputdec(ioapic_pin_count());
	kputs(" pins, all masked");
	kputs(ioapic_pin_count() >= 16 && ioapic_is_masked(gsi)
	      ? " — the firmware's routing is off\r\n"
	      : " — WRONG, the controller is not in a known state\r\n");

	/*
	 * #598's C12: a claim below the controller's first pin is refused
	 * rather than routed into redir_reg()'s panic, as on a board whose
	 * first I/O APIC starts at GSI 24.  The first pin is moved there for
	 * the question and put back.  ISA 4 is claimed and given back at the
	 * real base first, so that the refusal below is the range's and not a
	 * line that could not be had at all.
	 */
	{
		int at_base, below;
		uint32_t was;

		at_base = device_md_irq_register(4, c12_irq);
		if (at_base)
			device_md_irq_unregister(4);
		was = ioapic_set_first_gsi(24);
		below = device_md_irq_register(4, c12_irq);
		(void) ioapic_set_first_gsi(was);
		if (below)
			device_md_irq_unregister(4);

		kputs(at_base && !below
		      ? "UrMach x86-64: ISA 4 claimed at this board's first pin,"
			" and refused with the first pin moved to GSI 24 — the"
			" controller's range decides, not its pin count\r\n"
		      : at_base
		      ? "UrMach x86-64: ISA 4 claimed with the first pin moved"
			" to GSI 24 — WRONG, a pin below the controller's range"
			" was routed\r\n"
		      : "UrMach x86-64: ISA 4 could not be claimed at this"
			" board's first pin — WRONG, so a refusal below it says"
			" nothing\r\n");
	}

	/*
	 * #598's C16: an APIC id past eight bits is refused by a redirection
	 * entry and by a message address, not cut to its low byte -- and 255,
	 * which fits them and is their broadcast (LAPIC_XAPIC_ID_MAX, #659).
	 * Asked of the arithmetic: these are the old format's words, which
	 * cannot carry more, and an x2APIC id is reached through a remapping
	 * entry for 32-bit ids instead (#659, irq_reach_selftest() below).
	 */
	{
		uint32_t high = 0;
		unsigned long long address = 0;
		unsigned ok = 0;

		ok += ioapic_rte_destination(3, &high) && high == 0x03000000u;
		ok += ioapic_rte_destination(254, &high) && high == 0xFE000000u;
		ok += !ioapic_rte_destination(255, &high);
		ok += !ioapic_rte_destination(256, &high);
		ok += msi_destination(3, &address) && address == 0xFEE03000ULL;
		ok += msi_destination(254, &address) && address == 0xFEEFE000ULL;
		ok += !msi_destination(255, &address);
		ok += !msi_destination(256, &address);
		kputs("UrMach x86-64: apic ids 255 and above refused by a"
		      " redirection entry and a message address, not sent to all"
		      " or cut to the low byte: ");
		kputdec(ok);
		kputs(ok == 8 ? " of 8\r\n"
			      : " of 8 — WRONG, it would reach every processor"
				" or the one that has its low byte\r\n");
	}

	/*
	 * #659: and the command register, which C16 did not look at -- in
	 * xAPIC mode an INIT for processor 256 went to processor 0, and one
	 * for 255 would have gone to every processor.  In x2APIC mode both
	 * are processors like any other.
	 */
	{
		uint32_t high = 0;
		unsigned ok = 0;

		ok += lapic_icr_destination(3, 0, &high) && high == 0x03000000u;
		ok += lapic_icr_destination(254, 0, &high) && high == 0xFE000000u;
		ok += !lapic_icr_destination(255, 0, &high);
		ok += !lapic_icr_destination(256, 0, &high);
		ok += lapic_icr_destination(255, 1, &high) && high == 255u;
		ok += lapic_icr_destination(256, 1, &high) && high == 256u;
		kputs("UrMach x86-64: apic ids 255 and above refused by the"
		      " command register in xAPIC mode, not sent to all or cut to"
		      " the low byte, and carried whole in x2APIC mode: ");
		kputdec(ok);
		kputs(ok == 6 ? " of 6 (#659)\r\n"
			      : " of 6 — WRONG, an interrupt for it would reach"
				" every processor or the one that has its low byte"
				" (#659)\r\n");
	}

	trap_set_handler(IOAPIC_ISA_VECTOR_BASE, device_irq);
	device_irqs = 0;

	had_interrupts = interrupts_enabled();
	interrupts_enable();

	/*
	 * The device runs first, with the pin still shut. Anything counted
	 * here came from somewhere this test does not control.
	 */
	if (!pit_periodic_start(IRQ0_TEST_HZ)) {
		kputs("UrMach x86-64: the 8254 refused the requested rate — WRONG\r\n");
		return;
	}

	pit_delay_us(20000);
	while_masked = device_irqs;

	/* And now the one pin, at this processor. */
	routed = ioapic_route(gsi, IOAPIC_ISA_VECTOR_BASE, lapic_id(), flags);

	pit_delay_us(20000);
	after_routing = device_irqs - while_masked;

	ioapic_mask(gsi);
	pit_periodic_stop();
	if (!had_interrupts)
		interrupts_disable();

	/*
	 * And give the vector back.  A test that leaves a handler installed
	 * has changed the machine every later test runs on, and this one is
	 * followed by the test that claims the same line properly.
	 */
	trap_set_handler(IOAPIC_ISA_VECTOR_BASE, 0);

	if (pit_not_asked("irq 0 delivered only through its pin, the 8254"
			  " its source"))
		return;

	/* #684: a pin whose remapping entry was refused is not routed. */
	if (!routed) {
		kputs("UrMach x86-64: irq 0 on pin ");
		kputdec((unsigned)gsi);
		kputs(" could not be routed, its remapping entry refused —"
		      " WRONG, the pin left masked (#684)\r\n");
		return;
	}

	kputs("UrMach x86-64: irq 0 on pin ");
	kputdec((unsigned)gsi);
	kputs(" delivered ");
	kputdec((unsigned)while_masked);
	kputs(" while masked and ");
	kputdec((unsigned)after_routing);
	kputs(" once routed to vector 0x40");
	kputs(while_masked == 0 && after_routing > 0
	      ? " — a device interrupt arrives, and only through the pin\r\n"
	      : " — WRONG, the routing is not what delivered it\r\n");
}

/*
 * A level-triggered line, rung and quieted again and again (#598 point 3).
 *
 * ioapic_selftest() above routes IRQ 0, which is edge.  A LEVEL line is held
 * by the I/O APIC after it is sent -- Remote IRR -- until the processor's EOI
 * comes back carrying a vector equal to the redirection entry's.  That
 * comparison is what interrupt remapping can break.  On AMD the entry's
 * vector field is also its INDEX into the I/O APIC's own table, so the vector
 * the table delivers must equal the index -- this kernel makes entry n
 * deliver vector n -- or the EOI never matches, Remote IRR never clears, and
 * the line is silent after its first interrupt.  Intel says the same in its
 * own terms: a level pin's redirection entry and remapping entry name one
 * vector (Rev 5.20 §5.1.5.1).
 *
 * The network card is the level source.  With MSI-X off, an 82574L or an
 * 82540EM raises its INTx when a cause is set in ICS and IMS lets it
 * through, and reading ICR drops it.  The line the firmware gave the card is
 * claimed as a driver claims one, device_md_irq_register(), so what answers
 * it is the trampoline every driver's line goes through: the handler reads
 * ICR, then the processor and the controller are told.  Rung LEVEL_RINGS
 * times, and every ring must arrive.
 *
 * 🔑 Under QEMU's amd-iommu the broadcast EOI never comes -- it delivers a
 * remapped message marked edge -- so what keeps this line alive there is the
 * controller's own EOI register (device_md_irq_trampoline()).
 *
 * ⚠️ Only where the card is one this knows how to ring and the firmware says
 * its line is level-triggered; elsewhere it says why it did not ask.  The
 * card's registers stay mapped, as msix_table_selftest() leaves them (#612).
 */
#define	LEVEL_RINGS		4u
#define	NIC_ICR			0x00C0u		/* read clears, INTx drops */
#define	NIC_ICS			0x00C8u
#define	NIC_IMS			0x00D0u
#define	NIC_IMC			0x00D8u
#define	NIC_ICR_LSC		0x00000004u

static volatile uint32_t	*level_nic;
static volatile uint64_t	level_hits;
static volatile int		level_keeps_masked;	/* #857 */

/*
 * A driver's handler: the card told it was heard, by reading ICR -- and, when
 * level_keeps_masked says so, the line masked as well, as device_master.c's
 * forwarder masks a level line until its driver says it is done (#857).
 */
static void level_irq(int irq)
{
	level_hits++;
	if (level_nic != 0)
		(void) level_nic[NIC_ICR / 4];
	if (level_keeps_masked)
		device_md_irq_mask((unsigned int)irq);
}

/*
 * #857: the card rung once at SPLHI, with interrupts on, and its level left up
 * for LEVEL_HOLD_US by the TSC.  The deferral must happen once, twice if a
 * delivery was already on its way, and not once per instruction; the handler
 * must not run inside the hold, and must run once at the replay, where it
 * reads ICR and the level drops.  Then the card is rung at level zero, where
 * the line arrives if the replay gave the pin back -- or must not arrive,
 * when the handler kept the line masked, until device_md_irq_unmask().
 * Answers 1 if every count was what it must be.
 *
 * 🔴 THE HOLD IS COUNTED FROM THE LINE'S ARRIVAL, NOT FROM THE RING (#1141).
 * Both cards space their interrupts out (their ITR register), and QEMU's
 * models put off one asked for within 128 us of another to a timer of the
 * emulator's main loop, which on a busy host runs when the host gets to it.
 * The ring here follows LEVEL_RINGS others at once, so an 82540EM waits for
 * that timer on nearly every boot; where it was later than 2 ms after the
 * ring, nothing had been held back, and the replay was called WRONG for it.
 * So the level is kept up until the line has come, for LEVEL_REACH_US at most,
 * and for LEVEL_HOLD_US more.  Of a line later than that nothing was asked;
 * one that does not come at level zero either is silent, which is WRONG.
 */
#define	LEVEL_HOLD_US		2000u
#define	LEVEL_REACH_US		1000000u
#define	LEVEL_WAIT_SPINS	2000000u

static int level_ring_and_wait(volatile uint32_t *regs)
{
	uint64_t	before = level_hits;

	regs[NIC_ICS / 4] = NIC_ICR_LSC;
	for (unsigned spin = 0; spin < LEVEL_WAIT_SPINS && level_hits == before;
	     spin++)
		cpu_pause();
	return level_hits != before;
}

static int level_held_back(volatile uint32_t *regs, uint8_t line, int keeps)
{
	uint64_t	hits0, held, in_hold, at_replay, t0, came, reach, span;
	uint32_t	def0;
	spl_t		old;
	int		reached, after, unmasked = -1, ok;

	level_keeps_masked = keeps;
	hits0 = level_hits;
	def0 = urmach_device_md_irq_deferrals(line);
	reach = tsc_hz() / (1000000u / LEVEL_REACH_US);
	span = tsc_hz() / (1000000u / LEVEL_HOLD_US);

	old = splhigh();
	regs[NIC_ICS / 4] = NIC_ICR_LSC;
	t0 = rdtsc();
	do {
		cpu_pause();
		reached = urmach_device_md_irq_deferrals(line) != def0
			  || level_hits != hits0;
		came = rdtsc();
	} while (!reached && came - t0 < reach);
	if (reached)
		while (rdtsc() - came < span)
			cpu_pause();
	else
		level_keeps_masked = 0;		/* what comes now is let by */
	in_hold = level_hits - hits0;
	splx(old);
	at_replay = level_hits - hits0 - in_hold;
	held = urmach_device_md_irq_deferrals(line) - def0;

	after = level_ring_and_wait(regs);
	if (keeps && reached) {
		/* silent while the handler's mask holds, then let through */
		uint64_t before = level_hits;

		level_keeps_masked = 0;
		device_md_irq_unmask(line);
		for (unsigned spin = 0; spin < LEVEL_WAIT_SPINS
		     && level_hits == before; spin++)
			cpu_pause();
		unmasked = level_hits != before;
	}
	level_keeps_masked = 0;

	ok = (held == 1 || held == 2) && in_hold == 0 && at_replay == 1
	     && (keeps ? (!after && unmasked == 1) : after);

	kputs(keeps ? "UrMach x86-64: a level-triggered line held back at SPLHI,"
		      " its handler keeping it masked as the forwarder does"
		    : "UrMach x86-64: a level-triggered line held back at SPLHI");
	if (!reached) {
		/*
		 * A replay for which no deferral was counted is no late card:
		 * the line came, and its deferral was not told to its owner.
		 */
		if (at_replay > held)
			kputs(": WRONG: the replay ran the handler for a"
			      " deferral that nothing counted (#857)\r\n");
		else if (after) {
			kputs(": NOT ASKED -- the card's interrupt had not come ");
			kputdec(LEVEL_REACH_US);
			kputs(" us after the ring, and came at level zero"
			      " (#1141)\r\n");
		} else
			kputs(": WRONG: the card's interrupt came neither there"
			      " nor at level zero, the line is silent"
			      " (#1141)\r\n");
		return 0;
	}
	kputs(keeps ? ", for " : " for ");
	kputdec(LEVEL_HOLD_US);
	kputs(" us: it came ");
	kputdec((came - t0) * 1000000u / tsc_hz());
	kputs(" us after the ring, deferred ");
	kputdec(held);
	kputs(" time(s), the handler ran ");
	kputdec(in_hold);
	kputs(" time(s) in the hold and ");
	kputdec(at_replay);
	kputs(" at the replay, and rung again it ");
	kputs(after ? "arrived" : "did not arrive");
	if (keeps)
		kputs(unmasked == 1 ? ", then arrived once unmasked"
				    : ", nor once unmasked");
	if (ok)
		kputs(keeps ? " -- the replay left the handler's mask alone"
			      " (#857)\r\n"
			    : " -- masked until the replay, and given back"
			      " (#857)\r\n");
	else if (held > 2)
		kputs(" -- WRONG: acknowledged with its pin open, it came back"
		      " at once (#857)\r\n");
	else if (in_hold != 0)
		kputs(" -- WRONG: the handler ran at SPLHI (#857)\r\n");
	else
		kputs(" -- WRONG: the replay did not leave the pin as the"
		      " handler did (#857)\r\n");
	return ok;
}

static void ioapic_level_selftest(void)
{
	struct pci_msix		m;
	uint32_t		id = 0, slots[PCI_NUM_BAR_SLOTS], command, gsi;
	struct pci_bar_region	r[PCI_NUM_BAR_SLOTS];
	uint64_t		regs_base = 0;
	unsigned		dev, nic = 0, found = 0, rang = 0, n, i;
	uint8_t			line;
	uint16_t		flags;
	volatile uint32_t	*regs;
	int			had_interrupts;

	if (!ioapic_present()) {
		kputs("UrMach x86-64: a level-triggered line: NOT ASKED — no"
		      " I/O APIC\r\n");
		return;
	}

	for (dev = 0; dev < 32 && !found; dev++) {
		id = pci_cfg_read(0, 0, (uint8_t)dev, 0, PCI_VENDOR_ID);
		if (id == 0x10D38086u || id == 0x100E8086u) {
			nic = dev;
			found = 1;
		}
	}
	if (!found) {
		kputs("UrMach x86-64: a level-triggered line: NOT ASKED — no"
		      " network card here that this knows how to ring\r\n");
		return;
	}

	line = (uint8_t)(pci_cfg_read(0, 0, (uint8_t)nic, 0,
				      PCI_INTERRUPT_LINE) & 0xFF);
	gsi = acpi_irq_to_gsi(line);
	flags = acpi_irq_flags(line);
	if (line == 0 || line >= 16
	    || (flags & ACPI_TRIGGER_MASK) != ACPI_TRIGGER_LEVEL
	    || gsi < ioapic_first_gsi()
	    || gsi - ioapic_first_gsi() >= ioapic_pin_count()) {
		kputs("UrMach x86-64: a level-triggered line: NOT ASKED — the"
		      " card's line is not one the firmware says is"
		      " level-triggered on this I/O APIC\r\n");
		return;
	}

	for (i = 0; i < PCI_NUM_BAR_SLOTS; i++)
		slots[i] = pci_cfg_read(0, 0, (uint8_t)nic, 0, PCI_BAR(i));
	n = pci_bars_decode(slots, PCI_NUM_BAR_SLOTS, r, PCI_NUM_BAR_SLOTS);
	for (i = 0; i < n; i++)
		if (r[i].slot == 0 && !(r[i].flags & PCI_REGION_IO))
			regs_base = r[i].base;
	regs = regs_base != 0
	       ? (volatile uint32_t *)(uintptr_t)pmap_map_device(regs_base,
								 0x20000)
	       : 0;
	if (regs == 0) {
		kputs("UrMach x86-64: a level-triggered line: the card's"
		      " registers could not be mapped — WRONG\r\n");
		return;
	}

	/*
	 * MSI-X off -- msix_table_selftest() disarmed its entry and left the
	 * function enabled, and an enabled card never raises INTx -- and INTx
	 * let through.  The command is written with the status half zero: its
	 * bits clear when a one is written, and a zero leaves them (C21).
	 */
	if (pci_msix_probe(0, 0, (uint8_t)nic, 0, &m))
		pci_msix_disable(&m);
	pci_cfg_command(0, 0, (uint8_t)nic, 0, PCI_CMD_MEM_ENABLE,
			PCI_CMD_INTX_DISABLE);

	regs[NIC_IMC / 4] = 0xFFFFFFFFu;
	(void) regs[NIC_ICR / 4];
	level_nic = regs;
	level_hits = 0;

	if (!device_md_irq_register(line, level_irq)) {
		kputs("UrMach x86-64: a level-triggered line: irq ");
		kputdec(line);
		kputs(" could not be claimed as a driver claims one — WRONG\r\n");
		level_nic = 0;
		return;
	}

	had_interrupts = interrupts_enabled();
	interrupts_enable();
	regs[NIC_IMS / 4] = NIC_ICR_LSC;
	for (i = 0; i < LEVEL_RINGS; i++) {
		uint64_t	before = level_hits;

		regs[NIC_ICS / 4] = NIC_ICR_LSC;
		for (unsigned spin = 0; spin < 2000000u && level_hits == before;
		     spin++)
			cpu_pause();
		if (level_hits != before)
			rang++;
	}

	/* #857: and held back by a raised level, both ways a handler leaves it */
	if (rang != LEVEL_RINGS)
		kputs("UrMach x86-64: a level-triggered line held back at SPLHI:"
		      " NOT ASKED -- the line did not arrive at level zero"
		      " (#857)\r\n");
	else if (tsc_hz() == 0)
		kputs("UrMach x86-64: a level-triggered line held back at SPLHI:"
		      " NOT ASKED -- no TSC rate to hold the level by (#857)\r\n");
	else {
		(void) level_held_back(regs, line, 0);
		(void) level_held_back(regs, line, 1);
	}

	regs[NIC_IMC / 4] = 0xFFFFFFFFu;
	(void) regs[NIC_ICR / 4];
	if (!had_interrupts)
		interrupts_disable();
	device_md_irq_unregister(line);
	level_nic = 0;

	kputs("UrMach x86-64: a level-triggered line, irq ");
	kputdec(line);
	kputs(" on pin ");
	kputdec(gsi - ioapic_first_gsi());
	kputs(", rung ");
	kputdec(LEVEL_RINGS);
	kputs(" times: ");
	kputdec(rang);
	kputs(" arrived");
	kputs(ioapic_direct_eoi() ? " (the controller takes a direct EOI)"
				  : " (no EOI register: the broadcast alone)");
	kputs(rang == LEVEL_RINGS
	      ? " — each EOI matched its redirection entry and let the next"
		" one through\r\n"
	      : " — WRONG, the line went silent: an EOI did not match its"
		" redirection entry's vector\r\n");
}

/*
 * A line claimed the way a user-space driver claims one (#457).
 *
 * ioapic_selftest() above routes a pin by hand, which proves the controller.
 * This proves the OPERATION -- device_md_irq_register(), the thing
 * ds_master_device_intr_register() calls -- and the two are not the same
 * claim: between them sit the choice of vector, the claim in the dispatch
 * table, the translation from line number to pin, and the release.
 *
 * ── 🔑 What it is really for ──────────────────────────────────────────
 *
 * A device interrupt on this machine can be DEFERRED, and a deferred one has
 * already been acknowledged -- trap_dispatch() acknowledges when it defers,
 * so the local APIC does not hold the class busy for the length of the
 * deferral. So the handler is entered by two different roads and must
 * acknowledge on only one of them.
 *
 * That premise is what this checks, and it checks it by asking the hardware
 * rather than by trusting the argument: on each entry the handler reads
 * whether its own vector is still in service. Arriving, it must be. Replayed,
 * it must NOT be -- and a handler that acknowledged there would be clearing
 * whatever interrupt the processor is actually in.
 *
 * ⚠️ Every entry has to be exactly one of the two. "In service and replayed"
 * or "neither" would both mean the two roads are not the two roads, which is
 * why the counts are compared against the total rather than reported beside
 * it.
 */
static volatile uint64_t	dm_irqs;	/* handler entries, both roads */
static volatile uint64_t	dm_arrived;	/*   ... with the vector in service */
static volatile uint64_t	dm_replayed;	/*   ... entered through the replay */

static void dm_irq_handler(int irq)
{
	dm_irqs++;

	if (trap_in_replay())
		dm_replayed++;

	if (lapic_in_service((uint8_t)(IOAPIC_ISA_VECTOR_BASE + irq)))
		dm_arrived++;
}

static void device_master_irq_selftest(void)
{
	uint64_t	at_spl0, while_raised, after_lowering, after_release;
	uint64_t	replays, arrivals, acks, deferrals;
	int		had_interrupts;
	spl_t		old;

	dm_irqs = dm_arrived = dm_replayed = 0;
	acks = lapic_ack_count();
	deferrals = spl_deferred_count();

	if (!device_md_irq_register(0, dm_irq_handler)) {
		/*
		 * 🔑 THE REFUSAL HAS TWO MEANINGS AND ONLY ONE IS A DEFECT
		 * (#563).  With irq 0 and a real handler the argument check
		 * cannot be what refused, so what is left is: this board has no
		 * I/O APIC, or it has one and the pin is out of its range.  The
		 * first is the machine; the second is the mapping this test
		 * exists to check.
		 */
		if (!ioapic_present())
			kputs("UrMach x86-64: NOT ASKED, no I/O APIC on this"
			      " board to answer for irq 0\r\n");
		else
			kputs("UrMach x86-64: no machine answer for irq 0, and"
			      " there is an I/O APIC that should have given"
			      " one — WRONG\r\n");
		return;
	}

	had_interrupts = interrupts_enabled();
	interrupts_enable();

	if (!pit_periodic_start(IRQ0_TEST_HZ)) {
		kputs("UrMach x86-64: the 8254 refused the requested rate — WRONG\r\n");
		device_md_irq_unregister(0);
		return;
	}

	/* One: the whole path, at a level that holds nothing. */
	pit_delay_us(20000);

	/*
	 * Two: raised to the device class.  splbio() and spltty() are this
	 * level -- the interrupts still arrive and are acknowledged, and the
	 * handler must not run.
	 *
	 * ⚠️ Raise first and read after, for the reason spl_selftest() found
	 * the hard way: an interrupt landing between the reading and the raise
	 * is handled legitimately and counted against the raised level.
	 *
	 * 🔴 BOTH counts are read after the raise, the one at level zero too
	 * (#519).  Read before it, a front landing in the gap ran at level zero
	 * and was in neither count, so it came out on the way down as a second
	 * run of the one replay: "2 time from 1 replay" in boots whose last line
	 * said 21 entries, 20 arrivals and 1 replay -- the same entries as a
	 * passing boot's, with level zero read at 19 instead of 20.
	 */
	old = splx(SPL_DEVICE);
	at_spl0 = dm_irqs;
	while_raised = at_spl0;
	pit_delay_us(20000);
	while_raised = dm_irqs - while_raised;

	/*
	 * ⚠️ The device stops BEFORE the level drops, so that what runs on the
	 * way down is only what was held.  With it running, the next front is
	 * a millisecond away and lands inside the few instructions between the
	 * lowering and the reading.
	 */
	pit_periodic_stop();
	replays = dm_replayed;
	arrivals = dm_arrived;

	splx(old);
	after_lowering = dm_irqs - at_spl0 - while_raised;
	replays = dm_replayed - replays;
	arrivals = dm_arrived - arrivals;

	/* Three: given up, and the line goes quiet with the device running. */
	device_md_irq_unregister(0);
	after_release = dm_irqs;
	(void)pit_periodic_start(IRQ0_TEST_HZ);
	pit_delay_us(20000);
	after_release = dm_irqs - after_release;

	pit_periodic_stop();
	if (!had_interrupts)
		interrupts_disable();

	acks = lapic_ack_count() - acks;
	deferrals = spl_deferred_count() - deferrals;

	if (pit_not_asked("irq 0 claimed as a driver claims it, held,"
			  " replayed and released, the 8254 its source"))
		return;

	kputs("UrMach x86-64: irq 0 claimed as a driver claims it, ran ");
	kputdec((unsigned)at_spl0);
	kputs(" times, then 0 while held and ");
	kputdec((unsigned)after_release);
	kputs(" after release");
	kputs(at_spl0 > 0 && while_raised == 0 && after_release == 0
	      ? " — the claim and the release both take effect\r\n"
	      : " — WRONG, the line does not follow the claim\r\n");

	/*
	 * 🔑 THE RUNS ON THE WAY DOWN ARE ARRIVALS OR REPLAYS, AND NOTHING ELSE
	 * (#519).  With the device stopped before the lowering, every run counted
	 * there entered by one road or the other while the test was looking; a
	 * count that is neither ran where the test was NOT looking, and says the
	 * windows are wrong, not the deferral.  The test once read its count at
	 * level zero before the raise, and the front that landed in between
	 * came out here as a second run of the one replay -- blamed on the
	 * deferral for weeks, in boots whose last line said one replay.
	 */
	kputs("UrMach x86-64: lowering ran the held interrupt ");
	kputdec((unsigned)after_lowering);
	kputs(" time from ");
	kputdec((unsigned)replays);
	kputs(" replay");
	if (after_lowering != arrivals + replays) {
		kputs(" and ");
		kputdec((unsigned)arrivals);
		kputs(" arrival — WRONG, the counts do not add up: a run"
		      " fell outside the windows this test reads\r\n");
	} else
		kputs(after_lowering == 1 && replays == 1
		      ? " — one, however many fronts were held\r\n"
		      : " — WRONG, the deferral is not replayed exactly once\r\n");

	kputs("UrMach x86-64: of ");
	kputdec((unsigned)dm_irqs);
	kputs(" entries ");
	kputdec((unsigned)dm_arrived);
	kputs(" found the vector in service and ");
	kputdec((unsigned)dm_replayed);
	kputs(" were replays");
	kputs(dm_arrived + dm_replayed == dm_irqs && dm_replayed > 0
	      ? " — every entry is one road or the other, and a replay is"
		" already acknowledged\r\n"
	      : " — WRONG, the two entry paths are not the two entry paths\r\n");

	/*
	 * 🔑 And the claim itself: ONE acknowledgement PER INTERRUPT.
	 *
	 * The line above proves the premise -- a replayed vector is already out
	 * of service -- but it would read the same whether or not the handler
	 * acknowledged a second time there, because clearing an empty
	 * in-service register changes nothing this test can see.  The damage a
	 * second acknowledgement does is to a DIFFERENT interrupt, the one the
	 * processor is in at that moment, and that is not reachable from here.
	 *
	 * So count the acknowledgements instead.  Every interrupt is
	 * acknowledged exactly once, by whichever of the two got it first: the
	 * dispatch when it defers, the trampoline when it does not.  Which
	 * makes the total a subtraction, and makes the missing guard show up
	 * as an acknowledgement with no interrupt behind it.
	 */
	kputs("UrMach x86-64: ");
	kputdec((unsigned)acks);
	kputs(" acknowledgements for ");
	kputdec((unsigned)(dm_arrived + deferrals));
	kputs(" interrupts, ");
	kputdec((unsigned)deferrals);
	kputs(" of them deferred");
	kputs(acks == dm_arrived + deferrals && deferrals > 0
	      ? " — one each, and the replay did not add a second\r\n"
	      : " — WRONG, the acknowledgements do not match the interrupts\r\n");
}

/*
 * The priority level, which is a promise about *when* rather than whether
 * (#409/#322).
 *
 * The claim has two halves and they need testing separately, because an
 * implementation that got one right and the other wrong would be plausible
 * in both directions: a level that blocked nothing would look like a fast
 * kernel, and one that dropped what it blocked would look like a quiet one.
 *
 * So: raised, the timer must stop reaching its handler while still arriving
 * — the deferral counter is what says it arrived. Lowered, what was deferred
 * must run, and exactly once.
 *
 * ⚠️ The timer was at class fifteen when this was written, and SPLHI is
 * fourteen, so SPLHI could not block it — deliberately, because a level that
 * stopped a processor answering cross-calls would be a deadlock wearing a
 * priority's clothes.  The test therefore raises above it, which is a thing
 * only a test has any business doing.  Since #522 the timer is class
 * fourteen and SPLHI defers it too; the raise to fifteen still does (#717).
 */
#define SPL_ABOVE_TIMER	15u

static void spl_selftest(void)
{
	uint64_t handled_before, handled_while, handled_after;
	uint64_t deferred_before, deferred_after, replayed_before, ran_at_spl0;
	unsigned int owed_ticks, owed_before, due;
	uint32_t me = (uint32_t) cpu_number();
	spl_t old;

	if (lapic_timer_hz() == 0) {
		kputs("UrMach x86-64: no timer, so no level to test\r\n");
		return;
	}

	tick_reset();
	interrupts_enable();
	lapic_timer_start(TICK_TEST_HZ, LAPIC_TIMER_VECTOR);

	/* Let it run normally first, so "nothing arrives" cannot pass by the
	 * timer never having been armed. */
	pit_delay_us(20000);

	/*
	 * ⚠️ Raise first, *then* take the readings. The other order has a race
	 * — in the test, not in the kernel — because a tick arriving between
	 * the snapshot and the raise is handled legitimately and counted
	 * against the raised level. Measured: three boots gave eleven events
	 * each, once as eleven deferred and twice as ten deferred and one
	 * handled, which is exactly one tick landing in that gap.
	 */
	old = splx(SPL_ABOVE_TIMER);

	interrupts_disable();	/* the two of one moment */
	handled_before = ticks[me];
	deferred_before = spl_deferred_count();
	owed_before = spl_pending_ticks();
	interrupts_enable();
	replayed_before = spl_replayed_count();

	pit_delay_us(20000);
	handled_while = ticks[me] - handled_before;

	/*
	 * ⚠️ Stop the timer *before* lowering, or the count of what the replay
	 * ran includes the next real tick: dropping the level lets interrupts
	 * through again, and at five hundred hertz the following one is two
	 * milliseconds away — well inside the few instructions between the
	 * lowering and the reading. Measured: one boot in three reported the
	 * handler running twice for a single replay.
	 *
	 * With the timer stopped, the only thing that can run is what was
	 * held, which is the whole claim.
	 */
	lapic_timer_stop();

	/*
	 * ⚠️ COUNTED AFTER THE TIMER IS STOPPED, and the other order was wrong
	 * for the same reason the raise-before-snapshot above is (#522).  A tick
	 * deferred between the reading and the stop is held but not counted, so
	 * the replay gives back one more than the test believes was owed --
	 * "replayed 11 of the 10 held", seen once in twenty boots at -smp 4.
	 * With the timer stopped nothing further can be deferred, so this
	 * reading is final.
	 */
	deferred_after = spl_deferred_count();

	/*
	 * 🔑 WHAT THE LOWERING WILL GIVE BACK is the BACKLOG, not the
	 * difference of two lifetime counters (#522).  `deferred' counts every
	 * vector this processor has ever held; the replay hands back the ticks
	 * still owed, and a tick owed from before this test started looking is
	 * in the second and not in the first.  Comparing them read "replayed 11
	 * of the 10 held" in three boots out of twenty -- a level measured
	 * against a rate.
	 *
	 * And what the backlog has to be: what was owed as the readings began,
	 * and one for each tick that was held since, up to the cap.  The replay
	 * and the handler were compared with the backlog alone, which is what a
	 * hold that keeps one tick of ten gets wrong, and all three said one
	 * (#1122).
	 */
	owed_ticks = spl_pending_ticks();
	due = owed_before + (unsigned int)(deferred_after - deferred_before);
	if (due > SPL_MAX_PENDING_TICKS)
		due = SPL_MAX_PENDING_TICKS;

	splx(old);
	handled_after = ticks[me] - handled_before - handled_while;
	ran_at_spl0 = handled_before;

	if (pit_not_asked("the timer held at spl 15 and replayed, its windows"
			  " the 8254's"))
		return;

	kputs("UrMach x86-64: at spl 15 the timer arrived ");
	kputdec((unsigned)(deferred_after - deferred_before));
	kputs(" times and ran ");
	kputdec((unsigned)handled_while);
	kputs(", before it ran ");
	kputdec((unsigned)ran_at_spl0);
	kputs(ran_at_spl0 > 0 && handled_while == 0
	      && deferred_after > deferred_before
	      ? " — raised, it is held and not lost\r\n"
	      : " — WRONG, the level does not hold interrupts\r\n");

	/*
	 * ── One replay per tick held, and it used to be one full stop (#522) ──
	 *
	 * 🔴 THIS CHECK ASSERTED THE DEFECT.  It read "once, however many were
	 * held", which is exactly right for a device -- an interrupt that
	 * arrived three times while masked has one condition to service -- and
	 * exactly wrong for the vector it was measuring.  A tick is not a
	 * condition, it is a TIME BASE, and three ticks collapsing into one
	 * replay is time that never happened.
	 *
	 * 🔥 It was not hypothetical for long.  The moment the timer moved into
	 * a class splsched() defers (which is what closed #522's self-deadlock
	 * on the run queue lock), the boot's own tick check asked for 100 ticks
	 * in 200 ms and counted 82.  This test passed throughout, because it
	 * was asking for the collapse.
	 *
	 * ⚠️ Saturation is allowed for, and is not a failure: spl_defer() caps
	 * the count at SPL_MAX_PENDING_TICKS, so a level held long enough gives
	 * back the cap rather than an unbounded burst.  At 500 Hz over 20 ms
	 * this test holds about ten, well under it.
	 */
	{
		uint64_t given = spl_replayed_count() - replayed_before;

		kputs("UrMach x86-64: lowering replayed ");
		kputdec((unsigned)given);
		kputs(" of the ");
		kputdec((unsigned)owed_ticks);
		kputs(" owed, handler ran ");
		kputdec((unsigned)handled_after);
		kputs(" more times");
		if (owed_ticks != due) {
			kputs(" — WRONG, of ");
			kputdec(due);
			kputs(" ticks held, the rest are lost (#1122)\r\n");
		} else
			kputs(given == owed_ticks && handled_after == owed_ticks
			      ? " — one per tick owed, because a tick is a time"
				" base\r\n"
			      : " — WRONG, the ticks owed and the ticks given "
				"back do not match\r\n");
	}
}

/*
 * ── What masking costs on the hottest path there is (#528) ────────────
 *
 * A spin lock's acquire and release are called more often than almost
 * anything else in a kernel, and #528 put a pushfq, a cli, two %gs-relative
 * reads and a conditional sti inside them.  "It is only a few instructions"
 * is an argument, and the issue's second done-when refuses arguments: the
 * number goes in either way.
 *
 * UNCONTENDED, one processor, nothing else asking.  That is the case where
 * the added instructions are the whole of the cost — under contention the
 * exchange and the cache line dominate and would hide them, which would make
 * the measurement flattering rather than informative.
 *
 * 🔴 THE MEDIAN OF SEVEN ROUNDS, not the mean and not one run.  A tick
 * landing inside a round adds a handler's worth of cycles to that round, and
 * a mean would spread it across the answer instead of leaving it outside.
 *
 * ⚠️ INTERRUPTS ARE LEFT ON.  Measuring with them off would take the tick out
 * of the rounds and also take out the sti the release has to do — which is
 * measuring a version of the lock that was not built.
 *
 * ⚠️ And the accelerator decides whether this number means anything.  Under
 * TCG a cli, an sti and a pushfq are each a helper call while the exchange is
 * an inlined operation, so the ratio between them is the emulator's and not
 * the machine's.  Read this one under KVM, and read both sides of a
 * comparison under the same one (#468).
 */
#define LOCK_COST_ROUNDS	7u
#define LOCK_COST_ITERS		200000u

static void lock_cost_bench(void)
{
	hw_lock_data_t	l;
	uint64_t	round[LOCK_COST_ROUNDS];
	uint64_t	per100;

	if (tsc_hz() == 0) {
		kputs("UrMach x86-64: no calibrated TSC, so the lock's cost "
		      "is not measured (#528)\r\n");
		return;
	}

	hw_lock_init(&l);

	for (unsigned r = 0; r < LOCK_COST_ROUNDS; r++) {
		uint64_t t0 = rdtsc();

		for (unsigned i = 0; i < LOCK_COST_ITERS; i++) {
			hw_lock_lock(&l);
			hw_lock_unlock(&l);
		}

		/* Hundredths, because a pair costs tens of cycles and the
		 * difference this measures is a few of them. */
		round[r] = (rdtsc() - t0) * 100u / LOCK_COST_ITERS;
	}

	for (unsigned i = 1; i < LOCK_COST_ROUNDS; i++) {
		uint64_t v = round[i];
		unsigned j = i;

		while (j > 0 && round[j - 1] > v) {
			round[j] = round[j - 1];
			j--;
		}
		round[j] = v;
	}

	per100 = round[LOCK_COST_ROUNDS / 2];

	kputs("UrMach x86-64: an uncontended hw_lock acquire and release "
	      "costs ");
	kputdec((unsigned)(per100 / 100));
	kputs(".");
	if (per100 % 100 < 10)
		kputs("0");
	kputdec((unsigned)(per100 % 100));
	kputs(" cycles, median of ");
	kputdec(LOCK_COST_ROUNDS);
	kputs(" rounds of ");
	kputdec(LOCK_COST_ITERS);
	kputs(" — the price of masking, measured rather than argued (#528)"
	      "\r\n");
}

/*
 * ── The pairing, checked rather than described (#528) ─────────────────
 *
 * <cpu/percpu.h> claims three things about the interrupt-masked section, and
 * every one of them is the kind of claim that stays true until somebody edits
 * the file:
 *
 *   - nesting holds the mask until the LAST section ends, and it is a count
 *     rather than a flag saved in each lock, so releasing OUT OF ORDER is
 *     safe;
 *   - a section entered with interrupts already off leaves them off;
 *   - the count comes back to zero, so a lock cannot leak the mask.
 *
 * 🔑 THE OUT-OF-ORDER RELEASE IS THE ARM THAT DECIDES.  A flag stashed in the
 * lock word passes every in-order test anyone would think to write, and fails
 * this one on the first try: releasing the outer lock would restore the state
 * it found -- interrupts on -- while the inner one is still held.  That is why
 * percpu.h names the case, and why naming it is not the same as checking it.
 *
 * ⚠️ It refuses to run rather than pass if interrupts are already off when it
 * starts.  Every arm is about what happens to the flag, so a run that begins
 * with the flag in the wrong state measures nothing.
 */
static void intr_nest_selftest(void)
{
	hw_lock_data_t	a, b;
	int		off_in_a, off_in_b, off_after_outer, on_after_inner;
	int		off_when_entered_off, on_after_entered_off;
	unsigned	level_before, level_after;

	if (!interrupts_enabled()) {
		kputs("UrMach x86-64: interrupts are already off here, so the "
		      "masked section cannot be checked and nothing is claimed "
		      "(#528)\r\n");
		return;
	}

	hw_lock_init(&a);
	hw_lock_init(&b);
	level_before = percpu_intr_level();

	/*
	 * Two sections, and the OUTER lock released first.  The mask has to
	 * survive until the inner one is dropped.
	 */
	hw_lock_lock(&a);
	off_in_a = !interrupts_enabled();

	hw_lock_lock(&b);
	off_in_b = !interrupts_enabled();

	hw_lock_unlock(&a);
	off_after_outer = !interrupts_enabled();

	hw_lock_unlock(&b);
	on_after_inner = interrupts_enabled();

	/*
	 * And one entered from a context that already had them off, which is
	 * what an interrupt handler is.  Dropping the lock must not hand
	 * interrupts to a handler that never had them.
	 */
	interrupts_disable();
	hw_lock_lock(&a);
	hw_lock_unlock(&a);
	off_when_entered_off = !interrupts_enabled();
	interrupts_enable();
	on_after_entered_off = interrupts_enabled();

	level_after = percpu_intr_level();

	kputs("UrMach x86-64: nested masked sections — inside the outer ");
	kputs(off_in_a ? "off" : "ON");
	kputs(", inside the inner ");
	kputs(off_in_b ? "off" : "ON");
	/* not judged here (#839) */
	kputs(", after releasing the OUTER first ");
	kputs(off_after_outer ? "still off" : "ON");
	kputs(", after the inner ");
	/* not judged here (#839) */
	kputs(on_after_inner ? "on" : "OFF");
	kputs(", and one entered with them off left them ");
	kputs(off_when_entered_off ? "off" : "ON");

	kputs(off_in_a && off_in_b && off_after_outer && on_after_inner
	      && off_when_entered_off && on_after_entered_off
	      && level_before == 0 && level_after == 0
	      ? " — the mask is the processor's count, not a flag in the "
		"lock\r\n"
	      : " — WRONG, the pairing is not what percpu.h says it is\r\n");
}

/*
 * 🔑 #659: AN INTERRUPT ARRIVES AT THE PROCESSOR ITS ENTRY NAMES.
 *
 * A pin and an MSI-X slot, routed to the processor with the highest APIC id
 * the words in use can name -- any once the remapping entries carry 32-bit
 * ids, up to LAPIC_XAPIC_ID_MAX otherwise -- and counted by where they land:
 * the handler reads lapic_id().  The tests before this one route to the boot
 * processor, whose id is 0 on every machine here, and 0 is 0 in every format
 * there is: the old one's eight bits, Intel's xAPIC field and its x2APIC one,
 * AMD's basic entry and its 128-bit one.  A destination written in the wrong
 * place, or read in the wrong mode (EIME, XTEn), delivered there all the same.
 * Aimed at QEMU's processor 256 (--socket1-cpu with sockets=2,cores=256),
 * an interrupt must arrive at 256 and nowhere else.
 *
 * After the other processors are up, as the tick on every processor is: an
 * interrupt aimed at one still waiting for its startup would wait with it.
 * The pin is ISA 0's, the 8254, where the HPET did not take it (#593), as in
 * ioapic_selftest(); the slot is the 82574L's that msix_table_selftest()
 * rang, on its registers as that test left them mapped (#612), and one more
 * MSI slot is spent on it for good (device_md_msi_unregister()).
 */
static volatile uint32_t	reach_want;
static volatile uint32_t	reach_there, reach_elsewhere, reach_other;

static void reach_count(void)
{
	uint32_t here = lapic_id();

	if (here == reach_want)
		__sync_fetch_and_add(&reach_there, 1);
	else {
		reach_other = here;
		__sync_fetch_and_add(&reach_elsewhere, 1);
	}
}

static void reach_pin(struct trap_frame *frame)
{
	(void)frame;
	reach_count();
	lapic_eoi();
}

static void reach_msi(int slot)
{
	(void)slot;
	reach_count();
}

/* What one source did: there and nowhere else, elsewhere, or never. */
static void reach_said(const char *source, uint32_t target)
{
	kputs("UrMach x86-64: ");
	kputs(source);
	kputs(" aimed at apic id ");
	kputdec(target);
	kputs(" arrived there ");
	kputdec(reach_there);
	kputs(" times and elsewhere ");
	kputdec(reach_elsewhere);
	if (reach_there > 0 && reach_elsewhere == 0) {
		kputs(" — it reaches the processor its entry names (#659)\r\n");
	} else if (reach_elsewhere != 0) {
		kputs(" — WRONG, it reached apic id ");
		kputdec(reach_other);
		kputs(" instead (#659)\r\n");
	} else {
		kputs(" — WRONG, it never arrived (#659)\r\n");
	}
}

static void reach_pin_selftest(uint32_t target)
{
	uint32_t gsi = acpi_irq_to_gsi(0);
	uint16_t flags = acpi_irq_flags(0);
	trap_handler_t found;
	int had_interrupts;

	if (!ioapic_present() || hpet_legacy_routed()) {
		kputs(!ioapic_present()
		      ? "UrMach x86-64: where irq 0 arrives: NOT ASKED, no I/O"
			" APIC (#659)\r\n"
		      : "UrMach x86-64: where irq 0 arrives: NOT ASKED, ISA 0"
			" is the HPET's, LegacyReplacement on (#593, #659)\r\n");
		return;
	}

	reach_want = target;
	reach_there = reach_elsewhere = 0;
	found = trap_get_handler(IOAPIC_ISA_VECTOR_BASE);
	trap_set_handler(IOAPIC_ISA_VECTOR_BASE, reach_pin);
	had_interrupts = interrupts_enabled();
	interrupts_enable();

	if (!pit_periodic_start(IRQ0_TEST_HZ)) {
		kputs("UrMach x86-64: the 8254 refused the requested rate"
		      " — WRONG (#659)\r\n");
	} else {
		int routed = ioapic_route(gsi, IOAPIC_ISA_VECTOR_BASE, target,
					  flags);

		pit_delay_us(20000);
		ioapic_mask(gsi);
		pit_periodic_stop();

		/* One period more, for a message already on its way. */
		pit_delay_us(1000);
		if (!routed)
			kputs("UrMach x86-64: irq 0 at the processor it was"
			      " routed to: its pin could not be routed, its"
			      " remapping entry refused — WRONG (#684)\r\n");
		else if (!pit_not_asked("irq 0 at the processor it was routed"
					" to, the 8254 its source"))
			reach_said("irq 0", target);
	}

	if (!had_interrupts)
		interrupts_disable();

	/*
	 * And the vector back as it was found: on a boot whose
	 * device_master_irq_selftest() registered irq 0, the device layer's
	 * trampoline, which acknowledges what nobody claims.  Not zero.  The
	 * pin is masked, but a tick another processor's local APIC took just
	 * before is that processor's to dispatch whenever it next runs -- a
	 * halted vCPU waits for the host, a core for its SMI -- and the period
	 * above is no bound on it; with zero there it found no handler and the
	 * machine halted (device_md_irq_unregister() keeps its trampoline for
	 * the same reason).
	 */
	trap_set_handler(IOAPIC_ISA_VECTOR_BASE, found);
}

static void reach_msix_selftest(uint32_t target)
{
	volatile uint32_t *regs = msix_card_regs;
	unsigned nic = msix_card_dev, slot = 0, data = 0;
	unsigned long long addr = 0;
	struct pci_msix m;
	uint16_t control;
	int had_interrupts;

	if (regs == 0) {
		kputs("UrMach x86-64: where an MSI-X slot's interrupt arrives:"
		      " NOT ASKED, no 82574L was rung at boot (#659)\r\n");
		return;
	}
	if (!pci_msix_probe(0, 0, (uint8_t)nic, 0, &m)
	    || !msi_claim_vector_to(target, reach_msi, &slot, &addr, &data)) {
		kputs("UrMach x86-64: the 82574L's slot could not be aimed at"
		      " apic id ");
		kputdec(target);
		kputs(" — WRONG (#659)\r\n");
		return;
	}
	if (!msi_remap_vector(slot, 0, nic, 0, &addr, &data)) {
		kputs("UrMach x86-64: the slot aimed at apic id ");
		kputdec(target);
		kputs(" could not be given a remapping entry — WRONG (#659)\r\n");
		device_md_msi_unregister(slot);
		return;
	}

	control = pci_cfg_read16(0, 0, (uint8_t)nic, 0,
				 (uint16_t)(m.cap + PCI_MSIX_CONTROL));
	reach_want = target;
	reach_there = reach_elsewhere = 0;
	pci_msix_arm(&m, 0, addr, data);
	pci_msix_enable(&m);
	had_interrupts = interrupts_enabled();
	interrupts_enable();

	regs[0x00E4 / 4] = 0x00080808u;		/* every cause -> entry 0  */
	regs[NIC_IMS / 4] = 0x01000004u;	/* link change, and Other  */
	(void) regs[NIC_ICR / 4];		/* ICR reads clear         */
	regs[NIC_ICS / 4] = NIC_ICR_LSC;	/* ring it                 */
	for (unsigned spin = 0; spin < 5000000u
	     && reach_there + reach_elsewhere == 0; spin++)
		cpu_pause();
	regs[NIC_IMC / 4] = 0xFFFFFFFFu;	/* and be quiet again      */
	delay(1000);	/* #679: a millisecond for a message on its way, and
			   no 8254 in the question */

	pci_msix_disarm(&m, 0);
	if (!(control & PCI_MSIX_CTL_ENABLE))
		pci_msix_disable(&m);
	{
		/*
		 * #684: what the forget answered against the entry read back
		 * from the table -- they have to agree, and a forget whose
		 * failure was dropped says gone of an entry still live.
		 */
		int forgot = msi_unremap_vector(slot, 0, nic, 0);
		int live = msi_entry_live(slot, 0, nic, 0);

		if (forgot && live)
			kputs("UrMach x86-64: the 82574L's slot's remapping"
			      " entry is still live, and its forget said it was"
			      " gone — WRONG (#684)\r\n");
		else if (!forgot)
			kputs(live ? "UrMach x86-64: the 82574L's slot's"
				     " remapping entry could not be forgotten,"
				     " and it is still live — WRONG (#684)\r\n"
				   : "UrMach x86-64: the 82574L's slot's"
				     " remapping entry is gone, and its forget"
				     " said it failed — WRONG (#684)\r\n");
	}
	device_md_msi_unregister(slot);
	if (!had_interrupts)
		interrupts_disable();

	reach_said("the 82574L's MSI-X slot", target);
}

static void irq_reach_selftest(void)
{
	uint32_t boot = cpu_to_apic(0), target = boot, highest = boot;
	unsigned cpus = smp_cpu_count();
	int other = 0;

	/*
	 * The highest id among the processors that reported in, other than
	 * the boot processor's whatever its own id: one the boot did not wake
	 * (smp_wakeable()) or that stayed silent is no target, and is not a
	 * reason to aim at nobody either.
	 */
	for (unsigned i = 1; i < cpus; i++) {
		uint32_t id = cpu_to_apic(i);

		if (id > highest)
			highest = id;
		if (!smp_is_online(i) || !iommu_names_apic_id(id))
			continue;
		if (!other || id > target) {
			target = id;
			other = 1;
		}
	}

	if (!other) {
		kputs("UrMach x86-64: where an interrupt arrives: NOT ASKED, ");
		kputs(cpus < 2 ? "one processor, whose id every format names"
				 " alike (#659)\r\n"
		      : "no other processor online that the entries can name"
			" (#659)\r\n");
		return;
	}
	if (!iommu_names_apic_id(highest)) {
		kputs("UrMach x86-64:   apic id ");
		kputdec(highest);
		kputs(" is above 254 and the entries do not carry 32 bits, so"
		      " the interrupts are aimed at apic id ");
		kputdec(target);
		kputs(" (#659)\r\n");
	}

	reach_pin_selftest(target);
	reach_msix_selftest(target);
}

/*
 * And the same tick on every processor (#409).
 *
 * This is the claim the local APIC timer was chosen for, and it is not the
 * same claim as "the tick works". A single global device delivers to one
 * processor; a timer inside each processor's own APIC delivers to each. The
 * two are indistinguishable from a total, and are told apart only by asking
 * every processor separately — which is why the counter is per processor and
 * why this test exists alongside the one above rather than instead of it.
 *
 * Armed through the cross-call rather than from the application processor's
 * own startup path, for two reasons. A timer left running from boot would
 * add interrupts to every test that comes after this one, and this way the
 * measurement window opens at the same moment everywhere: the cross-call
 * returns when every target has *finished*, not when the message was sent.
 */
static void ap_timer_arm(void *arg)
{
	(void)arg;
	lapic_timer_start(TICK_TEST_HZ, LAPIC_TIMER_VECTOR);
}

static void ap_timer_stop(void *arg)
{
	(void)arg;
	lapic_timer_stop();
}

static void smp_timer_selftest(void)
{
	/*
	 * ⚠️ Loose, and deliberately looser than the single-processor check
	 * above — because this test is about *where* the ticks arrive, not how
	 * fast. Judging it by a tight count was left over from before the
	 * count was understood to be a poor rate estimator, and it failed a
	 * perfectly good boot: "96 96 95 94 — 0 of 4", four processors each
	 * ticking on their own, marked wrong because the host had stolen a few
	 * milliseconds from each.
	 *
	 * What must still be caught is a processor that did not tick at all,
	 * and one ticking at a rate nobody asked for. A tenth either way
	 * catches both and nothing the host does reaches that far. The upper
	 * side is nearly free: a periodic timer cannot deliver more ticks than
	 * its period allows, so a count that is too *high* means the countdown
	 * itself is wrong.
	 */
	uint64_t want = TICK_WANT, allowed = want / 10;
	unsigned counted = 0, good = 0;

	if (smp_online_count() < 2) {
		kputs("UrMach x86-64: alone — one timer cannot show it is per-CPU\r\n");
		return;
	}

	tick_reset();

	ipi_call_others(ap_timer_arm, 0);
	lapic_timer_start(TICK_TEST_HZ, LAPIC_TIMER_VECTOR);

	tick_window();

	lapic_timer_stop();
	ipi_call_others(ap_timer_stop, 0);

	if (pit_not_asked("each processor's ticks over 200 ms"))
		return;

	kputs("UrMach x86-64: ticks per processor:");
	for (unsigned id = 0; id < smp_cpu_count(); id++) {
		uint64_t got, off;

		/*
		 * The boot processor is not in the online mask — that mask is
		 * built by processors as they arrive, and the boot processor
		 * never arrives. Left out, this loop reported three counts on a
		 * four-processor machine and would have said nothing at all
		 * about the one processor whose timer everything else was
		 * calibrated from.
		 */
		if (!smp_is_online(id) && id != (unsigned) cpu_number())
			continue;

		got = ticks[id];
		off = got > want ? got - want : want - got;

		counted++;
		if (off <= allowed)
			good++;

		kputs(" ");
		kputdec((unsigned)got);
	}

	kputs(", wanted ");
	kputdec((unsigned)want);
	kputs(" each — ");
	kputdec(good);
	kputs(" of ");
	kputdec(counted);
	kputs(good == counted && counted >= 2
	      ? " ticked on their own\r\n"
	      : " — WRONG, the tick is not per processor\r\n");
}

/*
 * The swapgs window, arranged on purpose (#440).
 *
 * There are two instruction boundaries where the processor is at ring 0 and
 * %gs still belongs to a user program: after SYSCALL and before the entry's
 * own swapgs, and after the exit's swapgs and before SYSRET.  A vector
 * delivered there reads a ring-0 code segment, concludes correctly that it
 * must not swap, and runs the kernel on a base a user chose.
 *
 * Two instructions wide and unreachable by anything the kernel schedules,
 * which is why it has to be arranged rather than waited for.  A
 * non-maskable interrupt is the instrument: it is one of the four vectors
 * that can genuinely land there, it arrives when this code says so, and no
 * flag can hold it back.
 *
 * ── Both directions, because one of them is the control ───────────────
 *
 * An entry that swapped unconditionally would pass a test that only checked
 * the window — and would then get every ordinary kernel NMI wrong, in the
 * direction where the symptom is not a crash.  So the same interrupt is
 * delivered twice, once outside the window and once inside it, and the
 * answer is that the two disagree.
 *
 * The evidence for "inside" is a conjunction that cannot be arranged by
 * accident: the code segment says ring 0, so the rule this path replaces
 * would have refused to swap, *and* the base found there was the user's.
 * Those two facts together are the hole, reproduced.
 */
#define WINDOW_WAIT_LIMIT	(1U << 24)

static int wait_for_paranoid(void)
{
	const volatile struct trap_paranoid_record *p = trap_last_paranoid();

	/*
	 * Bounded.  An interrupt that never arrives is a result — it says the
	 * delivery is broken — and a boot that hangs waiting for it says
	 * nothing at all.
	 */
	for (uint32_t i = 0; i < WINDOW_WAIT_LIMIT; i++) {
		if (p->taken)
			return 1;
		cpu_pause();
	}
	return 0;
}

/*
 * The message ABI, measured on the target that changed it (#413).
 *
 * mach/message.h states the layout twice: once as declarations the compiler
 * turns into offsets, and once as _Static_asserts that check the offsets it
 * chose.  Both are compile-time, and both stop short of the one fact the
 * kernel depends on most: where the `type` byte of a descriptor lands.
 *
 * That byte is the discriminator.  Every descriptor in a message is walked
 * as a member of one union, and which member is meant is decided by reading
 * `type` through the generic one.  It is a bit-field, so it has no address
 * to take and no assertion can name its offset — and it is precisely the
 * field that moved, because the padding around it is what makes descriptors
 * the same size when a name and an address are not.
 *
 * So it is measured: write a value the field can hold, look at the bytes,
 * report where it went.  Then the operation itself, in both directions — a
 * descriptor filled with zeros that is told it is an out-of-line descriptor
 * and must read back as one, and a descriptor filled with ones that is told
 * it is a port descriptor (whose code is zero) and must read back as one
 * too.  One direction alone would pass on a field that was never written.
 */
#define MSG_ABI_MARKER	0x7f

static void msg_bytes_set(volatile unsigned char *b, unsigned n,
			  unsigned char v)
{
	for (unsigned i = 0; i < n; i++)
		b[i] = v;
}

static unsigned msg_marker_byte(const volatile unsigned char *b, unsigned n)
{
	for (unsigned i = 0; i < n; i++)
		if (b[i] == MSG_ABI_MARKER)
			return i;
	return ~0u;
}

/*
 * The formatter panic() prints through (#415).
 *
 * panic became variadic because the machine-independent tree has always
 * declared it that way and called it that way; what it prints through is new
 * code, and new code under the last message the machine will ever send is
 * worth checking before it is needed.  Each case is a format, its arguments,
 * and the exact characters that must come out -- compared, not eyeballed,
 * because "looks right on the serial line" is how a missing digit survives.
 */
static int str_equal(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/*
 * The same call without the format attribute, for the cases that are
 * deliberately malformed.  Three of them below are the point of the exercise
 * -- a null %s, a conversion the formatter does not implement, a format that
 * stops mid-conversion -- and cons_printf now refuses to compile exactly
 * those, which is the attribute doing its job rather than getting in the way.
 * Routing them through a pointer the compiler cannot fold says "this one is
 * meant to be wrong" in a way that a suppression pragma would not.
 */
static void fmt_unchecked(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	cons_vprintf(fmt, ap);
	va_end(ap);
}

static void panic_format_selftest(void)
{
	char got[80];
	unsigned checked = 0, wrong = 0;

	/*
	 * Wrapped in a macro so each case reads as one line: what was asked
	 * for, and what must come back.  The capture is started and stopped
	 * around a single call, so a case that writes nothing is visible as an
	 * empty result rather than as the previous case's leftovers.
	 */
#define FMT_CHECK(want)							\
	do {								\
		(void)cons_capture_end();				\
		checked++;						\
		if (!str_equal(got, want)) {				\
			wrong++;					\
			kputs("UrMach x86-64:   format WRONG: got \"");	\
			kputs(got);					\
			kputs("\" want \"");				\
			kputs(want);					\
			kputs("\"\r\n");				\
		}							\
	} while (0)

#define FMT_CASE(want, ...)						\
	do {								\
		cons_capture_begin(got, sizeof(got));			\
		cons_printf(__VA_ARGS__);				\
		FMT_CHECK(want);					\
	} while (0)

/* Deliberately malformed: see fmt_unchecked above. */
#define FMT_CASE_BAD(want, ...)						\
	do {								\
		cons_capture_begin(got, sizeof(got));			\
		fmt_unchecked(__VA_ARGS__);				\
		FMT_CHECK(want);					\
	} while (0)

	FMT_CASE("plain", "plain");
	FMT_CASE("a string here", "a %s here", "string");
	FMT_CASE_BAD("(null)", "%s", (const char *)0);
	FMT_CASE("x", "%c", 'x');
	FMT_CASE("0", "%d", 0);
	FMT_CASE("-1", "%d", -1);
	FMT_CASE("2147483647", "%d", 2147483647);
	FMT_CASE("-2147483648", "%d", -2147483647 - 1);
	FMT_CASE("4294967295", "%u", 4294967295u);
	FMT_CASE("0000002a", "%x", 42u);
	FMT_CASE("ffffffff", "%x", 4294967295u);
	FMT_CASE("100%", "100%%");
	FMT_CASE("a=1 b=two c=00000003", "a=%d b=%s c=%x", 1, "two", 3u);

	/*
	 * The reason the length modifiers exist.  An address on this target is
	 * sixty-four bits: %x prints the low half and says nothing about the
	 * half it dropped, which is a panic reporting a pointer that does not
	 * exist.  Both are checked so the difference is a fact and not a
	 * recollection.
	 */
	FMT_CASE("89abcdef", "%x", (unsigned int)0x0123456789abcdefUL);
	FMT_CASE("0123456789abcdef", "%lx", 0x0123456789abcdefUL);
	FMT_CASE("-9223372036854775808", "%ld", -9223372036854775807L - 1);
	FMT_CASE("0x0000000012345678", "%p", (void *)0x12345678UL);

	/*
	 * A conversion the formatter does not implement must be visible rather
	 * than swallowed: its argument cannot be stepped over without knowing
	 * how wide it is, so everything after it would be read from the wrong
	 * place.  Saying so is the only honest option left.
	 */
	FMT_CASE_BAD("q=%q <unsupported conversion, rest dropped>", "q=%q done", 1);

	/* A format ending mid-conversion must not read past the string. */
	FMT_CASE_BAD("end%", "end%");

#undef FMT_CASE_BAD
#undef FMT_CASE
#undef FMT_CHECK

	kputs("UrMach x86-64: ");
	kputdec(checked);
	kputs(" panic format cases, ");
	kputdec(wrong);
	kputs(wrong == 0 ? " wrong\r\n" : " WRONG\r\n");
}

/*
 * #593: a report line that fits comes out whole, and one that does not ends
 * in the mark that says it was cut -- which no report line in a working boot
 * is long enough to show, so it is shown here.
 */
static void line_selftest(void)
{
	static struct line	l;	/* 512 bytes: not on this stack */
	const unsigned		mark = sizeof(LINE_CUT_MARK) - 1;
	unsigned		i, wrong = 0;

	line_start(&l);
	put_s(&l, "window ");
	put_u(&l, 18446744073709551615ULL);
	if (!str_equal(l.b, "window 18446744073709551615") || l.cut)
		wrong++;

	line_start(&l);
	for (i = 0; i < 100; i++)
		put_s(&l, "0123456789");
	put_s(&l, "and more");
	if (!l.cut || l.n != sizeof(l.b) - 1
	    || !str_equal(l.b + l.n - mark, LINE_CUT_MARK))
		wrong++;

	kputs("UrMach x86-64: report lines: one that fits comes out whole, "
	      "one of 1008 characters ends in \"" LINE_CUT_MARK "\" at ");
	kputdec(l.n);
	kputs(wrong == 0 ? " -- 2 cases, 0 wrong (#593)\r\n"
			 : " -- 2 cases, WRONG (#593)\r\n");
}

static void msg_abi_selftest(void)
{
	/*
	 * A message the way one is actually shaped: the fixed part, then the
	 * descriptors.  Declaring it as a structure lets the compiler place
	 * the descriptors, so the check below compares the placement it chose
	 * against the arithmetic the kernel performs to find them.
	 */
	static struct {
		mach_msg_base_t		base;
		mach_msg_descriptor_t	dsc[2];
	} msg;
	union {
		mach_msg_descriptor_t	d;
		volatile unsigned char	b[sizeof(mach_msg_descriptor_t)];
	} u;
	const unsigned n = (unsigned)sizeof(mach_msg_descriptor_t);
	const mach_msg_descriptor_t *walked;
	unsigned at_port, at_ool, at_ool_ports, at_generic;
	unsigned told_ool, told_port;

	kputs("UrMach x86-64: message header ");
	kputdec(sizeof(mach_msg_header_t));
	kputs(" bytes, body ");
	kputdec(sizeof(mach_msg_body_t));
	kputs(", descriptor ");
	kputdec(n);
	kputs(sizeof(mach_msg_header_t) == 24 && sizeof(mach_msg_body_t) == 8
	      && n == 16
	      ? " — the 64-bit layout\r\n"
	      : " — NOT the 64-bit layout, WRONG\r\n");

	msg_bytes_set(u.b, n, 0);
	u.d.port.type = MSG_ABI_MARKER;
	at_port = msg_marker_byte(u.b, n);

	msg_bytes_set(u.b, n, 0);
	u.d.out_of_line.type = MSG_ABI_MARKER;
	at_ool = msg_marker_byte(u.b, n);

	msg_bytes_set(u.b, n, 0);
	u.d.ool_ports.type = MSG_ABI_MARKER;
	at_ool_ports = msg_marker_byte(u.b, n);

	msg_bytes_set(u.b, n, 0);
	u.d.type.type = MSG_ABI_MARKER;
	at_generic = msg_marker_byte(u.b, n);

	kputs("UrMach x86-64: descriptor type byte at ");
	kputdec(at_port);
	kputs(" ");
	kputdec(at_ool);
	kputs(" ");
	kputdec(at_ool_ports);
	kputs(" ");
	kputdec(at_generic);
	kputs(at_port == n - 1 && at_ool == n - 1 && at_ool_ports == n - 1
	      && at_generic == n - 1
	      ? " — all four in the last byte\r\n"
	      : " — the four descriptors DISAGREE, WRONG\r\n");

	/* Zeros, then a non-zero kind: the walk must see the kind. */
	msg_bytes_set(u.b, n, 0);
	u.d.port.name = 0x1234;
	u.d.port.disposition = MACH_MSG_TYPE_MOVE_SEND;
	u.d.port.type = MACH_MSG_OOL_DESCRIPTOR;
	told_ool = u.d.type.type;

	/* Ones, then the kind whose code is zero: the walk must see zero. */
	msg_bytes_set(u.b, n, 0xff);
	u.d.port.type = MACH_MSG_PORT_DESCRIPTOR;
	told_port = u.d.type.type;

	kputs("UrMach x86-64: a port descriptor told the walk ");
	kputdec(told_ool);
	kputs(" and ");
	kputdec(told_port);
	kputs(told_ool == MACH_MSG_OOL_DESCRIPTOR
	      && told_port == MACH_MSG_PORT_DESCRIPTOR
	      ? " — it was heard both ways\r\n"
	      : " — the walk read the WRONG byte\r\n");

	/*
	 * Where the descriptors begin.  The kernel does not look this up: it
	 * takes the address just past the body and calls it the first
	 * descriptor.  If the compiler put them anywhere else, every message
	 * with a descriptor in it is read from four bytes off.
	 */
	walked = (const mach_msg_descriptor_t *)(&msg.base.body + 1);

	kputs("UrMach x86-64: descriptors begin at ");
	kputdec((uint64_t)((const char *)&msg.dsc[0] - (const char *)&msg));
	kputs(", the walk lands ");
	kputdec((uint64_t)((const char *)walked - (const char *)&msg));
	kputs(walked == &msg.dsc[0]
	      && ((uintptr_t)walked % sizeof(void *)) == 0
	      ? " — same place, and aligned like the address it starts with\r\n"
	      : " — the walk and the layout DISAGREE, WRONG\r\n");
}

/*
 * How a port name divides, measured (#413).
 *
 * The split is machine-dependent now, and this target's is not i386's: 22
 * bits of index and 10 of generation, against 24 and 8. The generation is the
 * number of times a slot can be handed out before a name repeats, which is
 * what a task holding a stale name has to lose a race against — so the two
 * bits come off an index whose top four were never reachable (the entry table
 * stops at 484,608 here) and go somewhere they are worth something.
 *
 * What is checked is that the shifts and masks compose: every name the kernel
 * can build must come apart into the index and generation it was built from.
 * A split is three macros that must agree, and they are written in terms of
 * one width precisely so they cannot disagree — this establishes that they
 * do not, rather than that they were meant not to.
 *
 * ⚠️ The other half of the split lives in ipc/ipc_entry.h, which this target
 * does not compile yet: the generation is stored in an entry's bits as well,
 * and a name wider than that field would carry a generation the entry cannot
 * hold. Those checks are static assertions in that header — they run for
 * i386 today and for this target the day the machine-independent tree builds.
 */
static void port_name_selftest(void)
{
	const uint32_t index_max = (1u << (32 - MACH_PORT_GEN_BITS)) - 1;
	unsigned long checked = 0, wrong = 0;

	kputs("UrMach x86-64: a port name is ");
	kputdec(32 - MACH_PORT_GEN_BITS);
	kputs(" bits of index and ");
	kputdec(MACH_PORT_GEN_BITS);
	kputs(" of generation — ");
	kputdec(1u << MACH_PORT_GEN_BITS);
	kputs(" recycles of a slot before a name repeats\r\n");

	/*
	 * Every generation against a spread of indices, and the edges of both
	 * exactly. The stride is prime so it does not walk in step with any
	 * power of two in the masks.
	 */
	for (uint32_t gen = 0; gen <= MACH_PORT_GEN_LOWMASK; gen++) {
		uint32_t gform = gen << MACH_PORT_GEN_SHIFT;

		for (uint32_t i = 0; ; i += 4093) {
			mach_port_t name = MACH_PORT_MAKE(i, gform);

			checked++;
			if (MACH_PORT_INDEX(name) != i
			    || MACH_PORT_GEN(name) != gform)
				wrong++;

			if (i > index_max - 4093)
				break;
		}

		for (uint32_t i = index_max - 1; i <= index_max; i++) {
			mach_port_t name = MACH_PORT_MAKE(i, gform);

			checked++;
			if (MACH_PORT_INDEX(name) != i
			    || MACH_PORT_GEN(name) != gform)
				wrong++;
		}
	}

	kputs("UrMach x86-64: ");
	kputdec(checked);
	kputs(" names taken apart, ");
	kputdec(wrong);
	kputs(wrong == 0 ? " wrong" : " WRONG");

	/*
	 * The two names that are not names. NULL must be what an all-zero pair
	 * makes, and DEAD must sit at the very top of the index space — the
	 * entry table is required to stop below it, so a table that never
	 * reaches the last index can never hand out either by accident.
	 */
	kputs(MACH_PORT_MAKE(0, 0) == MACH_PORT_NULL
	      && MACH_PORT_INDEX(MACH_PORT_DEAD) == index_max
	      ? "; null and dead are outside what a table can reach\r\n"
	      : "; NULL OR DEAD IS REACHABLE from a valid index — WRONG\r\n");
}

static void swapgs_window_selftest(void)
{
	struct trap_paranoid_record outside, inside;
	uint64_t kernel_gs = (uint64_t)(uintptr_t)percpu();
	uint32_t me;
	int had_interrupts, arrived;

	if (!lapic_present()) {
		kputs("UrMach x86-64: no local APIC — the window cannot be arranged\r\n");
		return;
	}

	me = lapic_id();

	/* ---- Outside the window: an ordinary kernel NMI. ---- */
	trap_paranoid_forget();
	trap_expect(T_NMI, TRAP_RESUME_HERE);
	lapic_send_nmi(me);
	arrived = wait_for_paranoid();
	outside = *trap_last_paranoid();

	if (!arrived) {
		kputs("UrMach x86-64: sent myself an NMI and it never came"
		      " — WRONG, the window cannot be tested\r\n");
		return;
	}

	kputs("UrMach x86-64: NMI outside the window, gs ");
	kputhex64(outside.gs_on_entry);
	kputs(" -> ");
	kputhex64(outside.gs_on_dispatch);
	kputs(outside.swapped == 0 && outside.gs_on_entry == kernel_gs
	      && outside.gs_on_dispatch == kernel_gs
	      ? " — left alone, which is the half that must not change\r\n"
	      : " — WRONG, an ordinary NMI exchanged the pair\r\n");

	/* ---- Inside it: ring 0, with the base a user program would have. ---- */
	trap_paranoid_forget();
	trap_expect(T_NMI, TRAP_RESUME_HERE);

	had_interrupts = interrupts_enabled();
	interrupts_disable();

	/*
	 * ⚠️ From here to the restore below, %gs does not point at this
	 * processor's block, and nothing in between may read it — which is the
	 * same rule the real window lives under, so the arrangement is faithful
	 * rather than merely similar.  Interrupts are off for the same reason
	 * they are off there: SYSCALL clears IF through FMASK, so a maskable
	 * vector cannot land in the real window either, and one landing in this
	 * one would take the ordinary path and read the sentinel.
	 */
	wrmsr(MSR_KERNEL_GS_BASE, kernel_gs);
	wrmsr(MSR_GS_BASE, GS_SENTINEL);

	lapic_send_nmi(me);
	arrived = wait_for_paranoid();

	wrmsr(MSR_GS_BASE, kernel_gs);
	wrmsr(MSR_KERNEL_GS_BASE, kernel_gs);

	if (had_interrupts)
		interrupts_enable();

	inside = *trap_last_paranoid();

	if (!arrived) {
		kputs("UrMach x86-64: the NMI in the window never came"
		      " — WRONG\r\n");
		return;
	}

	kputs("UrMach x86-64: NMI inside it, cs ");
	kputhex64(inside.cs);
	kputs(" says ring 0 but gs was ");
	kputhex64(inside.gs_on_entry);
	kputs(", handler ran on ");
	kputhex64(inside.gs_on_dispatch);
	kputs(inside.swapped == 1 && (inside.cs & 3) == 0
	      && inside.gs_on_entry == GS_SENTINEL
	      && inside.gs_on_dispatch == kernel_gs
	      ? " — the base said what the code segment could not\r\n"
	      : " — WRONG, the window was not closed\r\n");
}

static void gdt_layout_selftest(void)
{
	uint64_t kdata = desc_gdt_entry(KERNEL_CS_SELECTOR + 8);
	uint64_t udata = desc_gdt_entry(SYSRET_SELECTOR_BASE + 8);
	uint64_t ucode = desc_gdt_entry(SYSRET_SELECTOR_BASE + 16);

	int kdata_ok = DESC_IS_PRESENT(kdata) && !DESC_IS_CODE(kdata)
		    && DESC_DPL(kdata) == 0;
	int udata_ok = DESC_IS_PRESENT(udata) && !DESC_IS_CODE(udata)
		    && DESC_DPL(udata) == 3;
	int ucode_ok = DESC_IS_PRESENT(ucode) && DESC_IS_CODE(ucode)
		    && DESC_DPL(ucode) == 3 && DESC_IS_LONG(ucode);

	kputs("UrMach x86-64: syscall lands on kernel data (dpl ");
	kputdec(DESC_DPL(kdata));
	kputs("), sysret on user data (dpl ");
	kputdec(DESC_DPL(udata));
	kputs(") and user code (dpl ");
	kputdec(DESC_DPL(ucode));
	/* not judged here (#839) */
	kputs(ucode_ok ? ", 64-bit)" : ", NOT 64-bit)");
	kputs(kdata_ok && udata_ok && ucode_ok
	      ? " — the table suits the arithmetic\r\n"
	      : " — WRONG\r\n");
}

/*
 * The message going the other way.
 *
 * Everything above is the boot processor asking and the others answering,
 * which exercises its command register and their handlers — and says nothing
 * about theirs or about its own.  Those are different pieces of hardware and
 * different code paths, and one of them is the one a processor needs in order
 * to ever initiate a shootdown of its own.  Right now nothing schedules work
 * on an application processor, so nothing has ever needed it; the moment #408
 * lands, everything will.
 *
 * The evidence is deliberately not "a counter went up somewhere".  The
 * function the volunteer sends asks the hardware whether the processor
 * running it is the boot processor, so what is being checked is that the
 * message arrived *there* rather than merely that it arrived.
 */
static void ap_to_bsp_selftest(void)
{
	uint32_t self = (uint32_t) cpu_number();
	uint64_t before = ipi_calls_served(self);
	unsigned reached;

	if (smp_online_count() < 2) {
		kputs("UrMach x86-64: alone — nobody can call back\r\n");
		return;
	}

	reached = smp_ap_call_probe();

	kputs("UrMach x86-64: a processor called back, boot processor ran it ");
	kputdec(reached);
	kputs(" time, served count ");
	kputdec((unsigned)before);
	kputs(" -> ");
	kputdec((unsigned)ipi_calls_served(self));
	kputs(reached == 1 && ipi_calls_served(self) == before + 1
	      ? " — messages travel both ways\r\n"
	      : " — WRONG\r\n");
}

/*
 * The shootdown, and the reason there has to be one.
 *
 * This is the acceptance criterion #407 has been waiting on, and it is the
 * one thing in the pmap that cannot be demonstrated on a single processor —
 * because the failure it prevents is another processor continuing to use a
 * translation that this one has taken away, and with one processor there is
 * no other processor.
 *
 * So the test is an experiment with a control, in three steps.
 *
 *   1. Map an address to a frame holding a recognisable value, and have
 *      every other processor read it.  That is what puts the translation
 *      into their caches; without this step the rest proves nothing,
 *      because there would be nothing stale to find.
 *
 *   2. Point the entry at a different frame, holding a different value, and
 *      tell nobody.  Read it again everywhere.  A processor that still
 *      reports the old value is using a translation that no longer exists —
 *      the bug, reproduced deliberately.
 *
 *   3. Do it properly, with the shootdown, and read once more.
 *
 * The entry is edited by hand rather than through pmap_enter(), and that is
 * deliberate: the verbs will shortly do the shootdown themselves, and a
 * control that went through them would stop being a control the moment they
 * did.  What step 2 needs is a change that genuinely tells nobody.
 *
 * If step 2 comes back clean, this machine did not keep the stale entry —
 * which is a fact about the machine and not a pass.  Emulators differ here, and
 * under KVM a processor that halted between two messages may wake up on another
 * core, its entries gone (#437).  So they are held awake, and the first two
 * steps are taken again, up to SHOOTDOWN_TRIES times, until one of them has
 * kept the old page.  Where none ever does, the third asks nothing, and says so
 * (#1122): it said that every processor had let go of an entry that none was
 * seen to have, in five boots of sixteen.
 */
#define SHOOTDOWN_TRIES	16
#define STALE_WITNESS	0xA1A1A1A1A1A1A1A1ULL
#define FRESH_WITNESS	0xB2B2B2B2B2B2B2B2ULL

struct tlb_probe {
	uint64_t va;
	volatile uint64_t seen[SMP_MAX_CPUS];
};

static void tlb_probe_read(void *arg)
{
	struct tlb_probe *p = arg;

	p->seen[cpu_number()] = *(volatile uint64_t *)(uintptr_t)p->va;
}

/* How many other processors reported `want`, and how many reported anything. */
static unsigned tlb_probe_count(const struct tlb_probe *p, uint64_t want,
				uint32_t self)
{
	unsigned n = 0;

	for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
		if (cpu == self || !smp_is_online(cpu))
			continue;
		if (p->seen[cpu] == want)
			n++;
	}
	return n;
}

static void tlb_shootdown_selftest(void)
{
	static struct tlb_probe probe;
	uint32_t self = (uint32_t) cpu_number();
	unsigned others = smp_online_count() - 1;
	uint64_t old_frame, new_frame;
	uint64_t root = read_cr3() & INTEL_PTE_PFN;
	pt_entry_t *entry;
	unsigned stale, fresh, tries;

	if (others == 0) {
		kputs("UrMach x86-64: alone — a shootdown cannot be tested\r\n");
		return;
	}

	old_frame = boot_frame_alloc();
	new_frame = boot_frame_alloc();
	if (old_frame == 0 || new_frame == 0) {
		kputs("UrMach x86-64: no frames for the shootdown test\r\n");
		return;
	}

	*(volatile uint64_t *)(uintptr_t)phys_to_direct(old_frame) = STALE_WITNESS;
	*(volatile uint64_t *)(uintptr_t)phys_to_direct(new_frame) = FRESH_WITNESS;

	/* Somewhere in the heap region that nothing else has claimed. */
	probe.va = KERNEL_HEAP_BASE + 0x200000ULL;

	if (pmap_enter(pmap_kernel(), probe.va, old_frame,
		       VM_PROT_READ | VM_PROT_WRITE, 0) != PMAP_MAP_OK) {
		kputs("UrMach x86-64: could not map the shootdown probe\r\n");
		return;
	}

	entry = pmap_walk(root, probe.va, 0);
	if (entry == PT_ENTRY_NULL) {
		kputs("UrMach x86-64: the probe lost its entry\r\n");
		return;
	}

	smp_hold_awake(1);
	for (tries = 1;; tries++) {
		/* 1 — everyone walks it, everyone caches it. */
		ipi_call_others(tlb_probe_read, &probe);
		fresh = tlb_probe_count(&probe, STALE_WITNESS, self);

		/* 2 — the control: repoint the entry and tell nobody. */
		*entry = pa_to_pte(new_frame) | (*entry & ~INTEL_PTE_PFN);

		ipi_call_others(tlb_probe_read, &probe);
		stale = tlb_probe_count(&probe, STALE_WITNESS, self);
		if (fresh != others || stale > 0 || tries == SHOOTDOWN_TRIES)
			break;
		*entry = pa_to_pte(old_frame) | (*entry & ~INTEL_PTE_PFN);
		tlb_flush_range(PMAP_NULL, probe.va, PAGE_SIZE_4K);
	}

	/* 3 — now say so. */
	tlb_flush_range(PMAP_NULL, probe.va, PAGE_SIZE_4K);

	kputs("UrMach x86-64: shootdown probe mapped, ");
	kputdec(fresh);
	kputs(" of ");
	kputdec(others);
	kputs(fresh == others ? " processors read it\r\n"
			      : " processors read it — WRONG\r\n");
	kputs("UrMach x86-64: entry repointed silently, ");
	kputdec(stale);
	kputs(" of ");
	kputdec(others);
	kputs(" still saw the old page, at try ");
	kputdec(tries);
	kputs(stale > 0
	      ? " — that is the bug, reproduced\r\n"
	      : " — this machine did not keep it in any, so the control is"
		" inconclusive here\r\n");

	ipi_call_others(tlb_probe_read, &probe);
	fresh = tlb_probe_count(&probe, FRESH_WITNESS, self);
	smp_hold_awake(0);

	kputs("UrMach x86-64: after the shootdown, ");
	kputdec(fresh);
	kputs(" of ");
	kputdec(others);
	kputs(fresh != others
	      ? " see the new page — WRONG\r\n"
	      : stale > 0
	      ? " see the new page — every processor let go of it\r\n"
	      : " see the new page, and none was seen to keep the old one —"
		" NOT ASKED (#1122)\r\n");

	/*
	 * 🔴 Taken down, both frames back (#612).  This was
	 * `pmap_remove(pmap_kernel(), probe.va, PAGE_SIZE_4K)': a size where
	 * the end belongs, an end below the start, so nothing was removed, and
	 * the page stayed in the VM's range for the VM to find.
	 *
	 * ⚠️ The entry goes back to old_frame first.  Step 2 repointed it by
	 * hand, and the pv index still says old_frame is mapped here -- it is
	 * what pmap_enter() recorded.  pmap_remove() strikes from the index the
	 * frame the entry names, so with new_frame there it would look for an
	 * index entry that never existed and leave old_frame's behind.
	 */
	*entry = pa_to_pte(old_frame) | (*entry & ~INTEL_PTE_PFN);
	pmap_remove(pmap_kernel(), probe.va, probe.va + PAGE_SIZE_4K);
	kputs("UrMach x86-64: shootdown probe taken down, ");
	kputs(pmap_walk(root, probe.va, 0) == PT_ENTRY_NULL
	      && pv_count(old_frame) == 0 && pv_count(new_frame) == 0
	      ? "no entry and no index entry left -- both frames go back\r\n"
	      : "WRONG -- an entry or an index entry is left\r\n");
	boot_frame_free(old_frame);
	boot_frame_free(new_frame);
}

/*
 * A user space's full flush keeps the kernel's global entries (#437).
 *
 * A kernel page is cached through its global leaf, the leaf is repointed and
 * nobody is told, and then a user space's full flush runs, tlb_flush_all():
 * the page must still read the old frame, the space's entries alone gone.
 * Reading the old frame is the PASS here, so a TLB that keeps nothing would
 * fail it for nothing -- TCG reloads everything on a CR3 write.  Each question
 * has a control that does all it does but the flush, a CR3 reload in its
 * place, which keeps global entries by architecture (SDM Vol. 3A 253668-093US
 * 5.10.4.1): a round whose control lost the entry asks nothing.  Two
 * questions, the two ways a user space reaches the flush: a space this
 * processor loaded through pmap_activate(), whose request comes here, and one
 * whose root it loaded directly, as the boot self-tests do, which is a space
 * loaded nowhere.  Four rounds each, since a machine under another hypervisor
 * can drop entries now and then: the flush emptying the global entries in
 * every round its control kept them, two at least, is WRONG, in none is a
 * PASS, in some is a machine too unsteady to ask.
 */
#define UF_KVA		(KERNEL_HEAP_BASE + 0x280000ULL)	/* unclaimed at boot */
#define UF_KEPT		0x4b4b4b4b4b4b4b4bULL	/* the old frame: entry kept */
#define UF_LOST		0x4c4c4c4c4c4c4c4cULL	/* the new frame: entry lost */
#define UF_ROUNDS	4

/* Cache the page through `old', then point its leaf at `new' telling nobody. */
static void uf_arm(pt_entry_t *e, uint64_t old, uint64_t new)
{
	*e = pa_to_pte(old) | (*e & ~INTEL_PTE_PFN);
	tlb_flush_range(PMAP_NULL, UF_KVA, PAGE_SIZE_4K);
	(void) *(volatile uint64_t *)(uintptr_t)UF_KVA;
	*e = pa_to_pte(new) | (*e & ~INTEL_PTE_PFN);
}

/*
 * One round: `loaded' says whether the space goes in by pmap_activate() or by
 * its root alone, `flush' whether the question's flush runs or the control's
 * CR3 reload.  Returns whether the page still read the old frame.
 */
static int uf_round(pt_entry_t *e, uint64_t a, uint64_t b, pmap_t u,
		    int loaded, int flush)
{
	uint64_t own = read_cr3(), seen;

	uf_arm(e, a, b);
	if (loaded)
		pmap_activate(u);
	else
		pmap_activate_boot(u);
	if (flush)
		tlb_flush_all(u);
	else
		write_cr3(read_cr3());
	seen = *(volatile uint64_t *)(uintptr_t)UF_KVA;
	if (loaded)
		pmap_activate(pmap_kernel());
	else
		write_cr3(own);
	return seen == UF_KEPT;
}

/*
 * And what the flush costs the kernel, measured rather than argued: 64 kernel
 * pages of their own, a global translation each, read after nothing, after a
 * user space's full flush with the space loaded here and loaded nowhere, and
 * after the kernel's full flush, which empties everything -- the median of 7
 * rounds, in cycles.  A user flush that keeps the global entries costs what
 * nothing costs, one that empties them what the kernel's costs.  Printed, not
 * judged: no threshold here is this test's to choose.
 */
#define UF_COST_KVA	(KERNEL_HEAP_BASE + 0x300000ULL)	/* unclaimed at boot */
#define UF_COST_PAGES	64
#define UF_COST_ROUNDS	7

static void uf_cost_read(void)
{
	unsigned i;

	for (i = 0; i < UF_COST_PAGES; i++)
		(void) *(volatile uint64_t *)(uintptr_t)
			(UF_COST_KVA + (uint64_t) i * PAGE_SIZE_4K);
}

/* `how': 0 nothing, 1 a loaded space's flush, 2 a space loaded nowhere's, 3 the kernel's. */
static uint64_t uf_cost(pmap_t u, int how)
{
	uint64_t own = read_cr3(), t0, t1, v, cycles[UF_COST_ROUNDS];
	int i, j;

	for (i = 0; i < UF_COST_ROUNDS; i++) {
		if (how == 2)
			pmap_activate_boot(u);
		else
			pmap_activate(u);
		uf_cost_read();
		if (how == 1 || how == 2)
			tlb_flush_all(u);
		else if (how == 3)
			tlb_flush_all(PMAP_NULL);
		t0 = rdtsc_ordered();
		uf_cost_read();
		t1 = rdtsc_ordered();
		if (how == 2)
			write_cr3(own);
		else
			pmap_activate(pmap_kernel());
		v = t1 - t0;
		for (j = i; j > 0 && cycles[j - 1] > v; j--)
			cycles[j] = cycles[j - 1];
		cycles[j] = v;
	}
	return cycles[UF_COST_ROUNDS / 2];
}

static void uf_cost_measure(pmap_t u, uint64_t frame)
{
	uint64_t c[4];
	unsigned i, n = 0;
	int how;

	for (i = 0; i < UF_COST_PAGES; i++, n++)
		if (pmap_enter(pmap_kernel(), UF_COST_KVA + (uint64_t) i * PAGE_SIZE_4K,
			       frame, VM_PROT_READ, 0) != PMAP_MAP_OK)
			break;
	if (n == UF_COST_PAGES) {
		for (how = 0; how < 4; how++)
			c[how] = uf_cost(u, how);
		kputs("UrMach x86-64: 64 kernel pages read after nothing, after a"
		      " user space's full flush loaded here and loaded nowhere,"
		      " and after the kernel's full flush: ");
		kputdec(c[0]);
		kputs(", ");
		kputdec(c[1]);
		kputs(", ");
		kputdec(c[2]);
		kputs(" and ");
		kputdec(c[3]);
		kputs(" cycles, median of 7 (#437)\r\n");
	} else
		kputs("UrMach x86-64: the flush's cost not measured — could not map"
		      " its pages (#437)\r\n");
	if (n != 0)
		pmap_remove(pmap_kernel(), UF_COST_KVA,
			    UF_COST_KVA + (uint64_t) n * PAGE_SIZE_4K);
}

static void user_flush_globals_selftest(void)
{
	uint64_t a = boot_frame_alloc(), b = boot_frame_alloc();
	uint64_t root = read_cr3() & INTEL_PTE_PFN;
	pmap_t u = pmap_create(0);
	pt_entry_t *e = PT_ENTRY_NULL;
	unsigned asked[2] = { 0, 0 }, kept[2] = { 0, 0 };
	int mapped = 0, w, i;

	if (a != 0 && b != 0 && u != PMAP_NULL
	    && pmap_enter(pmap_kernel(), UF_KVA, a, VM_PROT_READ | VM_PROT_WRITE,
			  0) == PMAP_MAP_OK) {
		mapped = 1;
		e = pmap_walk(root, UF_KVA, 0);
	}
	kputs("UrMach x86-64: a user space's full flush and the kernel's global"
	      " entries: ");
	if (e == PT_ENTRY_NULL)
		kputs("NOT ASKED — no frames, space or mapping (#437)\r\n");
	else if (!(read_cr4() & CR4_PGE) || !(*e & INTEL_PTE_GLOBAL))
		kputs("NOT ASKED — no global pages here (#437)\r\n");
	else {
		*(volatile uint64_t *)(uintptr_t)phys_to_direct(a) = UF_KEPT;
		*(volatile uint64_t *)(uintptr_t)phys_to_direct(b) = UF_LOST;
		for (w = 0; w < 2; w++)
			for (i = 0; i < UF_ROUNDS; i++)
				if (uf_round(e, a, b, u, w == 0, 0)) {
					asked[w]++;
					kept[w] += uf_round(e, a, b, u, w == 0, 1);
				}
		kputs("the controls kept the entry in ");
		kputdec(asked[0]);
		kputs(" rounds of 4 with the space loaded here and ");
		kputdec(asked[1]);
		kputs(" with it loaded nowhere, the flush in ");
		kputdec(kept[0]);
		kputs(" and ");
		kputdec(kept[1]);
		kputs(" of those");
		kputs(asked[0] < 2 || asked[1] < 2
		      ? " — NOT ASKED, this machine keeps a global entry through a"
			" CR3 reload in fewer than 2 rounds of 4 (#437)\r\n"
		      : kept[0] == 0 || kept[1] == 0
		      ? " — WRONG, a user space's flush emptied the kernel's global"
			" entries (#437)\r\n"
		      : kept[0] == asked[0] && kept[1] == asked[1]
		      ? " — PASS (#437)\r\n"
		      : " — NOT ASKED, kept in some rounds and not in others: the"
			" machine drops entries by itself (#437)\r\n");
		uf_cost_measure(u, a);
	}
	if (e != PT_ENTRY_NULL)
		*e = pa_to_pte(a) | (*e & ~INTEL_PTE_PFN);	/* the frame entered */
	if (mapped)
		pmap_remove(pmap_kernel(), UF_KVA, UF_KVA + PAGE_SIZE_4K);
	if (u != PMAP_NULL)
		pmap_destroy(u);
	if (a != 0)
		boot_frame_free(a);
	if (b != 0)
		boot_frame_free(b);
}

/*
 * The other half of the shootdown: who does NOT get told, and why that is
 * safe (#439).
 *
 * The test above proves a processor that holds a translation is reached.
 * This one proves the complement, which is the claim the narrowing actually
 * rests on: a processor that is skipped is skipped because it CANNOT be
 * holding the mapping — not because a bitmap happened to have a zero in it.
 *
 * 🔑 Those are different statements and only the second is worth anything.  A
 * set that is merely wrong also skips processors; what makes skipping correct
 * is that the address is absent from every space those processors have
 * loaded.  So the test asserts both halves: nobody was interrupted, AND there
 * was nothing for them to discard.
 *
 * The control is the third arm, and without it the first is unreadable: a
 * counter that never moves proves nothing if it could not have moved.  The
 * same address, shot down with PMAP_NULL, must move every counter.
 */
/*
 * #605: a processor that cannot answer, and the cross-call that has to name it.
 *
 * The halt interrupt stops one application processor without an end of
 * interrupt, so it takes no other; a targeted call to it then waits out
 * CPU_SPIN_BUDGET and panics -- and the line before the panic must give its
 * APIC id.  A build option (UROS_PROBE_605_SILENT), off by default: the boot
 * it runs in ends there.
 */
#ifndef	PROBE_605_SILENT
#define	PROBE_605_SILENT	0
#endif

#ifndef	PROBE_605_CALL_COST
#define	PROBE_605_CALL_COST	0
#endif

#if	PROBE_605_SILENT || PROBE_605_CALL_COST
static void silent_noop(void *arg)
{
	(void) arg;
}
#endif

#if	PROBE_605_CALL_COST
/*
 * #605: what a broadcast cross-call costs, in TSC ticks, as five batches and
 * their median -- run once with the answer counters packed eight to a cache
 * line and once with UROS_PROBE_605_PADDED, so the difference is what the
 * sharing costs.  An empty function, so the call is all that is measured.
 */
#define CALL_COST_BATCH	4000

static void call_cost_probe(void)
{
	uint64_t per[5], t0;
	unsigned b, i, j;

	for (i = 0; i < 500; i++)			/* warm up */
		ipi_call_others(silent_noop, 0);

	for (b = 0; b < 5; b++) {
		t0 = rdtsc_ordered();
		for (i = 0; i < CALL_COST_BATCH; i++)
			ipi_call_others(silent_noop, 0);
		per[b] = (rdtsc_ordered() - t0) / CALL_COST_BATCH;
	}
	for (i = 1; i < 5; i++)				/* sort five */
		for (j = i; j > 0 && per[j - 1] > per[j]; j--) {
			uint64_t t = per[j]; per[j] = per[j - 1]; per[j - 1] = t;
		}

	kputs("UrMach x86-64: cross-call cost: a broadcast to ");
	kputdec(smp_online_count() - 1);
	kputs(" processors, TSC ticks each in five batches of ");
	kputdec(CALL_COST_BATCH);
	kputs(":");
	for (b = 0; b < 5; b++) {
		kputs(" ");
		kputdec(per[b]);
	}
	kputs(", median ");
	kputdec(per[2]);
#if	PROBE_605_PADDED
	kputs(" -- answer counters a line each (#605)\r\n");
#else
	kputs(" -- answer counters eight to a line (#605)\r\n");
#endif
}
#endif	/* PROBE_605_CALL_COST */

#if	PROBE_605_SILENT

static void silent_cpu_probe(void)
{
	uint32_t me = (uint32_t) cpu_number();	/* masks are by number (#663) */
	uint64_t others = smp_answering_set();
	unsigned id;

	others &= ~(1ULL << me);
	if (others == 0) {
		kputs("UrMach x86-64: silent processor probe: nobody else to "
		      "silence (#605)\r\n");
		return;
	}

	id = (unsigned) __builtin_ctzll(others);
	kputs("UrMach x86-64: silent processor probe: halting processor ");
	kputdec(id);
	kputs(" (APIC id ");
	kputdec(cpu_to_apic(id));
	kputs("), then cross-calling it -- the panic must name it (#605)\r\n");

	lapic_send_ipi(cpu_to_apic(id), IPI_VECTOR_HALT);	/* #663 */
	for (unsigned i = 0; i < 1000000; i++)
		cpu_pause();			/* let the halt land first */

	ipi_call_mask(1ULL << id, silent_noop, 0);
	kputs("UrMach x86-64: silent processor probe: the call came back "
	      "-- WRONG, a halted processor answered\r\n");
}
#endif	/* PROBE_605_SILENT */

static void tlb_targeted_selftest(void)
{
	pmap_t		u;
	uint64_t	frame;
	uint64_t	va = 0x0000600000000000ULL;	/* lower half, ours */
	uint64_t	before[SMP_MAX_CPUS];
	unsigned	moved, others, i;

	others = smp_online_count() - 1;
	if (others == 0) {
		kputs("UrMach x86-64: alone — a skipped processor cannot be "
		      "tested\r\n");
		return;
	}

	u = pmap_create(0);
	if (u == PMAP_NULL) {
		kputs("UrMach x86-64: no pmap for the targeted shootdown "
		      "test\r\n");
		return;
	}

	frame = boot_frame_alloc();
	if (frame == 0 || pmap_enter(u, va, frame,
				     VM_PROT_READ | VM_PROT_WRITE, 0)
			  != PMAP_MAP_OK) {
		kputs("UrMach x86-64: could not map the targeted probe\r\n");
		pmap_destroy(u);
		return;
	}

	/*
	 * ⚠️ Nobody has run in this space, so nobody can have walked it.  That
	 * is the precondition the whole test is about, and it is asserted
	 * rather than assumed: if some path did load this pmap, the set would
	 * say so and the arms below would be measuring something else.
	 */
	kputs("UrMach x86-64: a space nobody has loaded, its processor set is ");
	kputhex64(u->cpus_using);
	kputs(u->cpus_using == 0 ? " — empty\r\n" : " — WRONG, not empty\r\n");

	for (i = 0; i < SMP_MAX_CPUS; i++)
		before[i] = tlb_flushes_served((uint32_t) i);

	tlb_flush_range(u, va, PAGE_SIZE_4K);

	moved = 0;
	for (i = 0; i < SMP_MAX_CPUS; i++)
		if (tlb_flushes_served((uint32_t) i) != before[i])
			moved++;

	kputs("UrMach x86-64: shootdown on that space interrupted ");
	kputdec(moved);
	kputs(moved == 0 ? " processors — every one was skipped\r\n"
			 : " processors — WRONG, somebody was told\r\n");

	/*
	 * And the reason that was safe, which is a different question from
	 * whether it happened.  Every other processor is running the kernel's
	 * tables; the probe address is not in them.  A translation it cannot
	 * walk is a translation it cannot have cached.
	 */
	kputs("UrMach x86-64: the probe address in the space they DO have "
	      "loaded: ");
	kputs(pmap_walk(pmap_kernel()->root_pa, va, 0) == PT_ENTRY_NULL
	      ? "absent — nothing for them to discard\r\n"
	      : "PRESENT — WRONG, skipping them would have been a bug\r\n");

	/* The control: the same address, told to everybody, must be seen. */
	for (i = 0; i < SMP_MAX_CPUS; i++)
		before[i] = tlb_flushes_served((uint32_t) i);

	tlb_flush_range(PMAP_NULL, va, PAGE_SIZE_4K);

	moved = 0;
	for (i = 0; i < SMP_MAX_CPUS; i++)
		if (tlb_flushes_served((uint32_t) i) != before[i])
			moved++;

	kputs("UrMach x86-64: control — broadcast on the same address reached ");
	kputdec(moved);
	kputs(" of ");
	kputdec(others);
	kputs(moved == others
	      ? " — the counter can see a shootdown, so the zero above is an "
		"observation\r\n"
	      : " — WRONG, the counter cannot see one and the zero above "
		"means nothing\r\n");

	pmap_remove(u, va, va + PAGE_SIZE_4K);	/* an end, not a size (#612) */
	pmap_destroy(u);
	boot_frame_free(frame);		/* #612: nothing left, frame included */
}

/*
 * The proof that the interrupt stack table earns its place.
 *
 * Point the stack pointer at unmapped memory and push.  The push faults,
 * and the CPU tries to deliver that page fault — which means pushing a
 * frame, onto the same broken stack, which fails.  A fault while delivering
 * a fault is a double fault, and this is the ordinary way one happens: not
 * two unrelated bugs, but one bug and a stack that cannot carry the news.
 *
 * Without an interrupt stack table the double fault has the same broken
 * stack, fails the same way, and the machine resets with nothing said.
 * With one, it lands on a stack of its own and can still speak.
 *
 * Necessarily last: a double fault is an abort, with no defined state to
 * resume to, so the report is the end of the boot by design.
 */
static void double_fault_selftest(void)
{
	kputs("UrMach x86-64: breaking the stack on purpose — "
	      "expect a double fault, reported from its own stack\r\n");

	__asm__ volatile("movq %0, %%rsp\n\t"
			 "pushq $0"
			 : : "r"(KERNEL_HEAP_BASE + 0x100000ULL) : "memory");

	kputs("UrMach x86-64: THE PUSH SUCCEEDED, WRONG — the stack was not broken\r\n");
}

/*
 * #659: why the local APIC's mode line says x2APIC mode was wanted -- -2, or
 * an id xAPIC mode cannot name (above LAPIC_XAPIC_ID_MAX) the MADT lists with
 * nobody asking -- and the rest of the line.
 */
static void lapic_mode_by(const char *rest)
{
	uint32_t needed = lapic_x2apic_needed();

	if (needed == 0) {
		kputs("by -2");
	} else {
		kputs("for apic id ");
		kputdec(needed);
		kputs(", which xAPIC mode cannot name,");
	}
	kputs(rest);
}

static void lapic_mode_asked(const char *rest)
{
	uint32_t needed = lapic_x2apic_needed();

	if (needed == 0) {
		kputs("-2 asked for x2APIC");
	} else {
		kputs("apic id ");
		kputdec(needed);
		kputs(" needs x2APIC");
	}
	kputs(rest);
}

/*
 * The descriptor tables, which now belong to a processor rather than to the
 * boot.
 *
 * What used to live here was the boot processor's alone — one table of
 * stacks, loaded once, on the assumption that there would only ever be one
 * processor to load it.  There are up to sixty-four, each of which needs its
 * own, and none of which can take so much as a page fault before it has one.
 * <cpu/desc.h> is where that division of labour is written down.
 */
static void descriptor_tables_init(void)
{
	/*
	 * The boot processor is number 0 from here on, whatever its APIC id
	 * (#663): nothing has indexed a table by processor yet, and the first
	 * thing that does is the line below.
	 */
	smp_number_bsp(cpu_apic_id());
	desc_init_bsp();

	/*
	 * The per-CPU block, from here on (#665): desc_init_bsp() loaded %gs
	 * as a segment register, which zeroed its base, and a %gs based at
	 * zero reads the interrupt vector table.  The boot block holds until
	 * percpu_selftest() moves this processor onto its own page.
	 */
	percpu_activate_boot();

	/*
	 * And silence the legacy interrupt controller in the same breath.
	 *
	 * Not later, when something first enables interrupts — here, the
	 * moment a fault can be reported at all.  The firmware leaves the
	 * 8259 enabled and pointing at vectors 0x08-0x0F, so its timer
	 * arrives as vector 8, and vector 8 is the double fault.  Anything
	 * that runs with interrupts on before this — including the first
	 * excursion into ring 3, which enables them by construction — takes
	 * a working timer interrupt and reports it as the fault a kernel
	 * cannot survive.
	 *
	 * That is not hypothetical: it is where this call used to be, and it
	 * cost an afternoon.  The frame said so, for anyone counting words —
	 * five pushed where six were expected, because an interrupt has no
	 * error code and an exception does.
	 */
	pic_disable();

	kputs("UrMach x86-64: GDT + TSS + IDT installed for cpu ");
	kputdec(cpu_number());
	kputs(", faults are now reported\r\n");
}

/* ------------------------------------------------------------------ */
/*  Entry from boot.S (SysV: %edi = multiboot magic, %esi = info ptr).  */
/* ------------------------------------------------------------------ */
void x86_64_boot(uint32_t magic, uint32_t info)
{
	uint32_t	cmdline_len;

	kputs("UrMach x86-64: reached C in long mode (higher-half)\r\n");

	/* multiboot2 hands off magic 0x36d76289 in %eax — captured by boot.S
	 * before the transition, proving the handoff survived into C. */
	kputs("UrMach x86-64: multiboot magic = ");
	kputhex64(magic);
	kputs("\r\n");

	/*
	 * Keep the loader's structure where later code can reach it, and work
	 * out how much memory this machine has, before anything asks (#453).
	 *
	 * ⚠️ Both are read long after the handoff has gone out of scope --
	 * kern/bootstrap.c wants the modules and the command line,
	 * vm_resident.c wants mem_size -- and both had a value that looked
	 * plausible if this was never called: real_ncpus would stay 1 and
	 * mem_size would stay ZERO, which the machine-independent VM turns
	 * into `atop(0) - vm_page_free_count', an unsigned subtraction going
	 * the wrong way.  A wired-page count near four billion, from a
	 * variable that was defined, documented and never filled in.
	 *
	 * And the command line copied into the kernel's own memory (#688), or
	 * the boot stopped here saying why: a line cut short would answer "not
	 * given" for every flag past the cut, plausibly and wrongly.
	 */
	if ((cmdline_len = mb2_remember(info)) != 0) {
		kputs("UrMach x86-64: the command line is ");
		kputdec(cmdline_len);
		kputs(" bytes, longer than the ");
		kputdec(MB2_CMDLINE_MAX - 1);
		kputs(" this kernel keeps -- halted (#688)\r\n");
		for (;;)
			__asm__ volatile("cli; hlt");
	}
	machine_mem_size_init();

	/* Before anything else that could fault: with no IDT a fault is a
	 * triple fault and a silent reset, so every check below runs
	 * unprotected until this is installed. */
	descriptor_tables_init();
	kputs("UrMach x86-64: boot contract #406 (1/6) complete\r\n");

	pte_selftest();
	pte_update_selftest();
	layout_selftest();
	phys_selftest();
	cpu_selftest();
	memmap_selftest(info);
	framebuffer_selftest(info);
	direct_map_selftest(info);
	walk_selftest();
	bootmem_selftest(info);
	map_selftest();
	protect_unmap_selftest();
	split_selftest();
	pte_split_selftest();
	pmap_selftest();
	ramoops_init();		/* #373: the zone, once the direct map can be split */
	pmap_verbs_selftest();
	pv_selftest(info);
	range_holes_selftest();	/* #847 */
	phys_ops_selftest();
	phys_copy_selftest();
	wx_selftest();
	user_pmap_selftest();
	protect_user_selftest();
	host_vm_info_selftest();

	acpi_selftest(info);
	reset_init();		/* #373: the FADT's reset register, said */
	atomic_selftest();
	reclaim_selftest();

	/*
	 * -p, the merge test's entry 40: a panic before this processor has its
	 * page (#665), at the last moment before it gets it -- where the ACPI
	 * walk's and lapic_init()'s panics come from.  The message holds from
	 * the GDT load on; the backtrace after it walks the frames through the
	 * kernel pmap, which only exists once the self-tests above built it.
	 */
	if (boot_flag('p'))
		panic("early_panic: asked for with -p, before this processor "
		      "has its page (#665)");

	percpu_selftest();
	gdt_layout_selftest();
	syscall_init();
	fpu_init();
	context_selftest();
	thread_state_selftest();
	user_reachable_selftest();
	ring3_selftest();
	cons_selftest();
	fbcons_utf8_selftest();		/* #661 */
	ksym_selftest();
	ioapic_madt_selftest();
	freq_census();
	rulers_selftest();
	tsc_selftest();
	timebase_begin();		/* #318 */
	delay_selftest();
	spin_budget_selftest();
	rulers_kept_selftest();
	timer_selftest();
	pci_cfg_selftest();
	pci_cap_selftest();
	pci_tree_selftest();		/* #610 */
	pci_acs_selftest();		/* #1181 */
	/*
	 * #598: the I/O APIC is masked before remapping can be turned on, so
	 * whatever the firmware left routed never reaches an engine that
	 * remaps, and turning it on can read every pin and find none routed
	 * yet.  ioapic_selftest() says what was found.
	 */
	(void) ioapic_init();

	/*
	 * xAPIC or x2APIC mode, decided once the DMAR has been read -- the
	 * discovery reads its opt-out, and iommu_selftest() asks again to be
	 * answered from what was recorded -- and before any remapping engine
	 * is written, since the mode is part of what an engine is given (#659).
	 */
	(void) iommu_discover();
	lapic_plan_mode();
	iommu_selftest();

	/*
	 * And the switch the plan says, before any other processor is started
	 * in it (#659).
	 */
	lapic_choose_mode();
	switch (lapic_mode()) {
	case LAPIC_MODE_XAPIC:
		kputs("UrMach x86-64: local apic in xAPIC mode: x2APIC not asked for, and xAPIC mode names every id the MADT lists (#659)\r\n");
		break;
	case LAPIC_MODE_X2APIC_KEPT:
		kputs("UrMach x86-64: local apic in x2APIC mode, kept as the firmware left it (#659)\r\n");
		break;
	case LAPIC_MODE_X2APIC_KEPT_OPTED_OUT:
		kputs("UrMach x86-64: local apic in x2APIC mode, kept as the firmware left it, though its DMAR asks for no x2APIC -- said, not resolved (#659)\r\n");
		break;
	case LAPIC_MODE_X2APIC_TURNED_ON:
		kputs("UrMach x86-64: local apic in x2APIC mode, turned on ");
		lapic_mode_by(" under a hypervisor (#659)\r\n");
		break;
	case LAPIC_MODE_X2APIC_TURNED_ON_REMAPPED:
		kputs("UrMach x86-64: local apic in x2APIC mode, turned on ");
		lapic_mode_by(" with interrupts remapped to 32-bit ids (#659)\r\n");
		break;
	case LAPIC_MODE_X2APIC_ABSENT:
		kputs("UrMach x86-64: local apic in xAPIC mode: ");
		lapic_mode_asked(", and CPUID offers none (#659)\r\n");
		break;
	case LAPIC_MODE_X2APIC_OPTED_OUT:
		kputs("UrMach x86-64: local apic in xAPIC mode: ");
		lapic_mode_asked(", and the DMAR asks for none (#659)\r\n");
		break;
	case LAPIC_MODE_X2APIC_NOT_ON_METAL:
		kputs("UrMach x86-64: local apic in xAPIC mode: ");
		lapic_mode_asked(", which on bare metal needs interrupts remapped"
				 " to 32-bit ids, and they are not (SDM 13.12.6)"
				 " (#659)\r\n");
		break;
	}
	msi_selftest();
	msix_table_selftest();
	msi_plain_selftest();	/* #977 */
	ioapic_selftest();
	ioapic_level_selftest();
	spl_selftest();
	intr_nest_selftest();
	lock_cost_bench();
	device_master_irq_selftest();
	panic_format_selftest();
	line_selftest();
	msg_abi_selftest();
	port_name_selftest();
	swapgs_window_selftest();
	external_vectors_selftest();
	self_ipi_selftest();
	ipi_init();
	{
		unsigned left = smp_number_cpus();
		unsigned up = smp_start_others();

		kputs("UrMach x86-64: woke ");
		kputdec(smp_woken_count());
		kputs(" processors, ");
		kputdec(up);
		kputs(" reported in — ");
		kputdec(smp_online_count());
		kputs(" online");
		if (smp_woken_count() + 1 < smp_cpu_count()) {
			kputs(", ");
			kputdec(smp_cpu_count() - 1 - smp_woken_count());
			kputs(" not woken, their ids above what xAPIC mode names"
			      " (#659)");
		}
		if (left != 0) {
			kputs(", ");
			kputdec(left);
			kputs(" more left out past the table of 64 (#663)");
		}
		/*
		 * #1122: and one that was sent for and never came is no smaller
		 * machine.  Every count from here on is of the ones that came,
		 * the scheduler's own among them, and every test that needs a
		 * second processor says that it has none to ask with: at two,
		 * with one silent, the boot passed.
		 */
		if (up < smp_woken_count())
			kputs(" -- WRONG: a processor was woken and never "
			      "reported in (#1122)");
		kputs("\r\n");

		/*
		 * Now, and not earlier: real_ncpus is what was FOUND, and
		 * until the others have reported in there is nothing to count
		 * (#453).
		 */
		machine_real_ncpus_init();

		/*
		 * And register them as slots, which is a different claim from
		 * counting them: the count tells the scheduler when the
		 * machine is up, the slots are what start_kernel_threads()
		 * walks to give each processor an idle thread (#461).
		 */
		machine_slots_init();

		/*
		 * Number and APIC id, both: the number is what every table
		 * here is indexed by, the id what the hardware answers to, and
		 * a processor that stays silent is named by both (#663).
		 */
		if (smp_cpu_count() > 1) {
			kputs("UrMach x86-64:   awake, number:apic id:");
			for (unsigned cpu = 1; cpu < smp_cpu_count(); cpu++) {
				kputs(" ");
				kputdec(cpu);
				kputs(":");
				kputdec(cpu_to_apic(cpu));
				if (!smp_wakeable(cpu))
					kputs("(not woken)");
				else if (!smp_is_online(cpu))
					kputs("(silent)");
			}
			kputs("\r\n");
		}

		/*
		 * #659: and each in the boot processor's APIC mode from the
		 * moment it could report a fault (ap_start_c()), where a report
		 * would otherwise have touched the other mode's registers.
		 */
		if (up != 0) {
			unsigned late = smp_ap_mode_late();

			kputs("UrMach x86-64:   ");
			kputdec(late <= up ? up - late : 0);
			kputs(" of ");
			kputdec(up);
			kputs(late == 0
			      ? " in the boot processor's apic mode from their first"
				" reportable fault on (#659)\r\n"
			      : " in the boot processor's apic mode from their first"
				" reportable fault on — WRONG, a fault reported"
				" before the switch reads the other mode's"
				" registers (#659)\r\n");
		}
	}

	ipi_selftest();
	ap_to_bsp_selftest();
	tlb_shootdown_selftest();
	tlb_targeted_selftest();
	user_flush_globals_selftest();
#if	PROBE_605_CALL_COST
	call_cost_probe();
#endif
#if	PROBE_605_SILENT
	silent_cpu_probe();
#endif
	smp_timer_selftest();
	irq_reach_selftest();

	wx_enforcement_selftest();
	trap_vectors_selftest();
	trap_entry_test();
	control_regs_selftest();
	syscall_msrs_selftest();	/* #781 */
	global_split_selftest();
	pcid_selftest();

	/*
	 * The double-fault self-test is TERMINAL, and that is why it is behind
	 * a flag rather than in the ordinary path (#458).
	 *
	 * It breaks the stack deliberately, so the fault lands on its own IST
	 * and can be reported at all.  There is nothing to return to
	 * afterwards: the stack it was using no longer exists, and the run ends
	 * in `no handler — halted', which is the success terminator the harness
	 * looks for.
	 *
	 * setup_main() below does not return either.  Two endings cannot share
	 * one boot, so they are two boots -- `-D' runs this one, and the second
	 * GRUB entry gives it.  The coverage is not lost, it has moved into a
	 * run of its own.
	 *
	 * ⚠️ Making this test survivable is real and belongs to #409: the
	 * handler would have to reset rsp to a known-good stack and resume,
	 * which is a different thing from the expect/resume mechanism the other
	 * trap probes use, because those still have the stack they faulted on.
	 */
	if (boot_flag('D')) {
		double_fault_selftest();
		panic("double_fault_selftest returned");
	}

	/*
	 * Into the machine-independent kernel (#458).
	 *
	 * Everything above this line is this machine proving it works: paging,
	 * traps, the other processors, the timers, the syscall entry.  Below it
	 * is the kernel those things exist to run, and it has never executed an
	 * instruction on this machine -- #453 linked it and stopped there,
	 * deliberately, because linking says every name was defined by somebody
	 * and nothing about whether the definition is right.
	 *
	 * setup_main() does not return: it ends by launching the first thread.
	 * The halt loop that used to be here is gone rather than left after the
	 * call, because code after a call that cannot return is a claim that it
	 * can.
	 *
	 * ⚠️ Its contract is "running in virtual memory, on the interrupt
	 * stack, with master_cpu set".  All three hold here: paging has been on
	 * since long before C, master_cpu is 0 from x86_64/cpu/model.c, and
	 * this is the boot stack the trampoline set up.
	 */
	/*
	 * -C: measure the scheduler clock before entering the kernel (#459).
	 *
	 * Here rather than inside the kernel because the kernel does not live
	 * long enough to be measured: it stops at bootstrap_create (#422)
	 * within a few milliseconds of starting its first thread, which is
	 * less than one tick.  A rate cannot be read from a run that ends
	 * before the second sample.
	 */
	if (boot_flag('C')) {
		int was_on = interrupts_enabled(), now;
		int32_t level_was = (int32_t) percpu_preempt_level(), level;

		clock_event_init(LAPIC_TIMER_VECTOR);
		clock_event_burnin(2);

		/*
		 * #612: asked here, by the caller, and not by the burn-in of
		 * itself.  The burn-in returned with interrupts off whatever
		 * it was given, and nothing said so until a cross-call at more
		 * than one processor stopped the boot inside setup_main().
		 */
		now = interrupts_enabled();
		kputs("UrMach x86-64: the burn-in found interrupts ");
		kputs(was_on ? "on" : "off");
		kputs(" and left them ");
		kputs(now ? "on" : "off");
		kputs(now == was_on
		      ? ", as it found them (#612)\r\n"
		      : " -- WRONG, it must give back the state it was given "
			"(#612)\r\n");

		/*
		 * #718: and the preemption level as it found it.  The level is
		 * the processor's, not a thread's, and percpu_activate() carries
		 * the boot block's into processor 0's own page, so whatever the
		 * burn-in leaves stays for the rest of the boot -- and while it
		 * is not 0, trap.c refuses processor 0 every preemption in
		 * kernel mode.
		 */
		level = (int32_t) percpu_preempt_level();
		kputs("UrMach x86-64: the burn-in found the preemption level"
		      " at ");
		if (level_was < 0)
			kputc('-');
		kputdec(level_was < 0 ? -(int64_t) level_was : level_was);
		kputs(" and left it at ");
		if (level < 0)
			kputc('-');
		kputdec(level < 0 ? -(int64_t) level : level);
		kputs(level == level_was
		      ? ", as it found it (#718)\r\n"
		      : " -- WRONG, its handler must give back only what it "
			"took (#718)\r\n");
	}

	kputs("UrMach x86-64: entering setup_main (#458)\r\n");
	setup_main();

	panic("setup_main returned");
}
