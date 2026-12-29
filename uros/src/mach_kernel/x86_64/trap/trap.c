/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * x86-64 trap and interrupt entry (#409, MD contract 4/6).
 */

#include <stdarg.h>
#include <stdint.h>

#include <cpu/desc.h>
#include <ddb/cons.h>
#include <ddb/disasm.h>
#include <cpu/lapic.h>
#include <cpu/smp.h>		/* #663: the processor's number */
#include <kern/ast.h>		/* #459: need_ast, ast_taken */
#include <kern/thread.h>		/* #467: current_thread */
#include <kern/thread_act.h>
#include <vm/vm_fault.h>		/* #467: hand a fault to the MI kernel */
#include <kern/fault_profile.h>	/* #482: open and close the sample     */

#include <kern/exception.h>		/* #467: exception() */
#include <mach/exception.h>		/* #467: EXC_BAD_ACCESS and friends */
#include <mach/machine/exception.h>	/* #467: EXC_X86_64_*, first consumer */
#include <vm/vm_kern.h>		/* #467: kernel_map */
#include <mach/vm_param.h>		/* #467: trunc_page */
#include <kern/cpu_number.h>
#include <kern/cpu_data.h>	/* #459: get_preemption_level */
#include <cpu/percpu.h>	/* #461: the spin-lock depth */
#include <cpu/regs.h>
#include <thread/fpu.h>	/* #515: take and clear an x87 numeric error */
#include <cpu/spl.h>
#include <ddb/ddb.h>
#include <ddb/ksym.h>
#include <cpu/tss.h>
#include <pmap/layout.h>
#include <pmap/pmap.h>
#include <sync/atomic.h>	/* #461: one backtrace at a time */
#include <mach/machine.h>	/* #1069: machine_info.avail_cpus */
#include <uros_development.h>	/* #1069: the stop's check is a development kernel's */
#include <trap/extable.h>
#include <trap/trap.h>
#include <power_save.h>		/* #1026: machine_idle_note */
#include <time/tsc.h>		/* #617: the widened window's clock */
#include <time/clock_event.h>	/* #1027: clock_event_settle */
#include <cpus.h>		/* #1024: NCPUS, the deliveries' rows */

/*
 * A 64-bit gate: sixteen bytes, against the eight an i386 gate takes, with
 * the handler address split across three fields and a slot for an IST
 * index.  That index is the reason this is worth having early — it lets a
 * chosen vector run on a stack of its own instead of whatever stack was
 * current when it fired, which is what makes a double fault or an NMI
 * survivable rather than fortunate.
 */
struct idt_gate {
	uint16_t offset_low;
	uint16_t selector;
	uint8_t  ist;			/* bits 2:0, zero means "current stack" */
	uint8_t  type_attr;
	uint16_t offset_mid;
	uint32_t offset_high;
	uint32_t reserved;
} __attribute__((packed));

struct idt_ptr {
	uint16_t limit;
	uint64_t base;
} __attribute__((packed));

#define IDT_PRESENT		0x80
#define IDT_INTERRUPT_GATE	0x0E	/* clears IF on entry; trap gate 0x0F does not */

static struct idt_gate idt[IDT_VECTORS];

/* Filled by trap/entry.S: one stub address per vector. */
extern const uint64_t isr_table[IDT_VECTORS];

/*
 * What claims each vector above the architectural ones.  Sparse by nature —
 * most of the space is unassigned, and an interrupt arriving at one of those
 * is a fact worth reporting rather than ignoring.
 */
static trap_handler_t ext_handler[IDT_VECTORS - T_EXTERNAL_FIRST];

void trap_replay_vector(unsigned vector)
{
	trap_handler_t h;

	if (vector < T_EXTERNAL_FIRST || vector >= IDT_VECTORS)
		return;

	h = ext_handler[vector - T_EXTERNAL_FIRST];
	if (h == 0)
		return;

	/*
	 * Only the vector, and the rest left at zero rather than filled with
	 * something that would read as a context. See <trap/trap.h>: this is a
	 * contract on what a deferrable handler may look at.
	 */
	struct trap_frame replay = { 0 };

	replay.vector = vector;

	/*
	 * Bracketed, so that the handler can tell this entry from the one it
	 * gets when the interrupt actually arrives (#457).  The difference is
	 * not cosmetic: the acknowledgement for this interrupt was issued by
	 * the deferral, and a handler that acknowledged again here would clear
	 * whatever the processor has in service now.
	 *
	 * Around h() and not around the whole function, because the count is a
	 * statement about the handler and nothing else here can ask.
	 */
	percpu()->in_replay++;
	cpu_data[cpu_number()].interrupt_level++;	/* #757: see trap_common() */
	h(&replay);
	cpu_data[cpu_number()].interrupt_level--;
	percpu()->in_replay--;
}

int trap_in_replay(void)
{
	return percpu()->in_replay != 0;
}

void trap_set_handler(unsigned vector, trap_handler_t handler)
{
	if (vector < T_EXTERNAL_FIRST || vector >= IDT_VECTORS)
		panic("trap: only the vectors above the exceptions can be claimed");

	ext_handler[vector - T_EXTERNAL_FIRST] = handler;
}

trap_handler_t trap_get_handler(unsigned vector)
{
	if (vector < T_EXTERNAL_FIRST || vector >= IDT_VECTORS)
		panic("trap: only the vectors above the exceptions are claimed");

	return ext_handler[vector - T_EXTERNAL_FIRST];
}

/*
 * #1024: the interrupts each processor was delivered, by vector, since the
 * boot.  Counted as trap_dispatch() takes one, before the priority level can
 * defer it, so that a delivery held back counts as the wakeup it was, and an
 * unclaimed one counts too; a replay is no delivery and does not count.  One
 * writer per row, the processor itself, so a plain increment; a reader on
 * another processor sees a count a delivery or two old at most.
 */
static volatile uint32_t vector_deliveries[NCPUS][IDT_VECTORS - T_EXTERNAL_FIRST];

uint32_t trap_vector_deliveries(unsigned cpu, unsigned vector)
{
	if (cpu >= NCPUS || vector < T_EXTERNAL_FIRST || vector >= IDT_VECTORS)
		return 0;
	return vector_deliveries[cpu][vector - T_EXTERNAL_FIRST];
}

static void idt_set(unsigned vector, uint64_t handler, unsigned ist)
{
	struct idt_gate *g = &idt[vector];

	g->offset_low = (uint16_t)handler;
	g->offset_mid = (uint16_t)(handler >> 16);
	g->offset_high = (uint32_t)(handler >> 32);
	g->selector = KERNEL_CS_SELECTOR;
	g->ist = ist & 0x7;
	g->type_attr = IDT_PRESENT | IDT_INTERRUPT_GATE;
	g->reserved = 0;
}

/*
 * A stack per interrupt-stack-table slot, and never a shared one: an NMI
 * arriving while a double fault is being handled would otherwise land on
 * the stack that fault is using and overwrite the report being written.
 *
 * The top of a stack is the bottom of the next, which is what makes one
 * block of consecutive stacks the natural thing for a caller to hand over.
 */
void trap_ist_setup(struct tss64 *tss, uint64_t block, uint64_t stack_size)
{
	for (unsigned i = 0; i < IST_COUNT; i++)
		tss->ist[i] = block + (i + 1) * stack_size;
}

/* Which vectors run on a stack of their own, and which one. */
static unsigned vector_ist(unsigned vector)
{
	switch (vector) {
	case T_DOUBLE_FAULT:	return IST_DOUBLE_FAULT;
	case T_NMI:		return IST_NMI;
	case T_MACHINE_CHECK:	return IST_MACHINE_CHECK;
	case T_DEBUG:		return IST_DEBUG;
	default:		return 0;	/* the current stack will do */
	}
}

void trap_init(void)
{
	struct idt_ptr p = { sizeof(idt) - 1, (uint64_t)(uintptr_t)idt };

	/*
	 * Every vector gets a stub, including the ones the architecture
	 * reserves.  An unassigned vector would fault into nothing and take
	 * the machine down without a word — precisely the failure this is
	 * here to end.
	 */
	for (unsigned v = 0; v < IDT_VECTORS; v++)
		idt_set(v, isr_table[v], vector_ist(v));

	__asm__ volatile("lidt %0" : : "m"(p) : "memory");
}

/* ------------------------------------------------------------------ */
/*  Reporting                                                           */
/* ------------------------------------------------------------------ */
static void tputc(char c)
{
	/*
	 * cons_putc_wire(), and not a polled loop of its own (#551).  This
	 * was the fourth unbounded wait on the transmitter in the tree, and
	 * the one scripts/uart-stall.py found after the other three were
	 * bounded: the boot reached its end on a stuck port, said "no handler
	 * — halted", and then spun here on the first byte of that line for
	 * ever, halted in every sense but the one the word means.  Past the
	 * capture buffer on purpose -- a selftest that captures the console
	 * must not swallow the one message read when everything has stopped
	 * -- and needing no lock that could make it wait for ever, which is
	 * why this path could never use printf() and still cannot.  (#599: the
	 * port's lock is taken with a bound -- cons_tx_lock_bounded.)
	 */
	cons_putc_wire(c);
}

static void tputs(const char *s)
{
	for (; *s; s++)
		tputc(*s);
}

static void tputhex(uint64_t v)
{
	tputs("0x");
	for (int i = 60; i >= 0; i -= 4) {
		uint8_t nib = (v >> i) & 0xF;
		tputc(nib < 10 ? '0' + nib : 'a' + (nib - 10));
	}
}

static void tputdec(uint64_t v)
{
	char	buf[20];
	int	i = 0;

	if (v == 0) {
		tputc('0');
		return;
	}
	while (v != 0 && i < (int) sizeof(buf)) {
		buf[i++] = '0' + (char)(v % 10);
		v /= 10;
	}
	while (i-- > 0)
		tputc(buf[i]);
}

const char *trap_name(uint64_t vector)
{
	switch (vector) {
	case T_DIVIDE_ERROR:		return "divide error";
	case T_DEBUG:			return "debug";
	case T_NMI:			return "non-maskable interrupt";
	case T_BREAKPOINT:		return "breakpoint";
	case T_OVERFLOW:		return "overflow";
	case T_BOUND_RANGE:		return "bound range exceeded";
	case T_INVALID_OPCODE:		return "invalid opcode";
	case T_NO_FPU:			return "device not available";
	case T_DOUBLE_FAULT:		return "double fault";
	case T_INVALID_TSS:		return "invalid TSS";
	case T_SEGMENT_NOT_PRESENT:	return "segment not present";
	case T_STACK_FAULT:		return "stack fault";
	case T_GENERAL_PROTECTION:	return "general protection";
	case T_PAGE_FAULT:		return "page fault";
	case T_FPU_ERROR:		return "x87 floating-point error";
	case T_ALIGNMENT_CHECK:		return "alignment check";
	case T_MACHINE_CHECK:		return "machine check";
	case T_SIMD_ERROR:		return "SIMD floating-point error";
	default:
		return vector >= T_EXTERNAL_FIRST ? "unclaimed interrupt"
						  : "reserved vector";
	}
}

/*
 * A page fault's error code describes the access that was refused, not the
 * mapping that refused it — so the same address can fault for opposite
 * reasons, and saying which is most of the diagnosis.
 */
static void report_page_fault(uint64_t error)
{
	tputs("  ");
	tputs(error & PF_INSTRUCTION ? "instruction fetch"
	      : error & PF_WRITE     ? "write" : "read");
	tputs(error & PF_USER ? " from user" : " from kernel");
	tputs(error & PF_PRESENT ? ", refused by the mapping"
				 : ", nothing mapped there");
	if (error & PF_RESERVED)
		tputs(", reserved bit set in an entry");
	tputs("\r\n  faulting address ");
	tputhex(read_cr2());
	tputs("\r\n");
}

/*
 * And a debug exception's: what DR6 says fired, and what DR7 and the address
 * registers hold (#742).  On one of GitHub's runners a debug exception came on
 * syscall_entry, in ring 0 with the user's stack, and its report could not say
 * whether a breakpoint or a single step had fired.
 *
 * ⚠️ A B<n> bit counts only for a slot DR7 enables: the processor may set it
 * for a slot that is not (Intel SDM 325462-093US, Vol. 3B 20.2.3), so one it
 * does not enable is named as such.  BLD and RTM say their condition when
 * clear (see DR6_RESET).
 */
static void report_debug_registers(void)
{
	uint64_t dr6 = read_dr6();
	uint64_t dr7 = read_dr7();

	tputs("  dr6 ");
	tputhex(dr6);
	tputs(":");
	for (unsigned i = 0; i < DR_COUNT; i++) {
		if ((dr6 & DR6_HIT(i)) == 0)
			continue;
		tputs(" breakpoint ");
		tputdec(i);
		if ((dr7 & (3UL << (2 * i))) == 0)
			tputs(" (not enabled)");
	}
	if (dr6 & DR6_BS)
		tputs(" single step");
	if (dr6 & DR6_BD)
		tputs(" debug register access");
	if (dr6 & DR6_BT)
		tputs(" task switch");
	if ((dr6 & DR6_BLD) == 0)
		tputs(" bus lock");
	if ((dr6 & DR6_RTM) == 0)
		tputs(" inside RTM");
	tputs("\r\n  dr7 ");
	tputhex(dr7);
	tputs(", dr0-dr3");
	for (unsigned i = 0; i < DR_COUNT; i++) {
		tputs(" ");
		tputhex(read_dr(i));
	}
	tputs("\r\n");
}

/*
 * And the other error code, which describes a DESCRIPTOR (#409).
 *
 * Six vectors share this format — the segment faults and the general
 * protection — and every one of them was reported as a bare hexadecimal
 * number.  #458 said so while chasing a general protection whose register dump
 * could not be reconciled: "the one thing the handler could say about *why* is
 * missing on the path where the registers are least trustworthy".
 *
 * ⚠️ Zero is not a selector and must not be printed as one.  For these vectors
 * it means the fault had nothing to do with a descriptor at all — an
 * instruction that is illegal in the current mode, a non-canonical address, a
 * write to a reserved bit — which is a different diagnosis and by far the
 * commonest one in a kernel that loads a segment register perhaps five times
 * in its life.  A report that answered "GDT entry 0" there would send the
 * reader to the descriptor tables, which is exactly the wrong place.
 *
 * The layout is: bit 0 says the event came from outside the program, bits 2:1
 * name the table, and the rest is the index — the selector with its low three
 * bits repurposed, which is why the index is what gets printed rather than the
 * raw value that looks like a selector and is not one.
 */
static int carries_a_selector(uint64_t vector)
{
	return vector == T_INVALID_TSS || vector == T_SEGMENT_NOT_PRESENT
	    || vector == T_STACK_FAULT || vector == T_GENERAL_PROTECTION
	    || vector == T_ALIGNMENT_CHECK;
}

static void report_selector_error(uint64_t error)
{
	static const char *const table[4] = {
		"the GDT", "the IDT", "the LDT", "the IDT"
	};

	if (error == 0) {
		tputs("  no descriptor involved — an operation the mode or the "
		      "address did not allow\r\n");
		return;
	}

	tputs("  refused by ");
	tputs(table[(error >> 1) & 3]);
	tputs(" entry ");
	tputdec(error >> 3);
	if (error & 1)
		tputs(", raised by an event outside the program");
	tputs("\r\n");

	/*
	 * And what is actually IN that entry (#477).
	 *
	 * Naming the index sends the reader to the descriptor tables, which is
	 * the right place and is where the reading stops: the next question is
	 * always "so what does it say?", and answering it from the source is
	 * answering it about the table the source BUILDS rather than the one
	 * this processor is using.  Those are the same thing right up until the
	 * moment a report is needed.
	 *
	 * ⚠️ GDT only.  desc_gdt_entry() reads the kernel's own table, so
	 * printing it for an error that named the IDT or an LDT would be
	 * printing one table's contents under another table's name.
	 */
	if (((error >> 1) & 3) == 0) {
		uint64_t d;

		if (desc_gdt_peek((unsigned)(error & ~7ULL), &d)) {
			tputs("  that entry holds ");
			tputhex(d);
			tputs("\r\n");
		} else {
			tputs("  that entry is past the end of the table\r\n");
		}
	}
}

/*
 * The frame an `iretq' was refusing (#477).
 *
 * A general protection on an iretq says which selector it would not load and
 * nothing about where that selector came from -- and the answer is five
 * quadwords sitting at the stack pointer the report already prints, which is
 * exactly the sort of thing a reader reconstructs by hand, wrongly, at two in
 * the morning.
 *
 * The processor pushes SS:RSP for every fault in long mode, including one that
 * did not change privilege level, so `frame->rsp' IS the stack pointer the
 * instruction had: the frame it was consuming starts there.
 *
 * ⚠️ Gated on the two bytes being 48 CF, an iretq, and not on the disassembler
 * having pronounced the name.  These five words mean nothing after any other
 * instruction, and a report that laid them out as rip/cs/rflags/rsp/ss after,
 * say, a `mov %ax,%ss' would be inventing a diagnosis rather than declining
 * one.
 */
static void report_iret_frame(const struct trap_frame *frame)
{
	static const char *const field[5] = {
		"rip   ", "cs    ", "rflags", "rsp   ", "ss    "
	};
	pmap_t		kernel = pmap_kernel();
	const uint8_t	*insn = (const uint8_t *)(uintptr_t)frame->rip;
	const uint64_t	*f = (const uint64_t *)(uintptr_t)frame->rsp;

	if (!va_is_kernel(frame->rip) || !va_is_canonical(frame->rip)
	    || pmap_extract(kernel, frame->rip) == 0
	    || pmap_extract(kernel, frame->rip + 1) == 0)
		return;
	if (insn[0] != 0x48 || insn[1] != 0xCF)
		return;

	if (!va_is_canonical(frame->rsp))
		return;

	tputs("  the frame it would not return through:");
	for (unsigned i = 0; i < 5; i++) {
		uint64_t at = frame->rsp + i * 8;

		/*
		 * Each word checked, as the instruction bytes are: a stack
		 * pointer is one of the fields most likely to be wrong when
		 * there is something to report, and this is a function that
		 * must not fault while explaining a fault.
		 */
		if (!va_is_kernel(at) || pmap_extract(kernel, at) == 0) {
			tputs("\r\n  (the rest is not mapped)");
			break;
		}
		tputs(i == 3 ? "\r\n  " : "  ");
		tputs(field[i]);
		tputs(" ");
		tputhex(f[i]);
	}
	tputs("\r\n");
}

/*
 * One register, named and padded, three to a line.
 *
 * Every one of them, which needs saying because the previous version of this
 * printed nine of sixteen — the eight the 32-bit report had, plus one. On an
 * architecture whose principal gain is having fifteen general registers
 * instead of six, a fault report that shows half of them is throwing away
 * the thing that was gained. The ones left out were r8 to r15, which is
 * exactly where a compiler puts the values it is working with.
 */
static void reg(const char *name, uint64_t value, int newline)
{
	tputs(newline ? "\r\n  " : "  ");
	tputs(name);
	tputs(" ");
	tputhex(value);
}

static void report_registers(const struct trap_frame *frame)
{
	reg("rip   ", frame->rip, 1);
	reg("rsp   ", frame->rsp, 0);
	reg("rflags", frame->rflags, 0);

	reg("rax   ", frame->rax, 1);
	reg("rbx   ", frame->rbx, 0);
	reg("rcx   ", frame->rcx, 0);
	reg("rdx   ", frame->rdx, 1);
	reg("rsi   ", frame->rsi, 0);
	reg("rdi   ", frame->rdi, 0);
	reg("rbp   ", frame->rbp, 1);
	reg("r8    ", frame->r8, 0);
	reg("r9    ", frame->r9, 0);
	reg("r10   ", frame->r10, 1);
	reg("r11   ", frame->r11, 0);
	reg("r12   ", frame->r12, 0);
	reg("r13   ", frame->r13, 1);
	reg("r14   ", frame->r14, 0);
	reg("r15   ", frame->r15, 0);

	/*
	 * The segments and the page-table root, which are not general
	 * registers and are not decoration either: the low two bits of cs are
	 * the ring the fault came from, and cr3 says which address space the
	 * addresses above are to be read in — without it, an address in a
	 * report is ambiguous the moment there is more than one space.
	 */
	reg("cs    ", frame->cs, 1);
	reg("ss    ", frame->ss, 0);
	reg("cr3   ", read_cr3(), 0);

	/*
	 * And whether that is the KERNEL's cr3, which for a fault from ring 3
	 * is the whole diagnosis (#422).
	 *
	 * A user address is in every space; what differs is what it maps to.  A
	 * report that prints cr3 alone leaves the reader to know by heart which
	 * root belongs to whom — and the failure this was added for looked like
	 * a permission problem: an instruction fetch refused at a mapped page,
	 * which is exactly what the low identity mapping left over from early
	 * boot answers when a user thread is running on the kernel's tables.
	 */
	if (read_cr3() == pmap_kernel()->root_pa)
		tputs("  (the kernel's own tables)");
	tputs("\r\n");
}

/*
 * The faulting instruction: named if it can be, and its bytes either way.
 *
 * ⚠️ It used to be bytes alone, with the reason written here that a decoder
 * carried over from the 32-bit tree would print something confident and wrong
 * — worse than nothing, because a wrong mnemonic is acted upon.  That reason
 * was right and is why <ddb/disasm.h> refuses instead of guessing, and why it
 * is measured: scripts/disasm-coverage.sh runs it over all 149,229
 * instructions of this kernel's own .text against objdump, and the contract
 * is zero disagreements on length and on every name it pronounces.  It
 * declines about one in eighteen and prints `?' for those.
 *
 * The bytes stay regardless.  They are what an external disassembler takes,
 * and they are the answer when ours has none.
 *
 * Read through the page tables first. A fault report that faults while
 * explaining a fault replaces the diagnosis with a double fault, and an
 * instruction pointer is exactly the field most likely to be wrong when
 * there is something to report.
 */
#define INSTRUCTION_BYTES	16

static void report_instruction(uint64_t rip)
{
	pmap_t kernel = pmap_kernel();
	const uint8_t *p = (const uint8_t *)(uintptr_t)rip;
	uint8_t bytes[INSTRUCTION_BYTES];
	unsigned avail = 0;

	/*
	 * ⚠️ Kernel addresses only, and that is not caution (#422).
	 *
	 * The check below asks the KERNEL's page tables whether the address is
	 * mapped, and the read that follows goes through whatever CR3 is
	 * loaded.  For a fault from ring 3 those are two different address
	 * spaces -- and the kernel's tables still carry the low identity
	 * mapping left over from early boot, so a user rip of 0x401000 passed
	 * the check and then faulted on the read, in the kernel, while
	 * reporting a fault.  One diagnosis replaced by a second one about the
	 * reporter.
	 *
	 * Reading it properly means walking the faulting task's pmap, which is
	 * worth doing and is not this: the bytes at a user rip belong with the
	 * rest of what a user fault should report, and there is no path for a
	 * user fault to report anything yet (#467).
	 */
	if (!va_is_kernel(rip)) {
		tputs("  (no bytes: the instruction is in a user address space, "
		      "which this report cannot read yet -- #467)\r\n");
		return;
	}

	if (!va_is_canonical(rip) || pmap_extract(kernel, rip) == 0)
		return;

	tputs("  bytes at rip:");
	for (unsigned i = 0; i < INSTRUCTION_BYTES; i++) {
		uint8_t b;

		/* Each byte checked, because sixteen of them can cross into a
		 * page that is not there. */
		if (pmap_extract(kernel, rip + i) == 0)
			break;

		b = p[i];
		bytes[avail++] = b;
		tputs(" ");
		tputc("0123456789abcdef"[b >> 4]);
		tputc("0123456789abcdef"[b & 0xF]);
	}
	tputs("\r\n");

	/*
	 * ⚠️ Decoded from the copy that was just checked, never from `p'
	 * again.  Re-reading through the pointer would be a second trip
	 * through memory the first trip proved nothing about -- the mapping
	 * can have gone in between, and this is the one function that must
	 * not fault.
	 */
	if (avail != 0) {
		char text[32];

		if (disasm(bytes, avail, rip, text, sizeof text) != 0) {
			tputs("  instruction: ");
			tputs(text);
			tputs("\r\n");
		}
	}
}

/*
 * Walk the frame chain and print the return addresses.
 *
 * This runs in the worst context the kernel has — after a fault, sometimes
 * because the stack itself is wrong — so it trusts nothing it is about to
 * read.  Every frame is checked for alignment, for being a kernel address,
 * and for being mapped at all, the last through the page tables rather than
 * by trying it and seeing -- by x86_64_frame_read() below, which every walk
 * takes its steps through.  A backtrace that faults while explaining a fault
 * would replace the diagnosis with a double fault.
 *
 * Frames are also required to move upward: a stack grows down, so a caller's
 * frame is always at a higher address, and anything else is not a chain but
 * whatever happened to be in the register.
 *
 * Addresses are absolute, and there is no symbol table on this target yet
 * (#211 built one for i386): resolve them with addr2line against the ELF.
 *
 * ⚠️ An optimised build has fewer frames than the source suggests, because an
 * inlined function leaves none — the trace is still complete, it is the
 * function that is gone.  A short trace is worth resolving before it is
 * worth suspecting.
 */
#define BACKTRACE_MAX	16

/*
 * 🔴 ONE STEP OF EVERY WALK, AND THE ONE PLACE ITS RULES ARE (#750).
 *
 * Reads the frame at `rbp' -- `*next' the caller's frame pointer, `*ret' the
 * return address -- and answers 0; or reads nothing and answers what is wrong
 * with the address, for a walker that says why it stopped.
 *
 * 🔴 A KERNEL ADDRESS, NOT MERELY A CANONICAL ONE (#518).
 *
 * The mapping is asked of the KERNEL's pmap, while the processor dereferences
 * the frame under whatever cr3 is live -- during a trap from a task, or at the
 * debugger's prompt on a task's thread, that TASK's.  For a kernel address the
 * two agree, because kernel mappings are in every address space.  For a low
 * one they do not:
 *
 *	boot.S leaves an identity map of the low 1 GiB in place (#640), so
 *	pmap_extract(kernel_pmap, 0x118) answers YES, and the live user pmap
 *	has nothing there.
 *
 * So a garbage frame pointer in the user half passed a guard that was asking
 * about a different address space, and the read faulted -- inside the fault
 * reporter, which is the one place a fault cannot be reported.  The machine
 * halted.
 *
 * 🔑 Reachable from an unprivileged task: act_test arm 6 writes a
 * non-canonical rip into one of its own threads with thread_set_state, the
 * iretq refuses it, and the #GP arrives with a frame chain that is no longer
 * a frame chain.  ⚠️ TCG does not raise that #GP, so the arm written to prove
 * this path has been passing without ever reaching it (#516).
 *
 * Requiring a kernel address removes the mismatch rather than repairing one
 * instance of it: a walker reports the KERNEL's call chain, a frame pointer
 * outside the kernel half is not part of one, and every address that survives
 * this test is one the two pmaps agree about.  It also subsumes the canonical
 * check -- everything at or above the kernel half is canonical by
 * construction.
 *
 * ⚠️ HERE, AND NOT IN EACH WALKER.  #518 put the rule in the printer below and
 * #659 in the probe, and the debugger's `t' kept asking for a canonical
 * address -- under the probe's comment saying it walked "exactly as" `t' did.
 * The report a panic opens the debugger with walks every parked processor, and
 * in run 39781890422 cpu 0 was parked in a task's code with 0x3040 in rbp: the
 * walk read it through the task at the prompt, and the report stopped there,
 * no prompt after it (entry 55, one boot in 48).
 */
const char *x86_64_frame_read(uint64_t rbp, uint64_t *next, uint64_t *ret)
{
	pmap_t		kernel = pmap_kernel();
	const uint64_t	*frame;

	if ((rbp & 7) != 0)
		return "not aligned";
	if (!va_is_kernel(rbp))
		return "not a kernel address";

	/* Both words of the frame have to be there before either is read. */
	if (pmap_extract(kernel, rbp) == 0
	    || pmap_extract(kernel, rbp + 8) == 0)
		return "not mapped";

	frame = (const uint64_t *)(uintptr_t)rbp;
	*next = frame[0];
	*ret = frame[1];
	return 0;
}

/*
 * The name of whatever contains an address, when there is one.
 *
 * Silent when there is not, rather than printing "unknown": the address is
 * already on the line, and a word that means "no answer" costs a column on
 * every frame to say what the absence of a name already says.
 */
static void report_named(const char *name, uint64_t off)
{
	if (name == 0)
		return;

	tputs(" <");
	tputs(name);
	if (off != 0) {
		tputs("+");
		tputhex(off);
	}
	tputs(">");
}

/*
 * ⚠️ The lookup on its own line, and not inside the call below it.
 *
 * `report_named(ksym_lookup(addr, &off), off)' reads `off' and calls the
 * function that fills it in as two arguments of one call, and C does not
 * sequence those against each other: the compiler is entitled to read the
 * variable first, and this one does.  Every offset in every backtrace came out
 * as zero — names right, positions gone — and the names being right is what
 * made it look fine.  Written twice here and once in the debugger before the
 * output was compared against the previous boot's.
 */
static void report_symbol(uint64_t addr)
{
	uint64_t off = 0;
	const char *name = ksym_lookup(addr, &off);

	report_named(name, off);
}

/*
 * For an address taken off a stack: it is one past a call, which at the end of
 * a function belongs to the next one (#409).  See ksym_lookup_call().
 */
static void report_return_symbol(uint64_t ret)
{
	uint64_t off = 0;
	const char *name = ksym_lookup_call(ret, &off);

	report_named(name, off);
}

/*
 * One report at a time, and one that says whose it is (#461).
 *
 * ⚠️ THIS WROTE STRAIGHT TO THE PORT, AND FOR AS LONG AS ONE PROCESSOR EVER
 * DIED THAT WAS FINE.  The first boot with the application processors in the
 * scheduler had three of them fail the same way at the same instant, and the
 * three reports came out interleaved character by character: not one line of
 * the panic message survived, the harness's `^panic' pattern matched nothing,
 * and the run was reported as passed.  The one message worth having is the
 * one that gets destroyed, because everything is failing at once precisely
 * when several processors fail at once.
 *
 * The comment above panic_bringup() says kern/debug.c's panic() takes a lock
 * so that two processors panicking together produce one legible report -- and
 * then hands the backtrace to this, which took none.  Half of the guarantee,
 * which is the expensive half.
 *
 * The lock is bounded and released before the caller halts.  A processor that
 * faults while holding it must not take the others' last words down with it,
 * so the wait gives up and prints anyway: interleaved output is worse than
 * serialised output and far better than none.  #659: it is the console's
 * report lock now (cons_report_begin()), which the trap report holds around
 * the whole report and this takes again inside it, and which keeps every
 * other processor's bytes out as well, where this lock kept two backtraces
 * apart and nothing else: an application processor's "no handler" came out
 * interleaved with the boot processor's lines.
 *
 * ⚠️ The label is asked of the interrupt controller, not of cpu_number().
 * cpu_number() reads this processor's per-CPU block through %gs, and before a
 * processor has one -- the boot processor before its GDT load (#665), the
 * others before ap_start_c() activates theirs -- the segment base is zero,
 * which early in boot is mapped, so it answers a small plausible number rather
 * than faulting.  A backtrace
 * labelled with a processor that is not the one that died is worse than one
 * with no label at all.
 */
void x86_64_backtrace(uint64_t rbp)
{
	x86_64_backtrace_after(rbp, 0);
}

void x86_64_backtrace_after(uint64_t rbp, void (*first)(void))
{
	cons_report_begin();

	if (first != 0)
		first();
	/*
	 * The processor's number, found from the id its own APIC answers with
	 * (#663): %gs may be anything when this runs, and the table is not.
	 * Numbered before the APIC is mapped, so a present APIC has one.
	 */
	tputs("  cpu ");
	if (lapic_present() && apic_to_cpu(lapic_id()) >= 0)
		tputdec((unsigned) apic_to_cpu(lapic_id()));
	else
		tputc('?');
	tputs(" backtrace (addr2line for file and line):\r\n");

	for (unsigned depth = 0; depth < BACKTRACE_MAX; depth++) {
		uint64_t next, ret;

		if (x86_64_frame_read(rbp, &next, &ret) != 0 || ret == 0)
			break;

		tputs("    ");
		tputhex(ret);
		report_return_symbol(ret);
		tputs("\r\n");

		if (next <= rbp)
			break;
		rbp = next;
	}

	cons_report_end();
}

/*
 * The same walk, answered instead of printed (#409).
 *
 * The issue asks for a correct backtrace from each of the six entries, and a
 * backtrace is only correct if something checks it.  Printing six of them into
 * the boot log and letting a reader form an impression is what #451 removed
 * from the harness — 130 self-tests with no way to fail.
 *
 * So this walks the chain as the printer above and the debugger's `t' do, by
 * the same step (#750), and answers three things: how deep it got, what sits
 * immediately above the interrupted code, and whether a named function was
 * reached.  The last is what separates a chain that is whole from one that is
 * merely non-empty — a walk that breaks in the middle still returns frames,
 * and they still have names, and nothing about them says the bottom is
 * missing.
 *
 * ⚠️ The first name is the CALLER, not the interrupted function.  A frame
 * pointer names where its own function will return to, so the function that
 * was executing is described by the saved rip and never appears in the chain.
 * A test asking for it here would be asking for something that is not there.
 *
 * ⚠️ And the caller is asked for by NAME rather than compared against one
 * chosen in advance, because a static function called once is a function the
 * compiler is entitled to inline — the frame a test predicted would then
 * simply not exist, and the test would be measuring the optimiser.
 */
static int name_matches(const char *a, const char *b)
{
	if (a == 0 || b == 0)
		return 0;

	while (*a != '\0' && *a == *b) {
		a++;
		b++;
	}

	return *a == *b;
}

unsigned x86_64_backtrace_probe(uint64_t rbp, const char **first,
				const char *want, int *found)
{
	unsigned depth, walked = 0;

	if (first != 0)
		*first = 0;
	if (found != 0)
		*found = 0;

	for (depth = 0; depth < BACKTRACE_MAX; depth++) {
		uint64_t next, ret;
		const char *name;

		/*
		 * The step's kernel address matters here as much as in the
		 * printer: since #659 this runs in the handler, for traps from
		 * ring 3 too, where the live cr3 is a task's and a low frame
		 * pointer the kernel's pmap calls mapped -- the identity map of
		 * the low gigabyte -- is read through the task's, or is a user
		 * page read with AC clear: a fault inside the handler.
		 */
		if (x86_64_frame_read(rbp, &next, &ret) != 0 || ret == 0)
			break;

		name = ksym_lookup_call(ret, 0);
		if (depth == 0 && first != 0)
			*first = name;
		if (found != 0 && name_matches(name, want))
			*found = 1;

		/*
		 * ⚠️ Counted after the frame is accepted, not by the loop
		 * variable.  The loop leaves as soon as the chain ends, so its
		 * counter is one short of what was reported — which printed
		 * "0 frames from syscall_entry", a line that names a frame and
		 * denies it in the same breath.
		 */
		walked++;

		if (next <= rbp)
			break;
		rbp = next;
	}

	return walked;
}

/*
 * ⚠️ panic() is deliberately NOT here, and it used to be.
 *
 * It was written during bring-up, when there was no machine-independent
 * kernel and something had to stop the machine and say why.  kern/debug.c has
 * the real one, and it does what a bring-up panic cannot: it takes a lock so
 * two processors panicking at once produce one legible report rather than two
 * interleaved ones, it names the processor that died first, and it recognises
 * a second panic instead of recursing into it.
 *
 * What was lost with this one is the symbolising backtrace, and that is not
 * lost: halt_cpu() in x86_64/cpu/model.c prints it, which is the machine's
 * last call on the panic path and the point where it is still true.  The
 * walker above is exported for it (#453).
 */

/*
 * One armed expectation.  Not a stack: a fault while recovering from a
 * fault is not something to paper over, and leaving the second one to be
 * reported and halted on is the honest outcome.
 */
static uint64_t expect_vector;
static uint64_t expect_vector_too;	/* #781: a second answer, or the first */
static uint64_t expect_resume;
static int expect_armed;
static int expect_quiet;		/* #811: resumed without the line */

static struct trap_record last_trap;

/*
 * ⚠️ One place that fills the record, because there were two and they differed.
 *
 * The ring-3 arm recorded the segment base %gs arrived with and the kernel arm
 * did not, so that field read as "the base was zero" after a kernel fault
 * instead of "this path does not know" — the same field meaning two things
 * depending on which arm ran, which <trap/trap.h> says about the paranoid
 * record is worse than having no field at all.
 *
 * Nothing had noticed because only the ring-3 test read it.  A second reader
 * is all it would have taken, and adding two more fields (#409) is exactly
 * that second reader.
 */
static void trap_record_frame(const struct trap_frame *frame)
{
	last_trap.vector = frame->vector;
	last_trap.error = frame->error;
	last_trap.rip = frame->rip;
	last_trap.cr2 = read_cr2();
	last_trap.cs = frame->cs;
	last_trap.gs_base = rdmsr(MSR_GS_BASE);
	last_trap.rsp = frame->rsp;
	last_trap.frame = (uint64_t)(uintptr_t)frame;
	last_trap.rbp = frame->rbp;
	/* #659: walked now, while it is the stack; see <trap/trap.h>. */
	last_trap.bt_depth = x86_64_backtrace_probe(frame->rbp,
						    &last_trap.bt_first,
						    "x86_64_boot",
						    &last_trap.bt_reached_boot);
	/*
	 * The flags this handler is running with, for #792: read here, where
	 * the handler is live, so a probe that set DF and AC before the trap
	 * can check the entry cleared them.  Nothing between the gate and this
	 * point sets either, so it is the entry's doing that shows.
	 */
	last_trap.handler_rflags = read_rflags();
	last_trap.caught = 1;
}

void trap_expect(uint64_t vector, uint64_t resume_rip)
{
	trap_expect_either(vector, vector, resume_rip);
}

static void expect_arm(uint64_t vector, uint64_t or_vector,
		       uint64_t resume_rip, int quiet)
{
	expect_vector = vector;
	expect_vector_too = or_vector;
	expect_resume = resume_rip;
	expect_quiet = quiet;
	expect_armed = 1;
	last_trap.caught = 0;
}

void trap_expect_either(uint64_t vector, uint64_t or_vector,
			uint64_t resume_rip)
{
	expect_arm(vector, or_vector, resume_rip, 0);
}

void trap_expect_quiet(uint64_t vector, uint64_t resume_rip)
{
	expect_arm(vector, vector, resume_rip, 1);
}

void trap_expect_cancel(void)
{
	expect_armed = 0;
}

/* The same idea for the faults that arrive from ring 3; see <trap/trap.h>. */
static uint64_t user_resume_rip;
static uint64_t user_resume_rsp;
static int user_expect_armed;

void trap_expect_user(uint64_t resume_rip, uint64_t resume_rsp)
{
	user_resume_rip = resume_rip;
	user_resume_rsp = resume_rsp;
	user_expect_armed = 1;
	last_trap.caught = 0;
}

const struct trap_record *trap_last(void)
{
	return &last_trap;
}

/* The other record, for the four vectors that take the paranoid entry. */
static struct trap_paranoid_record last_paranoid;

const struct trap_paranoid_record *trap_last_paranoid(void)
{
	return &last_paranoid;
}

void trap_paranoid_forget(void)
{
	last_paranoid.taken = 0;
}

void trap_dispatch_paranoid(struct trap_frame *frame, uint64_t gs_on_entry,
			    uint64_t swapped)
{
	/*
	 * Recorded before the handler runs, because the handler is entitled to
	 * halt: a machine check that reports and stops should still have left
	 * behind the evidence that its entry got %gs right, and a record
	 * written afterwards would only exist for the traps that were survived.
	 *
	 * gs_on_dispatch is read from the machine rather than inferred from the
	 * other two.  Inferring it would be checking the entry's arithmetic
	 * against itself; reading it asks whether the instruction actually ran.
	 */
	last_paranoid.vector = frame->vector;
	last_paranoid.rip = frame->rip;
	last_paranoid.cs = frame->cs;
	last_paranoid.gs_on_entry = gs_on_entry;
	last_paranoid.gs_on_dispatch = rdmsr(MSR_GS_BASE);
	last_paranoid.swapped = swapped;
	last_paranoid.taken = 1;

	trap_dispatch(frame);
}

/*
 * Turn a pending AST into a context switch, on the way out of an interrupt
 * (#459).
 *
 * The clock finding a quantum over and raising AST_QUANTUM is only half of
 * preemption: something has to look at what was raised.  Nothing did -- the
 * word `need_ast' did not appear in this file or in entry.S -- so the clock
 * ticked, the quantum expired, and the processor carried on running the same
 * thread forever.  Measured before this existed: three threads bound to one
 * processor, the first one scheduled ran for a full second and the other two
 * counters stayed at zero.
 *
 * In C rather than in the return path in assembly, unlike i386, which checks
 * need_ast in three places in locore.S.  There is one return path here and it
 * already calls into C with the frame in hand, so a check written here is
 * read by anyone reading the dispatch -- and a context switch that happens
 * from a C frame is easier to reason about than one that happens between two
 * instructions of an epilogue.
 *
 * ⚠️ Only on the way back to a preemptable context.  Switching away from a
 * kernel path that is holding a lock is not preemption, it is a deadlock with
 * extra steps: the level is raised precisely so this cannot happen, and
 * ast_taken() is entitled to assume the caller is at a point where blocking
 * is legal.
 */
/*
 * What a return to RING 0 is entitled to take (#463).
 *
 * Not everything.  ast_taken() dispatches several kinds of work, and they do
 * not all belong at an arbitrary instruction boundary inside the kernel:
 *
 *   AST_BLOCK, AST_QUANTUM, AST_URGENT are about which thread owns this
 *   processor.  Their handler is thread_block_reason(), they are the whole
 *   point of preemption, and they are legal anywhere the preemption level
 *   says so -- which is the test below.
 *
 *   AST_APC is a RETURN-TO-USER hook, and kern/thread_act.c says so in as
 *   many words: nudge() exists to "ensure that the thread will execute
 *   its returnhandlers before it next executes any of its USER-level code".
 *   Its handler, act_execute_returnhandlers(), takes thread_mutex_lock() -- a
 *   mutex -- and special_handler() ends by parking the thread in
 *   assert_wait()/thread_block() when it is suspended.  Neither is safe in
 *   the middle of kernel work.
 *
 * Taking it there cost both of the failures this issue records.  A thread
 * with an assert_wait() outstanding reached for that mutex and tripped
 * kern/lock.c's mutex_lock_assert_safe(), which forbids exactly that because
 * the mutex would block and the pending wakeup would be lost.  And a thread
 * still suspended between thread_setrun() and thread_resume() was parked by
 * special_handler() on &suspend_count after the wakeup for it had already
 * gone by -- a machine that simply stopped, with no assertion at all.
 *
 * ⚠️ Deferred, not dropped, and that is a property of ast_taken() rather than
 * a hope: it computes `reasons = need_ast[cpu] & mask' and clears only what
 * it took, so a bit outside the mask stays pending for the next return that
 * can have it.  The nine other callers of act_execute_returnhandlers() are
 * unaffected -- every one of them is a point where a thread CHOSE to check,
 * which is what makes them safe and what makes this one different.
 *
 * ⚠️ And it is what i386 already does.  There the kernel is not preemptible
 * at all and ASTs from kernel mode are AST_URGENT alone.  This does not
 * invent a rule; it stops x86-64 being the only machine that breaks the one
 * the machine-independent code was written against.
 */
#define	AST_KERNEL_SAFE		AST_PREEMPT

void thread_return_ast(void);		/* below: the loop both share */

static void
trap_take_ast(struct trap_frame *frame)
{
	unsigned	 cpu = cpu_number();
	ast_t		 take;
	thread_t	 thread;

	/*
	 * 🔴 AND THE THREAD'S OWN, ON THE WAY BACK TO RING 3 (#603).
	 *
	 * act_set_apc() writes a stop into the thread, and copies it into
	 * need_ast[] only on its caller's own processor.  For a thread
	 * running on another one, the copy waits for that processor's AST
	 * interrupt, whose handler runs ast_check() -- act_set_apc() sends it
	 * since #925, thread_wait() before that -- or for its tick.  Under
	 * KVM on five of six GitHub runners with an AMD EPYC 9V45, act_test's
	 * arm seven touched up to 1645 pages inside thread_suspend(), against
	 * at most 50 on the other runners: the copy came hundreds of faults
	 * late there.  A thread that lives in faults is in this kernel at every
	 * page, so it looks at its own work here and stops at the next
	 * one, whatever the interrupt does.  Ring 3 only: ring 0 runs no
	 * return handlers.
	 */
	if ((frame->cs & 3) == USER_RPL && (thread = current_thread()) != THREAD_NULL)
		ast_propagate(thread, cpu);

	if (need_ast[cpu] == AST_NONE) {
		/*
		 * #622: back to ring 3 all the same, so the profile hears it, as
		 * it would have from thread_return_ast().  Interrupts are off
		 * from here to the iretq -- the handlers run with them off and
		 * fault_in() turns them off again -- so no switch can come
		 * between the stamp and the return it stands for.
		 */
		if ((frame->cs & 3) == USER_RPL)
			SP_LEFT();
		return;
	}

	/*
	 * Ring 3 is always safe to preempt.  Ring 0 is safe only where the
	 * kernel says so, and it says so with the preemption level: that
	 * counter exists precisely to mark the spans in which a processor must
	 * not be taken away, and every path that holds something raises it.
	 *
	 * ⚠️ THAT LAST CLAUSE WAS NOT TRUE WHEN IT WAS WRITTEN, and #490 is
	 * what made it so.  assert_wait() is a path that holds something --
	 * the caller still owns its lock, and the thread is already TH_WAIT --
	 * and it did not raise the level, so this guard was asked about a span
	 * it could not see.  A comment that states the property the code is
	 * missing reads as coverage, which is how the window survived #463
	 * being closed against the same instrument.
	 *
	 * Consulting it rather than refusing ring 0 outright, because until
	 * #422 brings up userland every thread this kernel has IS a kernel
	 * thread -- a rule of "ring 3 only" would mean nothing is ever
	 * preempted, on a machine whose whole scheduler is kernel threads.
	 *
	 * ⚠️ It is a weaker guarantee than i386's marked safe points, and the
	 * difference is real: a path that holds a lock without raising the
	 * level would be preempted here and not there.  Narrowing this is
	 * exactly the reading #454 carries -- deciding, call site by call
	 * site, which of the two things each one meant.  Until then the level
	 * is what the tree offers, and the alternative is no preemption at
	 * all.
	 *
	 * 🔥 AND WHAT THE TREE OFFERED WAS A CONSTANT (#461).
	 *
	 * get_preemption_level() is defined in <kern/cpu_data.h> as `return 0'
	 * whenever MACH_RT is off, which it is on both of this kernel's
	 * targets, and disable_preemption() is defined as nothing.  So the
	 * paragraph above described a mechanism that was not there: EVERY path
	 * holding a lock was a path that had not raised the level, and this
	 * test could never once have been true.
	 *
	 * It cost a deadlock.  A thread preempted here while holding a spin
	 * lock; the other processors reaching for the same lock from interrupt
	 * context, where the gate has already cleared IF; and then nothing left
	 * that could schedule the holder.  Four processors spinning on one
	 * instruction with interrupts off -- one boot in six of the #461 test,
	 * four in six once idle processors halted instead of polling.
	 *
	 * So the level is now real on this target: x86_64/cpu_data.h supplies
	 * it out of the per-CPU block, and <kern/cpu_data.h> takes it whenever
	 * a machine says it has one.  The test below is unchanged and finally
	 * tests something.
	 */
	/*
	 * 🔴 AND THE SPL, WHICH THIS NEVER ASKED (#558).
	 *
	 * The level marks the spans that hold something.  The interrupt level
	 * marks Mach's older critical sections, and the machine-independent
	 * code leans on those just as hard: data shared with an interrupt
	 * handler and guarded by spl alone, and the scheduler's own sections
	 * under splsched().  A thread taken off the processor inside one leaves
	 * it open for as long as it is off -- the next thread runs at its own
	 * level, and the handler the section was excluding runs over the half-
	 * done work.
	 *
	 * It was reachable, and by the one class that gets through: at
	 * splsched() only class fifteen is delivered, the cross-calls, and
	 * their return comes through here.  #558's first defect was a thread
	 * preempted inside assert_wait() at splsched() by exactly such a return,
	 * after TH_WAIT and before the level went up; the mach_msg() fast path
	 * says in so many words that it depends on the opposite -- "spl is
	 * STILL held from the receiver claim above ... do not lower it until
	 * after switch_context()" -- with TH_WAIT already set under imq_lock
	 * and the receiver claimed but on no run queue.
	 *
	 * 🔑 It is the rule of the family this kernel comes from, translated.
	 * There splsched() disables interrupts, and a return from an interrupt
	 * preempts kernel code only when the interrupted context had them
	 * enabled.  Here the level is software and IF stays on, so the flag
	 * says nothing and the level has to be asked instead.
	 *
	 * ⚠️ Deferred, not dropped, as for the level: need_ast keeps the bit,
	 * and the next return that finds SPL0 -- the next tick, at the latest --
	 * takes it.  One tick of latency on a preemption that arrived inside a
	 * critical section, against a section broken open.
	 */
	if ((frame->cs & 3) == USER_RPL) {
		/*
		 * 🔴 UNTIL NONE IS PENDING, NOT ONCE (#603).
		 *
		 * ast_taken() takes what is pending when it looks, and after the
		 * return handlers it leaves with "auto-retry will catch anything
		 * new": it is written to be called in a loop.  i386's
		 * return_from_trap jumps back into its own check, and
		 * thread_return_ast() below loops, for the reason it gives.  This
		 * took one pass -- and a thread preempted here blocks inside
		 * ast_taken(), and resumes right here.  An AST_APC raised
		 * while it was off the processor was set on its processor at
		 * dispatch and never looked at: act_test's arm eight, at one
		 * processor, counted a spinner asked to stop running up to 1.9
		 * million turns inside thread_suspend().
		 *
		 * So a return to ring 3 is the same loop as the other four ways
		 * back to ring 3, by being the same function.
		 */
		thread_return_ast();
		return;
	} else {
		if (get_preemption_level() != 0)
			return;
		if (splget() != SPL0)
			return;
		take = AST_KERNEL_SAFE;
	}

	/*
	 * And nothing at all if none of what is pending is ours to take.
	 *
	 * ⚠️ Asked again, against the mask, and not left to the AST_NONE test
	 * at the top.  A kernel thread with AST_APC pending and nothing else
	 * would otherwise fail that test on EVERY trap return for as long as
	 * the bit stayed set -- which, until this target has user mode (#422),
	 * is for ever -- and pay for the whole of ast_taken() each time to
	 * decide there was nothing to do.
	 */
	if ((need_ast[cpu] & take) == 0)
		return;

	ast_taken(FALSE, take, splsched());
}

/*
 * The same check, for the four ways of leaving the kernel that are not a trap
 * return (#422).
 *
 * 🔥 They did not have one, and that is how bootstrap could not create a
 * thread.
 *
 * thread_create() makes a new thread runnable with AST_APC pending and its
 * suspend_count at one, and the comment beside it says it "will
 * immediately suspend itself".  The suspending is done BY the AST: the handler
 * sees suspend_count and blocks the thread, and it is that block which holds
 * the thread still until its creator has called thread_set_state and
 * thread_resume.
 *
 * On i386 thread_bootstrap_return is a label on return_from_trap, so the check
 * is simply there.  Here the three entry points in entry.S went straight to
 * act_user_frame -- which panics, correctly, because a thread that has never
 * run has no frame yet.  The message was about thread state and the cause was
 * an AST nobody looked at: pthread_create's first thread died before its
 * creator could reach the next statement.
 *
 * ⚠️ AST_ALL unconditionally, and no preemption-level test.  Every one of these
 * paths is a return TO USER by construction -- entry.S says so where it
 * swapgs's without testing -- so the ring-0 question trap_take_ast has to ask
 * does not arise here.
 *
 * ⚠️ A loop, as i386's `jmp return_from_trap' is a loop: taking one AST can
 * raise another, and the thread must not reach ring 3 with one outstanding.
 * One whose handler blocks goes on from there when it runs again, and comes
 * round to look once more.
 *
 * 🔴 THE LAST LOOK IS TAKEN WITH INTERRUPTS OFF, AND THEY STAY OFF (#617).
 *
 * need_ast[cpu_number()] is two reads, the processor's number and then its
 * word, and they were made at level zero with interrupts on -- where this
 * kernel preempts, and a preempted thread may resume on any processor.  One
 * preempted between the two read the word of the processor it had left.
 * Caught live under TCG, where in one build the second read crossed a page
 * boundary and so began a translation block of its own: an embryo from
 * thread_create(), which takes its first AST_APC here to suspend itself,
 * found nothing in the other processor's word and went to ring 3 with a
 * frame of zeros.  Its task died of a fault at address 0 while its creator
 * waited in thread_stop_wait() for it to stop -- and that wait is what
 * preempts it there: thread_stop() sets TH_SUSP and thread_wait() knocks.
 *
 * With interrupts off nothing can take the thread away between the two
 * reads, and an AST another processor raises after the last look waits, as
 * an interrupt, until iretq has put the thread in ring 3, where it is taken
 * on the way back.  i386 never needed this: its kernel does not preempt.
 *
 * ⚠️ So this RETURNS WITH INTERRUPTS OFF, and its callers count on it: the
 * three tails in trap/entry.S go to iretq through act_user_return_frame(),
 * which does not block -- except to give the thread a #GP its rip has asked
 * for, and then it never comes back to the tail (#780) -- and reach swapgs
 * with the flag still clear -- an interrupt
 * between swapgs and iretq would find a ring-0 frame and the user's %gs; the
 * syscall return clears it itself a few instructions later; trap_take_ast()
 * was called with it clear and goes back to an interrupt return.
 */
/*
 * #617: a return to ring 3 that leaves with an AST still pending on the
 * processor it leaves from.  Counted, and the first one kept, for the idle
 * loop to say in thread context -- this is the way out of the kernel, the
 * wrong place to print from.
 */
static volatile uint32_t	return_ast_left;
static volatile uint32_t	return_ast_said;
static void			*return_ast_thread;
static uint32_t			return_ast_bits;
static int			return_ast_read_on, return_ast_left_on;

#if	UROS_DEVELOPMENT
/*
 * 🔴 AND NO THREAD ASKED TO STOP GOES BACK TO RING 3 (#1069).
 *
 * #617's count looks at the processor's word, and a stop lives first in the
 * thread: thread_suspend() puts AST_APC there (install_special_handler()),
 * and need_ast[] gets it only when something copies it across.  A copy that
 * never came leaves need_ast[] clear, the loop below has nothing to take and
 * #617 nothing to count -- and a thread whose suspend_count says stop goes
 * back to ring 3 and runs.  act_test [8] counted a spinner turning for a tick
 * inside thread_suspend() once in about 85,000 boots at one processor, and
 * #617's line was not in that boot's log.  At one processor nothing can raise
 * the count under this check, interrupts being off, and whoever raised it
 * before had set the AST first (#1203); at more, another
 * processor's thread_suspend() can, with its interrupt still to come, and the
 * count is said apart.  A development kernel's, the guard of the class; a
 * release kernel has none (#1067).
 */
static volatile uint32_t	return_stop_left;
static volatile uint32_t	return_stop_said;
static void			*return_stop_thread;
static int			 return_stop_count, return_stop_on;
#endif	/* UROS_DEVELOPMENT */

#if	UROS_DEVELOPMENT
/*
 * 🔴 AND NO WAY BACK TO RING 3 FORGETS TO ASK (#1017).
 *
 * thread_return_ast() takes the two counts above at its own end, so a way back
 * that does not call it is one that nobody counts.  475-ast takes the call out
 * of the system call's, and no test saw it for six weeks: the threads they
 * asked with had begun to go back by another way (#771).  So each way back asks
 * this at its own end, by what one that forgot leaves behind: this processor's
 * word, with something in it.
 *
 * Interrupts are off since thread_return_ast(), and only the processor itself
 * writes its word (<kern/ast.h>), so after a way back that asked there is
 * nothing in it.  One that did not may have come here with them on, and they go
 * off for the look: the tails turn them off a few instructions later.
 */
static volatile uint32_t	return_unasked;
static volatile uint32_t	return_unasked_said;
static void			*return_unasked_thread;
static uint32_t			return_unasked_bits;
static int			return_unasked_on, return_unasked_by;

void
trap_left_unasked(int by)
{
	thread_t	thread = current_thread();
	ast_t		left;
	int		cpu;

	interrupts_disable();
	cpu = cpu_number();
	left = need_ast[cpu] & AST_ALL;
	if (left == AST_NONE || thread == THREAD_NULL)
		return;
	if (atomic_add32(&return_unasked, 1) == 0) {
		return_unasked_thread = (void *) thread;
		return_unasked_bits = (uint32_t) left;
		return_unasked_on = cpu;
		return_unasked_by = by;
		machine_idle_note();		/* #1026 */
	}
}
#endif	/* UROS_DEVELOPMENT */

static void
return_ast_check(int read_on)
{
	int		now = cpu_number();
	ast_t		left = need_ast[now] & AST_ALL;
#if	UROS_DEVELOPMENT
	thread_t	thread = current_thread();

	if (thread != THREAD_NULL && thread->suspend_count > 0 &&
	    atomic_add32(&return_stop_left, 1) == 0) {
		return_stop_thread = (void *) current_thread();
		return_stop_count = thread->suspend_count;
		return_stop_on = now;
		machine_idle_note();		/* #1026 */
	}
#endif	/* UROS_DEVELOPMENT */

	if (left == AST_NONE)
		return;
	if (atomic_add32(&return_ast_left, 1) == 0) {
		return_ast_thread = (void *) current_thread();
		return_ast_bits = (uint32_t) left;
		return_ast_read_on = read_on;
		return_ast_left_on = now;
		machine_idle_note();		/* #1026 */
	}
}

void
thread_return_ast_report(void)
{
#if	UROS_DEVELOPMENT
	if (return_stop_left != 0 && !return_stop_said) {
		return_stop_said = 1;
		if (machine_info.avail_cpus <= 1)
			printf("trap: %u return(s) to ring 3 of a thread "
			       "asked to stop -- WRONG; the first, thread %p, "
			       "suspend_count %d, processor %d (#1069)\n",
			       (unsigned) return_stop_left, return_stop_thread,
			       return_stop_count, return_stop_on);
		else
			printf("trap: %u return(s) to ring 3 of a thread "
			       "asked to stop, at %d processors, not judged: "
			       "another's stop can land under the check; the "
			       "first, thread %p, suspend_count %d, processor %d "
			       "(#1069)\n", (unsigned) return_stop_left,
			       machine_info.avail_cpus, return_stop_thread,
			       return_stop_count, return_stop_on);
	}
	if (return_unasked != 0 && !return_unasked_said) {
		return_unasked_said = 1;
		printf("trap: %u return(s) to ring 3 with an AST still pending "
		       "-- WRONG; the first by %s, thread %p, processor %d, "
		       "AST 0x%x (#1017)\n", (unsigned) return_unasked,
		       return_unasked_by == BACK_BY_SYSRET ? "SYSRET" : "IRETQ",
		       return_unasked_thread, return_unasked_on,
		       (unsigned) return_unasked_bits);
	}
#endif	/* UROS_DEVELOPMENT */
	if (return_ast_left == 0 || return_ast_said)
		return;
	return_ast_said = 1;
	printf("trap: %u return(s) to ring 3 left with an AST pending -- WRONG; "
	       "the first, thread %p, left processor %d with AST 0x%x after "
	       "reading the word of processor %d (#617)\n",
	       (unsigned) return_ast_left, return_ast_thread,
	       return_ast_left_on, (unsigned) return_ast_bits,
	       return_ast_read_on);
}

void
thread_return_ast(void)
{
	int		cpu;
	thread_t	thread;

	for (;;) {
		interrupts_disable();
		cpu = cpu_number();
		/*
		 * 🔴 THE THREAD'S OWN WORK AT EVERY TURN, NOT ONLY AT A
		 * SWITCH-IN (#1069).
		 *
		 * A stop is written into the thread it is for, and this
		 * processor's word gets it when something copies it across: a
		 * switch-in (ast_context()), act_set_apc() on its own processor,
		 * ast_check() on an AST interrupt, and trap_take_ast() on a trap's
		 * way back (#603).  A thread preempted at a tick blocks inside
		 * ast_taken() and resumes here, in this loop, whose test read only
		 * the processor's word: a copy its switch-in did not make was a
		 * stop never taken.  act_test [8] once counted a spinner turning
		 * for a tick inside thread_suspend() with no line of #617's.  So
		 * the loop reads the thread's work itself, every turn,
		 * whichever way the thread came back, as FreeBSD's doreti reads
		 * td_ast and Linux reads the thread's flags (#1070).
		 * AST_PER_THREAD only: AST_APC is cleared from the thread as
		 * it is taken (act_execute_returnhandlers()) and nothing sets
		 * AST_HALT or AST_TERMINATE there, so the copy cannot keep the
		 * loop turning; AST_SWAPOUT is left as it was.
		 */
		if ((thread = current_thread()) != THREAD_NULL)
			ast_on(cpu, thread->ast & AST_PER_THREAD);
		if ((need_ast[cpu] & AST_ALL) == 0)
			break;
		/*
		 * #1027: the clock's interrupt leaves its timer to be armed as
		 * the next thread is chosen.  What is done here before that,
		 * and may take long or sleep, is done with the timer armed.
		 */
		if (need_ast[cpu] & ~AST_PREEMPT)
			clock_event_settle();
		interrupts_enable();
		ast_taken(FALSE, AST_ALL, splsched());
	}
	return_ast_check(cpu);
	SP_LEFT();		/* #622: when this thread went back to user mode */
}


/*
 * Whether the processor's protection refuses a fault from ring 0 on a user
 * page, or would with the page there (#750): SMEP for a fetch, SMAP for a data
 * access outside a copy, AC clear in the interrupted code's flags.  CR4 is read
 * on the processor that faulted, which every processor shares with the boot one
 * (#639); without either bit the access is allowed, and faults for a page that
 * is missing alone.
 */
static int refused_by_protection(const struct trap_frame *frame)
{
	uint64_t cr4 = read_cr4();

	if ((frame->error & PF_INSTRUCTION) != 0)
		return (cr4 & CR4_SMEP) != 0;
	return (cr4 & CR4_SMAP) != 0 && (frame->rflags & RFLAGS_AC) == 0;
}

/*
 * Resolve a fault, with interrupts as the interrupted code had them (#411).
 *
 * 🔥 An interrupt gate clears IF, and every gate here is one (idt_set()), so a
 * handler runs with interrupts off -- and
 * vm_fault() is not a leaf.  It reaches pmap_enter(), which can unmap a page it
 * is replacing, which shoots the translation down on every processor, which is
 * a cross-call: `ipi: a cross-call with interrupts off would deadlock', and
 * ipi_call_others() says so rather than hanging, which is the only reason this
 * took minutes instead of an afternoon.
 *
 * ⚠️ Restored from the FRAME, not enabled unconditionally.  A fault taken in a
 * section that had interrupts off on purpose must not come back with them on;
 * the interrupted code's own flags are the only right answer, and they are
 * sitting in the frame the entry saved.
 */
/*
 * ⚠️ Returns the kern_return_t and not a boolean, and the difference is not
 * tidiness (#467).  When a fault from ring 3 cannot be resolved, the task's
 * exception handler is told WHY -- EXC_BAD_ACCESS carries the code as its
 * first word -- and a boolean has already thrown that away.  i386 passes the
 * same value to the same place, through user_page_fault_continue().
 */
static kern_return_t
fault_in(vm_map_t map, uint64_t addr, vm_prot_t prot,
	 const struct trap_frame *frame)
{
	kern_return_t	kr;
	boolean_t	had = (frame->rflags & RFLAGS_IF) != 0;
	thread_t	self = current_thread();

	/*
	 * 🔴 NEVER WITH A WAIT DECLARED (#710).  A thread between assert_wait()
	 * and thread_block() must block on its wait or leave it before it
	 * blocks on anything else, and vm_fault() can block: on the map's
	 * lock, held by a thread that is unmapping, or on a page being read
	 * in.  A second wait makes assert_wait() panic in every build, and a
	 * mutex stops a development kernel in mutex_lock_assert_safe().
	 * futex_wait() reads its word a second time at splsched with its wait
	 * declared, and another thread of the task can take the page away in
	 * between -- so a fault taken in the kernel in that state is refused,
	 * not resolved: copyin() then fails through the exception table, and
	 * its caller answers.  Here and not at a call site, because this is
	 * the one place a trap reaches vm_fault() from.  Only on a task's
	 * map: a fault on the kernel's own memory with a wait declared is a
	 * defect of another kind, and goes on to be found as it was.  Ring 3
	 * cannot be in that state, and a fault from it goes on as before.
	 */
	if ((frame->cs & 3) == 0 && map != kernel_map && self != THREAD_NULL
	    && WAIT_DECLARED(self->wait_event, self->state))
		return KERN_FAILURE;

	/*
	 * 🔴 A REFUSAL IS NOT A MISSING PAGE (#750).  A fault from ring 0 on
	 * a task's page that is present was not caused by the page: SMAP
	 * refused a data access made outside a copy, or SMEP refused a fetch.
	 * vm_fault() finds nothing to do for a page that is mapped and
	 * resident, answers success, and the instruction would run again and
	 * fault again, for ever and with nothing in the log -- the loop
	 * x86_64/lib/copy.c tells of the copies (#468), which lift SMAP
	 * around themselves and so never meet this.  Refused here, it goes on
	 * to the exception table, an expectation, or the report.
	 *
	 * And not only once the page is there (#1212).  What the processor
	 * would refuse with it present is not cured by bringing it in, and to
	 * bring it in vm_fault() asks for the map's lock: a pointer to nothing
	 * followed with a simple lock taken stopped a development kernel in
	 * mutex_lock_assert_safe(), with not a word of the address.
	 */
	if ((frame->cs & 3) == 0 && map != kernel_map
	    && refused_by_protection(frame))
		return KERN_PROTECTION_FAILURE;

	if (had)
		interrupts_enable();

	/*
	 * #482.  This closes FP_ENTRY, so that phase is everything from the
	 * handler's first C instruction to the call: the SMAP restore, the
	 * vector dispatch, CR2, choosing the map, and this function's own
	 * decision about the interrupt flag.
	 *
	 * 🔴 What is NOT in it is the assembly entry -- swapgs, the frame save,
	 * and IRETQ on the way back.  Those sit outside every slice and are not
	 * lost: cow_test times the same fault from ring 3, and the difference
	 * between its whole and this one is exactly that assembly.
	 */
	FP_MARK(FP_ENTRY);

	kr = vm_fault(map, trunc_page((vm_offset_t) addr), prot, FALSE);

	if (had)
		interrupts_disable();

	return kr;
}

/*
 * How many traps arrived with SMAP switched off, and whether the last one was
 * still switched off once this had run (#468).
 *
 * Counted rather than flagged because the interesting number is not zero: a
 * fault inside copyin or copyout is ordinary — it is how an address a task
 * does not own becomes an error return — so these say the window exists and
 * is being closed, not that something went wrong.
 */
static uint64_t	ac_traps;
static uint64_t	ac_after_last;

uint64_t trap_smap_lifted_count(void)
{
	return ac_traps;
}

uint64_t trap_smap_after_last(void)
{
	return ac_after_last;
}

/*
 * ── A fault from ring 3, handed to the task (#467) ────────────────────
 *
 * The machine-independent kernel already knows what to do with a thread that
 * has faulted: exception() finds the handler the task or the thread named,
 * sends it a message describing the fault, and either resumes the thread from
 * the state the handler wrote back or terminates it.  Every part of that
 * exists; what did not exist on this target was anything that called it, so a
 * user program that faulted stopped the machine.
 *
 * ⚠️ exception() DOES NOT RETURN.  It ends in thread_exception_return() on the
 * way back to ring 3, or in the thread's termination; the i386 caller marks
 * every call site NOTREACHED for the same reason.  So nothing may be written
 * after it that the fault path still needs.
 *
 * ⚠️ The frame this was called with IS the thread's saved user frame -- a trap
 * from ring 3 lands in the frame context_init() decided, in the thread's pcb
 * (#770), whose end the switch gives the processor as rsp0 and whose address
 * pcb->user holds -- so the state the handler reads is the state that
 * faulted, and the state it writes back is what resumes.  That is not a
 * coincidence to rely on quietly: both come from one field of the context,
 * precisely so there is one claim about those bytes.  A vector with an interrupt stack of its own lands
 * elsewhere, and #DB, the one of them raised from here, is moved by its stub
 * (#650); user_frame_is_saved() below stops the machine rather than hand a
 * handler a frame that is not the thread's.
 */
static void
x86_64_exception(int exc, int code, int subcode)
{
	exception_data_type_t	codes[EXCEPTION_CODE_MAX];

	/*
	 * 🔥 INTERRUPTS ON, and the syscall path already learned this rule
	 * (#411, x86_64/syscall/entry.S): "anything that blocks cannot be
	 * woken, and anything that needs the other processors deadlocks
	 * outright.  Found as `ipi: a cross-call with interrupts off would
	 * deadlock'."  It was found there from a page fault inside a copyin
	 * that wanted a TLB shootdown; here it was found from a task dying
	 * with no exception server, whose termination frees DMA memory and
	 * wants the same shootdown (#527).
	 *
	 * 🔑 UNCONDITIONAL, and that is a statement about who exception() is
	 * for.  It is raised on behalf of ring 3 and only ring 3 -- the two
	 * callers below stand inside `(frame->cs & 3) == USER_RPL', and
	 * user_return_noncanonical() is reached only from a return that was
	 * about to go there (#518, #780) -- and ring 3 cannot have had
	 * interrupts off.  So
	 * there is no case in which the interrupted context wanted them
	 * disabled, and none in which the kernel may keep them so: everything
	 * under exception() takes locks, sends messages and can block.
	 *
	 * ⚠️ Not paired with a disable, unlike fault_in() above.  exception()
	 * does not return -- it ends in the way back to ring 3 or in the
	 * thread's termination -- so there is no path on which the trap
	 * handler's "interrupts off" invariant has to be put back.
	 */
	interrupts_enable();

	codes[0] = code;
	codes[1] = subcode;

	exception(exc, codes, 2);
	/*NOTREACHED*/
}

/*
 * The frame of a trap from ring 3 that is about to block in exception() has to
 * be the thread's own at pcb->user (#650): that is where the handler reads and
 * writes, and what the way back to ring 3 resumes.  One that is not -- a frame
 * left on an interrupt stack -- would have the thread block on a stack the
 * next trap there starts again from, and the handler shown an earlier entry's
 * state.  Asked of pcb->user itself, not of the per-CPU word #DB's stub copies
 * to, so that the two are checked against each other.
 */
static void
user_frame_is_saved(const struct trap_frame *frame)
{
	struct trap_frame *saved = act_user_frame();

	if (frame != saved)
		panic("trap: vector %lu from ring 3 has its frame at %p and not "
		      "at the thread's pcb->user %p, where exception() needs it "
		      "(#650)", (unsigned long) frame->vector, (void *) frame,
		      (void *) saved);
}

/*
 * Ring 3 asked to resume at an address the processor will not resume at (#518,
 * #780).
 *
 * Called from every way back to ring 3, just before the instruction that would
 * refuse the address: the syscall return's slow branch, which its canonical
 * check takes, and trap_user_return_check() below, which the IRETQ returns
 * call.  The address in the thread's frame is non-canonical, so neither SYSRET
 * nor IRETQ can deliver it: SYSRET would fault at kernel privilege on the
 * CALLER's stack, which is CVE-2012-0217, and IRETQ faults at kernel privilege
 * on the stack it stands on -- which, since #770, is the thread's frame in its
 * pcb, so the fault's own frame and the C that reports it would have been
 * written over the pcb and the zone around it.  #518 checked only the first.
 *
 * 🔑 So the fault is synthesised instead of provoked.  It is the same fault the
 * hardware would raise, given to the same thread, with the difference that the
 * kernel is still in a state to give it: %gs is the kernel's, the stack is the
 * kernel's, and the thread's user frame is exactly as ring 3 left it -- which
 * is what its handler has to read to see the bad address and what it writes
 * back to resume somewhere else.
 *
 * ⚠️ EXC_BAD_INSTRUCTION and not EXC_BAD_ACCESS: it is the general protection
 * fault's own pair, the one every other #GP is given below, so a handler that
 * recognises one recognises this.
 *
 * ⚠️ Does not return, for the reason x86_64_exception() does not.
 */
void
user_return_noncanonical(void)
{
	x86_64_exception(EXC_BAD_INSTRUCTION, EXC_X86_64_GPFLT, 0);
	/*NOTREACHED*/
}

/*
 * 🔴 WHETHER A FRAME CAN BE RETURNED THROUGH, ASKED BEFORE IT IS (#780).
 *
 * IRETQ to a non-canonical rip is a general protection fault at CPL 0, before
 * the return commits, on both vendors (SDM Vol. 2A, 253666-093US, IRET,
 * "64-Bit Mode Exceptions": "If the return instruction pointer is
 * non-canonical"; APM Vol. 3, 24594 Rev. 3.39, IRET, whose check comes before
 * IRET_PROTECTED_TO_OUTER_PRIV -- unlike AMD's SYSRET), and #GP has no stack
 * of its own.  So it is never attempted: the thread gets the
 * fault the hardware would have given it in ring 3, from here, where the
 * kernel is still in a state to give it.  Returns only if the frame can be
 * returned through.
 *
 * Called by both IRETQ returns to ring 3: trap_common's, with the frame the
 * trap built, and the thread-return tail's, through act_user_return_frame().
 * The cs and ss an iretq also checks are not asked here: thread state imposes
 * them, and ring 3 can load no others (#781).
 */
void
trap_user_return_check(const struct trap_frame *frame)
{
#if	UROS_DEVELOPMENT
	trap_left_unasked(BACK_BY_IRETQ);
#endif	/* UROS_DEVELOPMENT */
	if (va_is_canonical(frame->rip))
		return;
	/*
	 * Only a thread can be given a fault.  A ring-3 frame with no thread
	 * behind it is the boot's probe, whose rip is a constant -- so this
	 * says what happened, by name, rather than leaving exception() to find
	 * no thread several calls down.
	 */
	if (percpu()->active_thread == (void *) 0)
		panic("trap: a return to ring 3 at %p, which iretq would refuse, "
		      "with no thread to give the fault to (#780)",
		      (void *) frame->rip);
	user_return_noncanonical();
}

/*
 * thread_user_frame_return was entered with %rsp off the top of its kernel
 * stack (entry.S).  Each of the three tails that jump there puts it at the
 * top and balances its one call, so one of them kept the stack it was called
 * on: every exception answered "resume" would bring the thread back a level
 * deeper, into memory below the stack that nothing guards (#780).
 */
void
trap_tail_off_its_stack(uint64_t top, uint64_t rsp)
{
	panic("trap: a return to ring 3 came into the shared tail with %%rsp %p, "
	      "not at the top of its kernel stack, %p (#780)",
	      (void *) rsp, (void *) top);
}

/*
 * Which Mach exception a vector is, and what the handler is told about it.
 *
 * Straight from i386's user_trap(), because it is the same architecture
 * answering the same question -- the codes even have the same values, under
 * EXC_X86_64_* names that <mach/x86_64/exception.h> has carried since #413 and
 * that nothing had ever used.  This is their first consumer.
 *
 * ⚠️ The subcode for the four faults that carry a selector is the error code's
 * low sixteen bits, which name the descriptor -- not the whole error word.
 * The upper bits are the flags that say WHERE the selector came from, and a
 * handler reading them as part of a selector would be told about a descriptor
 * that does not exist.
 */
static boolean_t
user_fault_exception(const struct trap_frame *frame,
		     int *exc, int *code, int *subcode)
{
	*code = 0;
	*subcode = 0;

	switch (frame->vector) {
	case T_DIVIDE_ERROR:
		*exc = EXC_ARITHMETIC;	*code = EXC_X86_64_DIVERR;	break;
	case T_DEBUG:
		*exc = EXC_BREAKPOINT;	*code = EXC_X86_64_SGLSTP;	break;
	case T_BREAKPOINT:
		*exc = EXC_BREAKPOINT;	*code = EXC_X86_64_BPTFLT;	break;
	case T_OVERFLOW:
		*exc = EXC_ARITHMETIC;	*code = EXC_X86_64_INTOFLT;	break;
	case T_BOUND_RANGE:
		*exc = EXC_SOFTWARE;	*code = EXC_X86_64_BOUNDFLT;	break;
	case T_INVALID_OPCODE:
		*exc = EXC_BAD_INSTRUCTION; *code = EXC_X86_64_INVOPFLT; break;
	case T_INVALID_TSS:
		*exc = EXC_BAD_INSTRUCTION; *code = EXC_X86_64_INVTSSFLT;
		*subcode = (int) (frame->error & 0xffff);		break;
	case T_SEGMENT_NOT_PRESENT:
		*exc = EXC_BAD_INSTRUCTION; *code = EXC_X86_64_SEGNPFLT;
		*subcode = (int) (frame->error & 0xffff);		break;
	case T_STACK_FAULT:
		*exc = EXC_BAD_INSTRUCTION; *code = EXC_X86_64_STKFLT;
		*subcode = (int) (frame->error & 0xffff);		break;
	case T_GENERAL_PROTECTION:
		*exc = EXC_BAD_INSTRUCTION; *code = EXC_X86_64_GPFLT;
		*subcode = (int) (frame->error & 0xffff);		break;
	case T_ALIGNMENT_CHECK:
		*exc = EXC_BAD_INSTRUCTION; *code = EXC_X86_64_ALIGNFLT;	break;
	/*
	 * 🔴 The x87 arm has a side effect, and it is not optional (#515).
	 *
	 * x87 reports a numeric error at the next WAITING instruction, so the
	 * flag in the status word is what raises #MF -- and it rides in the
	 * thread's own saved state across a switch, because XRSTOR puts it
	 * back.  A handler that answers KERN_SUCCESS therefore sends the
	 * thread to the instruction that reported the error, where it faults
	 * again, for ever.  Measured before the fix: the exception arrived
	 * with the right subcode and the thread never came back.
	 *
	 * fpu_take_x87_error() reads the faulting status word and clears the
	 * condition, in that order, on the live registers -- which are the
	 * faulting thread's, this kernel never having armed CR0.TS.  The
	 * status word goes out as the subcode, which is where a handler reads
	 * WHICH numeric error it was.
	 *
	 * ⚠️ #XF needs none of it.  It is PRECISE: the division raises it, the
	 * MXCSR flag is only a record, and a resumed thread re-executes the
	 * division whatever the kernel does.  Clearing would destroy the one
	 * piece of evidence and change nothing.
	 */
	case T_FPU_ERROR:
		*exc = EXC_ARITHMETIC;	*code = EXC_X86_64_EXTERRFLT;
		*subcode = (int) fpu_take_x87_error();			break;
	case T_SIMD_ERROR:
		*exc = EXC_ARITHMETIC;	*code = EXC_X86_64_SSEFLT;	break;
	default:
		/*
		 * ⚠️ FALSE, not a default exception.  A vector with no meaning
		 * for a user program -- a double fault, a machine check, an
		 * unclaimed interrupt -- is not the task's business, and
		 * inventing an exception for it would send a server a message
		 * it cannot act on while losing the report that says what
		 * really happened.  Those still stop the machine, and should.
		 */
		return FALSE;
	}

	return TRUE;
}

/*
 * 🔴 A BREAKPOINT THAT NOBODY HERE ARMED (#742).
 *
 * This kernel arms a debug register in two places: #440's window test, once
 * at boot, which then clears every one of them and reads them back, and ddb,
 * whose breakpoints ddb_breakpoint_hit() has already answered for.  On
 * GitHub's Xeon 6973P-C runners, under KVM, DR0 and DR7 came back holding the
 * window test's values long after the read-back had found them clear, and the
 * next syscall stopped the machine on syscall_entry.  Nothing in the guest
 * wrote them; nothing in the guest can stop whatever did.  So this keeps it
 * from stopping the machine: a breakpoint that fires while the window test is
 * not waiting for one, and that ddb did not set, is cleared with every other
 * debug register, said, and the instruction resumed.
 *
 * Said here, in the handler, as the expected traps say they are resuming:
 * through the wire, inside the console's report (#702).  This can be the
 * syscall entry's window, on the debug stack with interrupts off, which is
 * where the report that used to stop the machine was printed too.  In full
 * the first time, with what the registers held; after that at the 2nd, 4th,
 * 8th time and so on, since what did it once may do it at every syscall.
 * scripts/merge-test-x86_64.sh counts the boots that say "the debug registers
 * came back".
 */
static volatile uint64_t debug_came_back_count;

static int debug_came_back(struct trap_frame *frame)
{
	uint64_t dr6 = read_dr6();
	uint64_t dr7 = read_dr7();
	uint64_t n;
	int fired = 0;

	if (expect_armed && expect_vector == T_DEBUG)
		return 0;		/* the window test's own, answered below */
	for (unsigned i = 0; i < DR_COUNT; i++)
		if ((dr6 & DR6_HIT(i)) && (dr7 & (3UL << (2 * i))))
			fired = 1;
	if (!fired)
		return 0;		/* a single step, or no slot enabled */

	n = atomic_add64(&debug_came_back_count, 1) + 1;
	if ((n & (n - 1)) == 0) {
		cons_report_begin();
		if (n == 1) {
			tputs("UrMach x86-64: breakpoint at ");
			tputhex(frame->rip);
			tputs(" on processor ");
			if (lapic_present() && apic_to_cpu(lapic_id()) >= 0)
				tputdec((unsigned) apic_to_cpu(lapic_id()));
			else
				tputc('?');
			tputs(", armed neither by #440's window test nor by ddb"
			      " — the debug registers came back; cleared again,"
			      " resuming (#742)\r\n");
			report_debug_registers();
		} else {
			tputs("UrMach x86-64: the debug registers came back ");
			tputdec(n);
			tputs(" times so far, each cleared again (#742)\r\n");
		}
		cons_report_end();
	}

	write_dr7(DR7_RESET);
	for (unsigned i = 0; i < DR_COUNT; i++)
		write_dr(i, 0);
	write_dr6(DR6_RESET);

	/*
	 * Not needed with DR7 clear, since nothing is left to fire on the
	 * instruction; set anyway, as the expected path below sets it, so that
	 * a breakpoint the clearing did not reach still cannot hold the
	 * processor on the same instruction.
	 */
	frame->rflags |= RFLAGS_RF;
	return 1;
}

void trap_dispatch(struct trap_frame *frame)
{
	/*
	 * Why the page fault below could not be resolved, kept for the task's
	 * exception handler (#467).  KERN_SUCCESS while no fault has been
	 * attempted, so a non-page-fault carries a code that means "not this".
	 */
	kern_return_t	fault_kr = KERN_SUCCESS;
	uint64_t	fault_addr = 0;

	/*
	 * #482, and it is the first statement for a reason: "trap entry" is one
	 * of the phases, and a phase cannot be measured from a point after it.
	 *
	 * ⚠️ For every trap this kernel takes, not only for page faults.  The
	 * cost is one timestamp and a dozen stores on every interrupt in a
	 * measuring build, and the alternative -- deciding first whether this
	 * trap is interesting -- puts the decision inside the interval it is
	 * timing.  A trap that turns out not to be a copy-on-write fault simply
	 * never commits.
	 *
	 * The frame's address is the sample's owner, which is how a nested trap
	 * is caught without a counter anyone has to remember to decrement on
	 * each of this function's ten exits.
	 */
	FP_BEGIN(frame);

	/*
	 * ── SMAP back on, for the handler (#468) ──────────────────────────
	 *
	 * The processor does not clear EFLAGS.AC on a fault.  So a trap taken
	 * inside a bracketed copy — which is the ordinary way copyin reports
	 * an address a task does not own — runs every line below with SMAP
	 * lifted, and any stray kernel pointer into the user half quietly
	 * works instead of faulting.  The one place the kernel is allowed to
	 * touch user memory would be lending that permission to the whole
	 * fault path.
	 *
	 * Clearing it here rather than restoring it on the way out is what
	 * makes it free to get right: IRETQ reloads the flags the trap saved,
	 * so the interrupted copy resumes with its own AC still set and needs
	 * no cooperation from this end.
	 *
	 * ⚠️ The paranoid entry (#440) writes its record a few instructions
	 * before calling this, and those instructions read MSRs and kernel
	 * memory only.  Every other entry — fault, interrupt, IPI — reaches
	 * this line first.
	 */
	if (read_rflags() & RFLAGS_AC) {
		pmap_user_access_end();
		ac_traps++;
		ac_after_last = read_rflags() & RFLAGS_AC;
	}

	/*
	 * ⚠️ What ring 3 was using as a stack selector was printed here while
	 * #477 was being found, with the count of SYSRETs beside it, and that
	 * pairing is what named the cause: every entry reached by iretq showed
	 * 0x23 and every entry reached by SYSRET showed 0x20, on one boot.
	 *
	 * It is not here now because the invariant is checked instead of
	 * watched -- <cpu/desc.h>'s two static assertions make the base that
	 * produced 0x20 refuse to compile, and act_user_frame() refuses to hand
	 * out a frame whose selectors have been overwritten.  A measurement
	 * that has become a check does not need to keep printing.
	 */

	/*
	 * An interrupt somebody asked for, before any of the fault machinery:
	 * it is not a fault, it has no error code to report, and the expected-
	 * trap arrangement below is about instructions that failed, which this
	 * is not.
	 */
	if (frame->vector >= T_EXTERNAL_FIRST) {
		trap_handler_t h = ext_handler[frame->vector - T_EXTERNAL_FIRST];
		unsigned cpu = cpu_number();

		/* #1024: the delivery, before anything can hold it back */
		if (cpu < NCPUS && frame->vector < IDT_VECTORS)
			vector_deliveries[cpu][frame->vector - T_EXTERNAL_FIRST]++;

		if (h != 0) {
			/*
			 * The priority level first. A vector whose class is at
			 * or below it is noted and left for later — the
			 * acknowledgement below still happens, because the
			 * local APIC would otherwise hold that class busy and
			 * the deferral would become a silence.
			 */
			if (spl_defer(frame->vector)) {
				/* #857: the lines' machine layer, told first */
				urmach_device_md_irq_deferred(frame->vector);
				lapic_eoi();
				return;
			}

			/*
			 * #757: the machine-independent interrupt level, which
			 * <kern/cpu_data.h> reads and i386's locore.S keeps --
			 * and which nothing on this target wrote, so that
			 * get_interrupt_level() answered 0 inside every handler.
			 * The console asks it who is writing: a thread, or a
			 * processor in an interrupt, which is not the thread it
			 * interrupted.  Around the handler only, as for a replay
			 * (trap_replay_vector()): the AST below is the thread's.
			 */
			cpu_data[cpu_number()].interrupt_level++;
			h(frame);
			cpu_data[cpu_number()].interrupt_level--;
			trap_take_ast(frame);
			/*
			 * #1027: and the clock's timer armed, where no thread
			 * was chosen.  With interrupts off, as the gate left
			 * them: a thread preempted in there comes back with its
			 * own flags, which the switch keeps.
			 */
			clock_event_settle();
			return;
		}
		/* Nobody claimed it — fall through and say so. */
	}

	/*
	 * The machine-independent kernel asking for the debugger (#428).
	 *
	 * Debugger() raises a breakpoint precisely so that this frame exists
	 * and describes its caller rather than the debugger.  Checked here,
	 * against a per-processor flag that only Debugger() sets, so that a
	 * breakpoint from anywhere else -- the boot self-test's, or an `int3'
	 * left in code under examination -- cannot be mistaken for one.
	 *
	 * ⚠️ Returns, where every other arm of this function halts, and it
	 * must: Debugger() is a CALL and its callers carry on afterwards.
	 * kern/debug.c's panic() is the one that proves it -- on a double
	 * panic it unlocks, restores the level and returns from Debugger() so
	 * an operator can continue.  `int3' is a trap rather than a fault, so
	 * the saved rip is already past it and resuming needs nothing else.
	 */
	/*
	 * The debugger stopping this processor (#428).
	 *
	 * Checked before the fault report, because an NMI that reaches the
	 * report is treated as a fault and halts -- which is the right answer
	 * for a real one and the wrong one for a processor being held still so
	 * that an operator can look at it.
	 *
	 * ddb_park_here() answers FALSE when no debugger owns the machine, so
	 * a genuine NMI falls through to the report exactly as before.
	 */
	if (frame->vector == T_NMI && ddb_park_here(frame))
		return;

	/*
	 * One of the debugger's breakpoints (#428).
	 *
	 * Before the expected-trap machinery below, and harmless to it: the
	 * table is empty until an operator sets something, so the boot
	 * self-test that arms DR0 for the swapgs window (#440) falls straight
	 * through exactly as before.
	 */
	if (frame->vector == T_DEBUG && ddb_breakpoint_hit(frame))
		return;

	/* And one nobody here set: see debug_came_back() (#742). */
	if (frame->vector == T_DEBUG && debug_came_back(frame))
		return;

	if (frame->vector == T_BREAKPOINT && ddb_debugger_entry(frame))
		return;

	/*
	 * A fault from ring 3, which is recoverable because of where it came
	 * from rather than what it was.  Checked before the vector-matching
	 * arrangement below, since that one resumes on the current stack and
	 * this frame's stack belongs to a user program.
	 */
	if (user_expect_armed && (frame->cs & 3) == USER_RPL) {
		user_expect_armed = 0;

		trap_record_frame(frame);

		/*
		 * Every field, not just the instruction pointer: IRETQ in long
		 * mode reloads the stack segment and stack pointer whatever the
		 * privilege change, so leaving the user's there would return to
		 * kernel code standing on a user stack.
		 *
		 * Flags carry interrupts enabled back with them. Returning with
		 * them off would leave the rest of the boot unable to take a
		 * cross-call — a machine that stops answering, from a line that
		 * looks like housekeeping.
		 */
		frame->rip = user_resume_rip;
		frame->rsp = user_resume_rsp;
		frame->cs = KERNEL_CS_SELECTOR;
		frame->ss = KERNEL_DS_SELECTOR;
		frame->rflags = 0x202;
		return;
	}

	/*
	 * An instruction that was allowed to fault (#453).
	 *
	 * Checked before the armed expectation and before anything is
	 * reported, because this is not an exceptional condition: copyin() and
	 * copyout() reaching an address the task no longer has is ordinary,
	 * and the kernel's answer is an error return, not a diagnostic.
	 *
	 * ⚠️ Only for a fault taken in the kernel.  A fault from ring 3 whose
	 * rip happened to equal a kernel address in the table would otherwise
	 * be "recovered" into kernel code with a user context around it, which
	 * is a privilege escalation rather than a recovery.
	 */
	if ((frame->cs & 3) == 0 && frame->vector == T_PAGE_FAULT
	    && !va_is_kernel(read_cr2())) {
		/*
		 * ⚠️ A user address gets vm_fault() FIRST, and the exception
		 * table only if that fails (#411/#467).
		 *
		 * The table is how copyin() and copyout() survive an address a
		 * task does not own: the instruction is allowed to fault and
		 * the call returns an error.  Reaching it first makes it also
		 * the answer for an address the task DOES own and has simply
		 * never touched -- a page that is in the map and not yet
		 * resident -- so a perfectly valid copy fails, and the caller
		 * is told the task does not have the memory it does have.
		 *
		 * i386 makes the same distinction in user_page_fault_continue():
		 * fault it in, and only report a failure when the fault itself
		 * says no.
		 */
		thread_t	thread = current_thread();
		vm_map_t	map = (thread != THREAD_NULL) ? thread->map : VM_MAP_NULL;
		vm_prot_t	prot = (frame->error & PF_WRITE)
				     ? (VM_PROT_READ | VM_PROT_WRITE)
				     : VM_PROT_READ;

		if (map != VM_MAP_NULL
		    && fault_in(map, read_cr2(), prot, frame) == KERN_SUCCESS) {
			/*
			 * #482 here too.  A copyout into a page the task holds
			 * copy-on-write faults at ring 0 on a user address, and
			 * it is the same fault down the same path -- leaving it
			 * out would report a subset while claiming the whole.
			 */
			FP_MARK(FP_RETURN);
			FP_COMMIT(frame);
			return;		/* the copy runs again and succeeds */
		}
	}

	if ((frame->cs & 3) == 0) {
		uint64_t resume = ex_table_lookup(frame->rip);

		if (resume != 0) {
			frame->rip = resume;
			return;
		}
	}

	if (expect_armed && (frame->vector == expect_vector
			     || frame->vector == expect_vector_too)) {
		/*
		 * Disarm first.  If resuming faults again the expectation is
		 * already spent, so the second one is reported rather than
		 * looping through this same path forever.
		 */
		expect_armed = 0;

		trap_record_frame(frame);

		if (!expect_quiet) {
			tputs("UrMach x86-64: expected ");
			tputs(trap_name(frame->vector));
			tputs(" (error ");
			tputhex(frame->error);
			if (frame->vector == T_PAGE_FAULT) {
				tputs(", at ");
				tputhex(read_cr2());
				tputs(frame->error & PF_PRESENT
				      ? ", refused by the mapping"
				      : ", nothing mapped there");
			}
			tputs(") — resuming\r\n");

			/*
			 * ⚠️ Here as well as on the fault report, and that is
			 * the point of putting it here at all.
			 *
			 * The report path only runs on a fault nobody
			 * expected, which ends the boot -- so a description
			 * written only there is exercised on the one occasion
			 * when nobody can afford to find out it was wrong.  The
			 * probes take this arm on every boot, so the sentence
			 * is produced and read where it costs nothing.
			 */
			if (carries_a_selector(frame->vector))
				report_selector_error(frame->error);
		}

		/*
		 * The frame is what iretq will reload, so changing the saved
		 * instruction pointer changes where the return lands.  The
		 * stack pointer is untouched, which is why the resume point
		 * has to be inside the function that armed this: its frame is
		 * still exactly as the faulting instruction left it.
		 *
		 * Unless the caller asked to carry on where it was, which for
		 * a vector that is not the instruction's fault is the only
		 * sensible answer — see TRAP_RESUME_HERE in <trap/trap.h>.
		 */
		if (expect_resume != TRAP_RESUME_HERE) {
			frame->rip = expect_resume;
			return;
		}

		/*
		 * Resuming where an instruction breakpoint fired means running
		 * into it again, because the exception is reported before the
		 * instruction executes and returning puts it back in front of
		 * the same one.  The resume flag is the architecture's answer:
		 * it suppresses instruction breakpoints for one instruction and
		 * the processor clears it afterwards.
		 *
		 * Set here rather than assumed.  The exception arrives with it
		 * clear on the emulator this is developed on — measured, rflags
		 * 0x2 — and a return that trusted the processor to have set it
		 * walked straight back into the breakpoint and stayed there.
		 * Setting a bit that is already set costs nothing, so this is
		 * right on a machine that sets it too.
		 */
		if (frame->vector == T_DEBUG)
			frame->rflags |= RFLAGS_RF;
		return;
	}

	/*
	 * ── A page fault handed to the machine-independent kernel (#467) ──
	 *
	 * Everything above this line is an arrangement made in advance: a
	 * vector somebody armed, an instruction allowed to fault, a debugger
	 * that owns the machine.  This is the ordinary case, and until now
	 * there was none -- a page that was in a task's map and had never been
	 * faulted in stopped the machine, with a report that described the
	 * fault perfectly and could do nothing about it.
	 *
	 * ⚠️ Which map is asked is decided by the RING first, and by the address
	 * only after it (#807).
	 *
	 * Ring 3 owns the lower half and nothing else, so a fault from ring 3 on
	 * a kernel-half address is the task's own error, and no map is asked
	 * about it: the task gets EXC_BAD_ACCESS with the answer its own map
	 * would give, that the address is not in it.  Asking kernel_map instead
	 * "resolved" such a fault -- kmem_init() reserves the direct map there,
	 * vm_fault() zero-filled a page for it, and pmap_enter() took away the
	 * direct map's leaf there -- 1 GiB, or 2 MiB as direct_map_init() may
	 * choose -- to make room, for an unprivileged load.
	 * i386 asks the thread's map for every fault from user mode
	 * (i386/trap.c, user_trap()), which answers the same for a kernel
	 * address.
	 *
	 * At ring 0 the address decides.  A kernel path reaching a user address
	 * on a task's behalf -- copyin, copyout, the argument block the
	 * bootstrap builds -- faults at ring 0 on an address the task owns, and
	 * asking the kernel map about it would answer no about the wrong space.
	 *
	 * The protection asked for is what was ATTEMPTED, from the error code,
	 * and not what would be convenient: asking for write on a read fault
	 * would quietly make a read-only mapping writable, and asking for less
	 * than was attempted would return success and fault again forever.
	 */
	if (frame->vector == T_PAGE_FAULT) {
		uint64_t	addr = read_cr2();
		thread_t	thread = current_thread();
		vm_map_t	map;
		vm_prot_t	prot;

		fault_addr = addr;
		/*
		 * For whoever asks why the thread stopped (#1198): the register
		 * is this processor's, and holds the next fault's address by the
		 * time anybody can ask.
		 */
		if ((frame->cs & 3) == USER_RPL && thread != THREAD_NULL)
			thread->mact.pcb->fault_addr = addr;
		if (va_is_kernel(addr) && (frame->cs & 3) == USER_RPL) {
			map = VM_MAP_NULL;
			fault_kr = KERN_INVALID_ADDRESS;
		} else if (va_is_kernel(addr))
			map = kernel_map;
		else
			map = (thread != THREAD_NULL) ? thread->map : VM_MAP_NULL;

		prot = (frame->error & PF_WRITE)
		     ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ;
		if (frame->error & PF_INSTRUCTION)
			prot |= VM_PROT_EXECUTE;

		/*
		 * ⚠️ Only when the map is one this fault can be about.  A fault
		 * before there is a thread -- and there are plenty, this kernel
		 * boots a long way before the first one -- has no task to ask,
		 * and inventing kernel_map for it would hand an early boot
		 * failure to a subsystem that is not up.  And a fault from ring
		 * 3 on the kernel half has no map at all, as above: it goes on
		 * to the task with KERN_INVALID_ADDRESS (#807).
		 */
		if (map != VM_MAP_NULL) {
			fault_kr = fault_in(map, addr, prot, frame);
			if (fault_kr == KERN_SUCCESS) {
				/*
				 * #482.  FP_RETURN closes here and not on the
				 * far side of vm_fault(), so it covers the
				 * unwind the fault actually pays: the interrupt
				 * flag going back, the returns, and this test.
				 */
				FP_MARK(FP_RETURN);
				FP_COMMIT(frame);

				/*
				 * 🔴 AND THE ASTs, ON THE WAY BACK TO RING 3
				 * (#603).  This is the one exception the kernel
				 * handles and returns from: every other one goes
				 * to the task through exception(), and comes back
				 * through thread_exception_return, which checks.
				 * This did not -- only the interrupt path called
				 * trap_take_ast() -- so a thread asked to stop
				 * while inside a fault went back to its own code
				 * and ran on to its next system call or tick:
				 * act_test's arm seven, at one processor, touched
				 * up to 225 pages inside thread_suspend().  Ring 3
				 * only: a fault taken at ring 0 goes back to kernel
				 * code, where preempting is the interrupt path's
				 * question, asked with IF known to be on.
				 */
				if ((frame->cs & 3) == USER_RPL)
					thread->user_faults++;	/* #603 */
				if ((frame->cs & 3) == USER_RPL)
					trap_take_ast(frame);
				return;	/* the instruction runs again */
			}
		}
	}

	/*
	 * ── And if it came from ring 3, the task hears about it (#467) ────
	 *
	 * Below this line is the report, which ends in a halt: right for a
	 * fault in the kernel, and wrong for a user program, whose faults are
	 * ordinary and whose task has somewhere to send them.
	 *
	 * ⚠️ After the page-fault attempt above and not before it.  A page a
	 * task owns and has never touched is not an exception at all -- it is
	 * resolved and the instruction runs again -- and raising first would
	 * turn every first touch of every page into a message.
	 */
	if ((frame->cs & 3) == USER_RPL && current_thread() != THREAD_NULL) {
		int	exc, code, subcode;

		if (frame->vector == T_PAGE_FAULT) {
			/*
			 * EXC_BAD_ACCESS, carrying WHY the fault could not be
			 * resolved and the address that could not be reached --
			 * exactly what i386 passes from
			 * user_page_fault_continue().
			 *
			 * ⚠️ The address read on the way in, and not CR2 now:
			 * vm_fault() may have blocked, and the register holds
			 * the last fault this processor took, of anybody.
			 */
			user_frame_is_saved(frame);
			x86_64_exception(EXC_BAD_ACCESS, (int) fault_kr,
					 (int) fault_addr);
			/*NOTREACHED*/
		}

		if (user_fault_exception(frame, &exc, &code, &subcode)) {
			user_frame_is_saved(frame);
			x86_64_exception(exc, code, subcode);
			/*NOTREACHED*/
		}
	}

	/* One report at a time, the others' bytes held out of it (#659). */
	cons_report_begin();
	tputs("\r\nUrMach x86-64: trap ");
	tputs(trap_name(frame->vector));
	tputs(" (vector ");
	tputhex(frame->vector);
	tputs(", error ");
	tputhex(frame->error);
	tputs(")\r\n");

	if (frame->vector == T_PAGE_FAULT)
		report_page_fault(frame->error);

	if (frame->vector == T_DEBUG)
		report_debug_registers();

	if (carries_a_selector(frame->vector))
		report_selector_error(frame->error);

	/*
	 * For a vector with a stack of its own, say so and show it: the frame
	 * sits on the interrupt stack the CPU switched to, while the saved
	 * stack pointer is the one the interrupted code was using.  Two
	 * different values are the switch having happened — and for a double
	 * fault, the reason there is a report at all.
	 */
	if (vector_ist(frame->vector)) {
		tputs("  on interrupt stack ");
		tputhex((uint64_t)(uintptr_t)frame);
		tputs(", interrupted stack was ");
		tputhex(frame->rsp);
		tputs("\r\n");
	}

	report_registers(frame);
	report_instruction(frame->rip);
	report_iret_frame(frame);

	x86_64_backtrace(frame->rbp);

	/*
	 * And, if the debugger was asked for, the questions the report cannot
	 * answer in advance: what is at that address, which function is above
	 * this one, what does the memory the pointer came from look like.
	 *
	 * Only when asked. Without `-r` this is not reached, and an unattended
	 * boot ends in the halt below rather than at a prompt nobody is there
	 * to answer — which is what keeps every automated run terminating.
	 */
	if (ddb_enabled())
		ddb_enter(frame, trap_name(frame->vector));

	/*
	 * Nothing recovers yet: there is no MI exception path to hand this
	 * to, and pretending to resume would turn one diagnosis into an
	 * endless stream of them.  Stopping here leaves the report as the
	 * last thing on the wire, which is what it is for.
	 *
	 * Reached also when the debugger returns: continuing from a fault
	 * nobody has fixed means taking it again, so "continue" ends here too.
	 */
	tputs("UrMach x86-64: no handler — halted\r\n");
	cons_report_end();
	for (;;)
		__asm__ volatile("cli; hlt");
}

/*
 * ── The fault-recovery table (#453) ───────────────────────────────────
 *
 * Filled by EX_TABLE() at each instruction that is allowed to fault, and
 * bracketed by the linker.  See <trap/extable.h> for why this is a table and
 * not the single armed expectation above it.
 */
extern const struct ex_entry	__ex_table_start[], __ex_table_end[];

uint64_t ex_table_lookup(uint64_t rip)
{
	const struct ex_entry	*e;

	for (e = __ex_table_start; e < __ex_table_end; e++)
		if (e->fault_rip == rip)
			return e->resume_rip;

	return 0;
}
