/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * x86-64 machine register access: control registers, MSRs, CPUID.
 *
 * Shared plumbing rather than one contract's property — the pmap needs
 * EFER and CR3, the trap path will need CR2, the protection posture needs
 * CR4, and the KPTI decision of ch.11 §11.6 is a CPUID query.  It lives in
 * cpu/ so none of them owns it.
 *
 * Assembly includes this too, for the numbers rather than the accessors: an
 * entry path that reads an MSR before it has a stack cannot call anything,
 * and a register number written out a second time in a .S file is a number
 * that will disagree with this one eventually.  So the constants are outside
 * the __ASSEMBLER__ guards and everything that generates code is inside.
 */

#ifndef _X86_64_CPU_REGS_H_
#define _X86_64_CPU_REGS_H_

#ifndef __ASSEMBLER__

#include <stdint.h>

/* ------------------------------------------------------------------ */
/*  Port I/O                                                            */
/* ------------------------------------------------------------------ */
/*
 * ⚠️ "memory" in every clobber list, added by #457 and not decoration.  An I/O
 * access is an event outside the processor; without it the compiler is free to
 * move an ordinary load or store across one, which for a device register
 * sequence is not a reordering of instructions but a reordering of what the
 * device was told.  The two below were written without it and the widths added
 * beside them would have inherited the omission.
 *
 * 🔑 The word and long widths are here rather than in a pio.h of their own.
 * i386 has a 250-line <i386/pio.h> because it also carries a string-instruction
 * interface -- linb, loutb and eleven relatives -- that nothing on this target
 * calls; a second file would have been a second place to look for inb, which
 * is how the seven copies of nostdlib_stubs.c happened.
 */
static inline void outb(uint16_t port, uint8_t val)
{
	__asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port)
{
	uint8_t r;
	__asm__ volatile("inb %1, %0" : "=a"(r) : "Nd"(port) : "memory");
	return r;
}

static inline void outw(uint16_t port, uint16_t val)
{
	__asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint16_t inw(uint16_t port)
{
	uint16_t r;
	__asm__ volatile("inw %1, %0" : "=a"(r) : "Nd"(port) : "memory");
	return r;
}

static inline void outl(uint16_t port, uint32_t val)
{
	__asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint32_t inl(uint16_t port)
{
	uint32_t r;
	__asm__ volatile("inl %1, %0" : "=a"(r) : "Nd"(port) : "memory");
	return r;
}

#endif	/* __ASSEMBLER__ */

/* ------------------------------------------------------------------ */
/*  Control registers                                                   */
/* ------------------------------------------------------------------ */
#define CR0_MP		(1UL << 1)	/* monitor coprocessor              */
#define CR0_EM		(1UL << 2)	/* set: no FPU, emulate it          */
#define CR0_TS		(1UL << 3)	/* the lazy-FPU trap; not used here */
#define CR0_NE		(1UL << 5)	/* x87 errors are #MF, not FERR#    */
#define CR0_WP		(1UL << 16)	/* kernel honours read-only pages   */
#define CR0_NW		(1UL << 29)	/* not-write-through; 0 with CD=1   */
#define CR0_CD		(1UL << 30)	/* caches disabled, no-fill mode    */
#define CR0_PG		(1UL << 31)	/* paging enabled                   */

#define CR4_PAE		(1UL << 5)	/* physical address extension       */
#define CR4_PGE		(1UL << 7)	/* global pages enabled             */
#define CR4_FSGSBASE	(1UL << 16)	/* ring 3 may write its own bases   */
#define CR4_OSFXSR	(1UL << 9)	/* FXSAVE/FXRSTOR and SSE usable    */
#define CR4_OSXMMEXCPT	(1UL << 10)	/* SIMD errors raise #XF, not #UD   */
#define CR4_PCIDE	(1UL << 17)	/* process-context identifiers      */
#define CR4_OSXSAVE	(1UL << 18)	/* XSAVE and XCR0 usable            */
#define CR4_SMEP	(1UL << 20)	/* no kernel execute of user pages  */
#define CR4_SMAP	(1UL << 21)	/* no kernel access of user pages   */

/*
 * The two the kernel chooses on every processor and used to inherit on the
 * boot one from the firmware (#669), and the rest of CR4 as SDM Vol. 3A
 * (253668-093US) §2.5 lists it, so that #639's census names whatever bit it
 * meets.
 */
#define CR4_DE		(1UL << 3)	/* DR4/DR5 raise #UD, not alias     */
#define CR4_MCE		(1UL << 6)	/* machine checks raise #MC         */
#define CR4_VME		(1UL << 0)
#define CR4_PVI		(1UL << 1)
#define CR4_TSD		(1UL << 2)
#define CR4_PSE		(1UL << 4)
#define CR4_PCE		(1UL << 8)
#define CR4_UMIP	(1UL << 11)
#define CR4_LA57	(1UL << 12)
#define CR4_VMXE	(1UL << 13)
#define CR4_SMXE	(1UL << 14)
#define CR4_KL		(1UL << 19)
#define CR4_PKE		(1UL << 22)
#define CR4_CET		(1UL << 23)
#define CR4_PKS		(1UL << 24)
#define CR4_UINTR	(1UL << 25)
#define CR4_LASS	(1UL << 27)
#define CR4_LAM_SUP	(1UL << 28)
#define CR4_FRED	(1UL << 32)

#ifndef __ASSEMBLER__

static inline uint64_t read_cr0(void)
{
	uint64_t v;
	__asm__ volatile("mov %%cr0, %0" : "=r"(v));
	return v;
}

static inline void write_cr0(uint64_t v)
{
	__asm__ volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

/* The faulting address, set by the CPU on a page fault. */
static inline uint64_t read_cr2(void)
{
	uint64_t v;
	__asm__ volatile("mov %%cr2, %0" : "=r"(v));
	return v;
}

/* Physical address of the PML4, plus flags in the low bits. */
static inline uint64_t read_cr3(void)
{
	uint64_t v;
	__asm__ volatile("mov %%cr3, %0" : "=r"(v));
	return v;
}

/*
 * Writing CR3 invalidates at least what SDM Vol. 3A 253668-093US 5.10.4.1
 * requires of it: without PCID, every non-global TLB entry and every
 * paging-structure-cache entry; with CR4.PCIDE set, the same for the PCID it
 * names, and with bit 63 set nothing.  The paging-structure caches are what
 * collect's freed tables rely on (vminit.c, step 5), and the handler's
 * whole-PCID reload (tlb.c).
 * That is a floor, not a promise: the same section lets the processor also
 * invalidate global entries, other PCIDs' entries, and entries when bit 63 is
 * set, so an entry kept across a load is never something correctness rests on.
 */
static inline void write_cr3(uint64_t v)
{
	__asm__ volatile("mov %0, %%cr3" : : "r"(v) : "memory");
}

/*
 * Drop the TLB entry for one address — the surgical alternative to
 * reloading CR3.  Required whenever an existing entry changes; a mapping
 * that was not present before has nothing cached to drop, but doing it
 * unconditionally costs one instruction and removes a subtle case.
 *
 * This handles the local CPU only.  Making a change visible to the others
 * is a shootdown, which is its own problem later in this contract.
 */
static inline void invlpg(uint64_t va)
{
	__asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
}

/*
 * Tell the CPU it is spinning on a lock rather than doing work.
 *
 * It is a hint with real effects: it lets a hyperthreaded sibling have the
 * pipeline instead of losing it to a loop that computes nothing, and it
 * avoids the memory-order violation penalty a tight read loop pays when the
 * line it is watching finally changes under it.  Not decoration — a spin
 * loop without it is slower and steals from the thread doing the work the
 * spinner is waiting for.
 */
static inline void cpu_pause(void)
{
	__asm__ volatile("pause" ::: "memory");
}

/*
 * How many cpu_pause() turns a wait for another processor gets before it gives
 * up and says so (#604).
 *
 * A count, not a time.  The architecture gives a pause no duration, and what it
 * lasts depends on the processor, on what runs it, and on the clock.  On one
 * machine a hundred thousand took 26.8 million TSC ticks under KVM and 113.6
 * million under QEMU's TCG with the cores at 1.4 GHz, and about 9.2 and 42
 * million at 4.0 GHz: the same budget lasted about 36 or 152 seconds at the
 * low clock and 12 or 56 at the high one (#604).  It bounds "never", not a
 * delay.  Every loop that uses it leaves the moment its answer arrives, and
 * the count matters only when the answer is not coming.  The boot prints what
 * it lasts where it runs (spin_budget_selftest() in boot_c.c).
 *
 * One number, because nothing chose two.  These waits counted to 400000000 or
 * to 200000000.  The smaller was written first, for the processors arriving
 * (#438), with no reason given.  The larger came the same day, for the
 * cross-call, with one: a processor deep in a fault report can take a long
 * time to answer.  Every later wait copied one or the other.  The larger is
 * kept for its reason, and because its only price is paid when something has
 * already gone wrong.
 */
#define CPU_SPIN_BUDGET		400000000ULL

/*
 * Whether this processor will take an interrupt, and the two ways to change
 * the answer.
 *
 * The memory clobbers are not decoration.  Enabling interrupts is a point
 * after which a handler may run and observe anything this code has written,
 * and disabling them is a point before which it must not — so neither may
 * have loads or stores moved across it by the compiler.  The processor's own
 * ordering is a separate question, and one x86 mostly answers for us.
 */
static inline void interrupts_enable(void)
{
	__asm__ volatile("sti" ::: "memory");
}

static inline void interrupts_disable(void)
{
	__asm__ volatile("cli" ::: "memory");
}

#endif	/* __ASSEMBLER__ */

#define RFLAGS_IF	(1UL << 9)

/*
 * The resume flag, which suppresses instruction breakpoints for exactly one
 * instruction and is then cleared by the processor.  It is what a debug
 * exception handler sets in the flags it is returning to when it means to
 * resume at the instruction that trapped, rather than trap on it again.
 */
#define RFLAGS_RF	(1UL << 16)

/*
 * Alignment check at ring 3, and — the reason it is named here — the bit
 * that switches SMAP off for the code that sets it (#468).  STAC sets it,
 * CLAC clears it, and the processor leaves it alone on a fault, which is
 * why a trap taken inside a bracketed copy has to put it back.
 */
#define RFLAGS_AC	(1UL << 18)

/*
 * Direction flag: the string instructions step backward when it is set, and
 * the System V ABI has it clear on entry, so the kernel assumes it clear --
 * which a trap or interrupt gate does not guarantee (#792).
 */
#define RFLAGS_DF	(1UL << 10)

#ifndef __ASSEMBLER__

static inline uint64_t read_rflags(void)
{
	uint64_t flags;

	__asm__ volatile("pushfq; popq %0" : "=r"(flags) :: "memory");
	return flags;
}

static inline int interrupts_enabled(void)
{
	return (read_rflags() & RFLAGS_IF) != 0;
}

/*
 * CR3 under CR4.PCIDE (#412).  The low twelve bits are the PCID, and bit 63 on
 * a load says "keep this PCID's entries" -- it is never stored, so CR3 never
 * reads back with it.
 */
#define CR3_PCID_MASK	0xfffULL
#define CR3_NOFLUSH	(1ULL << 63)

/*
 * INVPCID (#412), the four invalidation types the SDM defines.  Only where
 * cpu_has_invpcid() said yes: the opcode faults elsewhere.
 */
#define INVPCID_ADDRESS		0	/* one address, one PCID          */
#define INVPCID_CONTEXT		1	/* one PCID, global entries kept  */
#define INVPCID_ALL_GLOBAL	2	/* every PCID, global entries too */
#define INVPCID_ALL		3	/* every PCID, global entries kept */

static inline void invpcid(uint64_t type, uint64_t pcid, uint64_t va)
{
	struct { uint64_t pcid, va; } desc = { pcid, va };

	__asm__ volatile("invpcid %0, %1" : : "m"(desc), "r"(type) : "memory");
}

static inline uint64_t read_cr4(void)
{
	uint64_t v;
	__asm__ volatile("mov %%cr4, %0" : "=r"(v));
	return v;
}

static inline void write_cr4(uint64_t v)
{
	__asm__ volatile("mov %0, %%cr4" : : "r"(v) : "memory");
}

#endif	/* __ASSEMBLER__ */

/* ------------------------------------------------------------------ */
/*  Debug registers                                                     */
/* ------------------------------------------------------------------ */
/*
 * DR0 holds an address and DR7 says what to do about it.  The one
 * combination used here is the simplest: break when the instruction at that
 * address is about to execute, which is a fault reported *before* it runs —
 * the only kind that can be aimed at an instruction and observe the state
 * that instruction was going to change.
 *
 * R/W0 and LEN0 are both zero for that case, which is why neither appears
 * below: an execution breakpoint has no length and no direction.  Bit 10 is
 * reserved and must be written as one.
 */
#define DR7_L0			(1UL << 0)	/* DR0 armed         */
#define DR7_RESERVED_ONE	(1UL << 10)
#define DR7_EXEC_DR0		(DR7_L0 | DR7_RESERVED_ONE)

/*
 * And the same for the other three, because a debugger wants more than one
 * (#428).  L<n> is bit 2n; the type and length fields for slot n sit at bits
 * 16+4n and 18+4n, and both are zero for an execution breakpoint -- which is
 * why the arming below writes only the enable bits.
 *
 * ⚠️ FOUR, and that is the hardware's number, not a policy.  A debugger that
 * silently accepted a fifth would be arming nothing and reporting success.
 */
#define DR_COUNT		4
#define DR7_LOCAL(n)		(1UL << (2 * (n)))

/* DR6 says which one fired.  Bit n for slot n. */
#define DR6_HIT(n)		(1UL << (n))

/*
 * The rest of DR6, and the debug registers as a reset leaves them (#742;
 * Intel SDM 325462-093US, Vol. 3B 20.2.3-20.2.4, Vol. 3A Table 12-1).
 *
 * ⚠️ BLD and RTM say their condition when CLEAR, and a debug exception never
 * sets them again: a DR6 written as zero makes the next exception read as a
 * bus lock inside a transaction.  The SDM's word is to load DR6 with its
 * reset value, FFFF0FF0H, before returning.
 *
 * DR7's enables are L0-L3 and G0-G3, bits 0 to 7: with none of them set,
 * nothing is armed, whatever the rest of DR7 holds.
 */
#define DR6_BLD			(1UL << 11)	/* clear: a bus lock */
#define DR6_BD			(1UL << 13)	/* a debug register accessed */
#define DR6_BS			(1UL << 14)	/* single step */
#define DR6_BT			(1UL << 15)	/* task switch */
#define DR6_RTM			(1UL << 16)	/* clear: inside an RTM region */
#define DR6_RESET		0xffff0ff0UL
#define DR7_RESET		DR7_RESERVED_ONE
#define DR7_ENABLES		0xffUL

/*
 * What slot n watches, and how wide (#428).
 *
 * R/W is two bits at 16+4n and LEN two bits at 18+4n.  The encodings are the
 * architecture's and are not guessable: LEN 0b10 means EIGHT bytes and 0b11
 * means four, which is the one pair in this file worth reading twice.
 *
 * ⚠️ An execution breakpoint must have R/W and LEN both zero.  Any other
 * length with R/W = 0 is undefined behaviour, not a wider breakpoint.
 */
#define DR7_RW_SHIFT(n)		(16 + 4 * (n))
#define DR7_LEN_SHIFT(n)	(18 + 4 * (n))

#define DR7_RW_EXEC		0UL
#define DR7_RW_WRITE		1UL
#define DR7_RW_ACCESS		3UL	/* read or write, but not fetch */

#define DR7_LEN_1		0UL
#define DR7_LEN_2		1UL
#define DR7_LEN_8		2UL
#define DR7_LEN_4		3UL

/*
 * ⚠️ DR6 is sticky: the processor sets the bit for the breakpoint that fired
 * and never clears it again.  A handler that does not clear it leaves the
 * next debug exception describing this one as well.
 */
#ifndef __ASSEMBLER__

static inline void write_dr0(uint64_t v)
{
	__asm__ volatile("mov %0, %%dr0" : : "r"(v));
}

static inline void write_dr7(uint64_t v)
{
	__asm__ volatile("mov %0, %%dr7" : : "r"(v) : "memory");
}

static inline void write_dr6(uint64_t v)
{
	__asm__ volatile("mov %0, %%dr6" : : "r"(v));
}

static inline uint64_t read_dr7(void)
{
	uint64_t v;

	__asm__ volatile("mov %%dr7, %0" : "=r"(v));
	return v;
}

static inline uint64_t read_dr0(void)
{
	uint64_t v;

	__asm__ volatile("mov %%dr0, %0" : "=r"(v));
	return v;
}

static inline uint64_t read_dr6(void)
{
	uint64_t v;

	__asm__ volatile("mov %%dr6, %0" : "=r"(v));
	return v;
}

static inline void write_dr(unsigned n, uint64_t v)
{
	switch (n) {
	case 0: __asm__ volatile("mov %0, %%dr0" : : "r"(v)); break;
	case 1: __asm__ volatile("mov %0, %%dr1" : : "r"(v)); break;
	case 2: __asm__ volatile("mov %0, %%dr2" : : "r"(v)); break;
	case 3: __asm__ volatile("mov %0, %%dr3" : : "r"(v)); break;
	default: break;
	}
}

static inline uint64_t read_dr(unsigned n)
{
	uint64_t v = 0;

	switch (n) {
	case 0: __asm__ volatile("mov %%dr0, %0" : "=r"(v)); break;
	case 1: __asm__ volatile("mov %%dr1, %0" : "=r"(v)); break;
	case 2: __asm__ volatile("mov %%dr2, %0" : "=r"(v)); break;
	case 3: __asm__ volatile("mov %%dr3, %0" : "=r"(v)); break;
	default: break;
	}
	return v;
}

#endif	/* __ASSEMBLER__ */

/* ------------------------------------------------------------------ */
/*  Model-specific registers                                            */
/* ------------------------------------------------------------------ */
#define MSR_EFER		0xC0000080

/*
 * The segment bases that long mode keeps in MSRs rather than in descriptors.
 *
 * ⚠️ Loading %fs or %gs as a segment register zeroes the corresponding base,
 * so these must be written after any such load, not before.
 *
 * IA32_KERNEL_GS_BASE is the other half of the pair swapgs exchanges with
 * IA32_GS_BASE: the kernel's per-CPU pointer is parked there while user code
 * runs, and one instruction on entry brings it back.
 */
#define MSR_FS_BASE		0xC0000100
#define MSR_GS_BASE		0xC0000101
#define MSR_KERNEL_GS_BASE	0xC0000102

#define EFER_SCE	(1UL << 0)	/* SYSCALL/SYSRET enabled (#411)     */
#define EFER_LME	(1UL << 8)	/* long mode enabled  (boot.S sets)  */
#define EFER_LMA	(1UL << 10)	/* long mode active   (read-only)    */
#define EFER_NXE	(1UL << 11)	/* execute-disable bit is usable     */

#ifndef __ASSEMBLER__

/*
 * Write back and invalidate every cache line, which is a heavy instruction and
 * has exactly one caller here: the sequence for changing a memory-type
 * register (#568).  The caches must not be left holding lines under the old
 * type while the new one is installed.
 */
static inline void wbinvd(void)
{
	__asm__ volatile("wbinvd" : : : "memory");
}

static inline uint64_t rdmsr(uint32_t msr)
{
	uint32_t lo, hi;

	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t val)
{
	__asm__ volatile("wrmsr"
			 : : "c"(msr), "a"((uint32_t)val),
			     "d"((uint32_t)(val >> 32)));
}

/* ------------------------------------------------------------------ */
/*  CPUID                                                               */
/* ------------------------------------------------------------------ */
static inline void cpuid_count(uint32_t leaf, uint32_t subleaf,
			       uint32_t *a, uint32_t *b,
			       uint32_t *c, uint32_t *d)
{
	__asm__ volatile("cpuid"
			 : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
			 : "a"(leaf), "c"(subleaf));
}

static inline void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b,
			 uint32_t *c, uint32_t *d)
{
	cpuid_count(leaf, 0, a, b, c, d);
}

/*
 * 1 GiB pages are an *optional* feature — unlike 2 MiB pages, which every
 * x86-64 part has.  Every modern CPU reports it, but the direct map has to
 * ask rather than assume: discovering its absence by triple-fault on an old
 * machine is not a diagnosis.
 *
 * The leaf itself is optional too, so check the highest extended leaf the
 * CPU implements before reading it.
 */
static inline int cpu_has_1gb_pages(void)
{
	uint32_t a, b, c, d;

	cpuid(0x80000000, &a, &b, &c, &d);
	if (a < 0x80000001)
		return 0;

	cpuid(0x80000001, &a, &b, &c, &d);
	return (d & (1U << 26)) != 0;		/* PDPE1GB */
}

/*
 * A 128-bit compare-exchange, which i386 has no equivalent of at all: it is
 * what lets a pointer and a counter be swapped as one word, and so what
 * makes an ABA-safe lock-free structure possible without packing the two
 * into a single 64-bit value.
 *
 * Optional, and genuinely absent on the earliest AMD64 parts — so it is
 * asked for rather than assumed, like the 1 GiB pages.  Anything relying on
 * it needs a path for when the answer is no.
 */
/*
 * This processor's APIC id, from CPUID rather than from the APIC.
 *
 * The two agree, and this one can be asked earlier: it needs no mapping, no
 * enable bit and no memory, which is what makes it the identity a processor
 * can use before it has anything else.  The trampoline in boot/ already
 * relies on that — it is how an arriving processor finds its own stack
 * without being handed one.
 */
/*
 * The extended control register, which says which state components XSAVE
 * will move.  Reached by its own instruction pair rather than by an MSR,
 * and only once CR4.OSXSAVE says the kernel is prepared to manage them.
 */
static inline uint64_t xgetbv(uint32_t index)
{
	uint32_t lo, hi;

	__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(index));
	return ((uint64_t)hi << 32) | lo;
}

static inline void xsetbv(uint32_t index, uint64_t value)
{
	__asm__ volatile("xsetbv"
			 : : "a"((uint32_t)value), "d"((uint32_t)(value >> 32)),
			     "c"(index)
			 : "memory");
}

#endif	/* __ASSEMBLER__ */

#define XCR0_X87	(1UL << 0)	/* always set; the unit cannot be off */
#define XCR0_SSE	(1UL << 1)	/* the XMM registers                  */
#define XCR0_AVX	(1UL << 2)	/* their upper halves                 */

#ifndef __ASSEMBLER__

/*
 * This processor's APIC id, from CPUID: the x2APIC id, 32 bits, from leaf 0BH
 * where the leaf enumerates one (SDM Vol. 3A 253668-093US 13.12.8: EDX of any
 * subleaf), else the eight bits of leaf 1 (#659).  The two agree below 256,
 * which is every id an xAPIC can hold; an id past that exists only in x2APIC
 * mode, and only leaf 0BH can say it.  A leaf 0BH whose EBX[15:0] is zero at
 * subleaf 0 enumerates nothing, and leaf 1 is asked instead.
 */
static inline uint32_t cpu_apic_id(void)
{
	uint32_t a, b, c, d;

	cpuid(0, &a, &b, &c, &d);
	if (a >= 0xB) {
		cpuid_count(0xB, 0, &a, &b, &c, &d);
		if ((b & 0xFFFF) != 0)
			return d;
	}
	cpuid(1, &a, &b, &c, &d);
	return b >> 24;
}

static inline int cpu_has_cmpxchg16b(void)
{
	uint32_t a, b, c, d;

	cpuid(1, &a, &b, &c, &d);
	return (c & (1U << 13)) != 0;
}

/*
 * SMEP and SMAP: the kernel may not execute, respectively may not read or
 * write, a page marked user-accessible.  Both are optional features on a
 * leaf that is itself optional, so ask for the leaf before reading it.
 *
 * SMAP has a deliberate escape — the AC flag, set and cleared by stac and
 * clac — for the places the kernel really does mean to touch user memory.
 * Nothing needs it yet: no mapping this kernel makes sets the user bit.
 */
/*
 * Whether this processor honours the global bit (#437): CPUID.1:EDX[13].
 * Every long-mode processor built has it, and it is asked anyway, the way
 * SMEP below is, so that a model without it gets today's TLB and not a
 * CR4 write that faults.
 */
static inline int cpu_has_pge(void)
{
	uint32_t a, b, c, d;

	cpuid(1, &a, &b, &c, &d);
	return (d & (1U << 13)) != 0;
}

/* Debugging extensions, CR4.DE's feature: CPUID.1:EDX[2] (#669). */
static inline int cpu_has_de(void)
{
	uint32_t a, b, c, d;

	cpuid(1, &a, &b, &c, &d);
	return (d & (1U << 2)) != 0;
}

/* The machine-check exception, CR4.MCE's feature: CPUID.1:EDX[7] (#669). */
static inline int cpu_has_mce(void)
{
	uint32_t a, b, c, d;

	cpuid(1, &a, &b, &c, &d);
	return (d & (1U << 7)) != 0;
}

/*
 * Process-context identifiers (#412): CPUID.1:ECX[17], and the instruction
 * that invalidates by one, CPUID.7.0:EBX[10].  pavillion's and victus's Ryzens
 * have no PCID at all -- victus has INVPCID without it -- so the two are asked
 * apart and the kernel works with either answer.
 */
static inline int cpu_has_pcid(void)
{
	uint32_t a, b, c, d;

	cpuid(1, &a, &b, &c, &d);
	return (c & (1U << 17)) != 0;
}

static inline int cpu_has_invpcid(void)
{
	uint32_t a, b, c, d;

	cpuid(0, &a, &b, &c, &d);
	if (a < 7)
		return 0;

	cpuid_count(7, 0, &a, &b, &c, &d);
	return (b & (1U << 10)) != 0;
}

static inline int cpu_has_smep(void)
{
	uint32_t a, b, c, d;

	cpuid(0, &a, &b, &c, &d);
	if (a < 7)
		return 0;

	cpuid_count(7, 0, &a, &b, &c, &d);
	return (b & (1U << 7)) != 0;
}

/*
 * Whether this processor has RDFSBASE and its relatives — the instructions
 * that read and write the segment bases without an MSR access, and which
 * CR4.FSGSBASE makes available at ring 3 as well as ring 0.
 *
 * Asked rather than assumed for the usual reason, and asked at all because
 * the answer being yes is what makes the bit a decision: see
 * percpu_activate() for the one that was made and why.
 */
static inline int cpu_has_fsgsbase(void)
{
	uint32_t a, b, c, d;

	cpuid(0, &a, &b, &c, &d);
	if (a < 7)
		return 0;

	cpuid_count(7, 0, &a, &b, &c, &d);
	return (b & (1U << 0)) != 0;
}

static inline int cpu_has_smap(void)
{
	uint32_t a, b, c, d;

	cpuid(0, &a, &b, &c, &d);
	if (a < 7)
		return 0;

	cpuid_count(7, 0, &a, &b, &c, &d);
	return (b & (1U << 20)) != 0;
}

/* Fills a 13-byte buffer with the NUL-terminated vendor string. */
static inline void cpu_vendor(char *out13)
{
	uint32_t a, b, c, d;
	uint32_t words[3];

	cpuid(0, &a, &b, &c, &d);
	words[0] = b;				/* the order is ebx, edx, ecx */
	words[1] = d;
	words[2] = c;

	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 4; j++)
			out13[i * 4 + j] = (char)(words[i] >> (j * 8));
	out13[12] = '\0';
}

/*
 * Whether a hypervisor says it is there: CPUID.1:ECX[31], which a processor
 * returns as zero, the bit being "allocated for use by software emulation"
 * (SDM Vol. 1 253665-093US, CPUID.01H:ECX).  The clocks judge their rulers by
 * it (#594), and #412 whether an erratum that spares guests applies.
 */
static inline int cpu_under_hypervisor(void)
{
	uint32_t a, b, c, d;

	cpuid(1, &a, &b, &c, &d);
	return (c & (1U << 31)) != 0;
}

/* Whether the vendor is GenuineIntel: leaf 0's EBX, EDX and ECX, in that order. */
static inline int cpu_is_intel(void)
{
	uint32_t a, b, c, d;

	cpuid(0, &a, &b, &c, &d);
	return b == 0x756e6547 && d == 0x49656e69 && c == 0x6c65746e;
}

/* Whether the vendor is AuthenticAMD: leaf 0's EBX, EDX and ECX, in that order. */
static inline int cpu_is_amd(void)
{
	uint32_t a, b, c, d;

	cpuid(0, &a, &b, &c, &d);
	return b == 0x68747541 && d == 0x69746e65 && c == 0x444d4163;
}

/*
 * The family and model as the SDM displays them (Vol. 1 253665-093US,
 * CPUID.01H:EAX): the extended family added only when the family is 0FH, the
 * extended model put above the model only when the family is 06H or 0FH.  An
 * erratum names its processors by these two numbers (#412).
 */
static inline void cpu_family_model(unsigned *family, unsigned *model)
{
	uint32_t a, b, c, d;
	unsigned f, m;

	cpuid(1, &a, &b, &c, &d);
	f = (a >> 8) & 0xf;
	m = (a >> 4) & 0xf;
	if (f == 0x6 || f == 0xf)
		m += ((a >> 16) & 0xf) << 4;
	if (f == 0xf)
		f += (a >> 20) & 0xff;
	*family = f;
	*model = m;
}

/*
 * The microcode revision an Intel processor runs, the way the SDM gets it
 * (Vol. 3A 253668-093US 12.11.7.1, Example 12-9): zero into IA32_BIOS_SIGN_ID,
 * then CPUID leaf 1, which deposits the revision in the MSR's upper half.  This
 * kernel loads no microcode, so the revision is the firmware's.  On any other
 * vendor it answers 0, as for a processor with no update loaded, and touches
 * no MSR: AMD's 8BH is PATCH_LEVEL, a register of its own.
 */
#define MSR_IA32_BIOS_SIGN_ID	0x8B

static inline uint32_t cpu_microcode_revision(void)
{
	uint32_t a, b, c, d;

	if (!cpu_is_intel())
		return 0;
	wrmsr(MSR_IA32_BIOS_SIGN_ID, 0);
	cpuid(1, &a, &b, &c, &d);
	return (uint32_t)(rdmsr(MSR_IA32_BIOS_SIGN_ID) >> 32);
}

#endif	/* __ASSEMBLER__ */

#endif	/* _X86_64_CPU_REGS_H_ */
