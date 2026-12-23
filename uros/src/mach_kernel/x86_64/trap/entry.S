/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * x86-64 trap entry stubs (#409, MD contract 4/6).
 *
 * One stub per architectural vector, all funnelling into a single path that
 * builds the frame trap.h describes and calls C.
 *
 * The stubs exist because of an asymmetry: some exceptions push an error
 * code and the rest do not, so the stack the handler inherits has a
 * different shape depending on which one fired.  Each stub that fires
 * without an error code pushes a zero in its place, after which every
 * vector looks the same from here on and nothing downstream has to
 * remember which is which.
 */

#include <cpu/regs.h>
#include <cpu/percpu.h>	/* #599: PERCPU_USER_RETURNS */
#include <trap/frame.h>	/* #650: TF_VECTOR */
#include <trap/user_time.h>	/* #788: the thread's account of ring 3 */

	.section .text
	.code64

/*
 * Vectors 8, 10-14 and 17 push an error code; 21 does too but belongs to a
 * feature we do not enable.  Everything else does not.
 */
	.macro ISR_NOERR vec
	.align 16
isr_\vec:
	pushq	$0			/* stand in for the missing error */
	pushq	$\vec
	jmp	trap_common
	.endm

	.macro ISR_ERR vec
	.align 16
isr_\vec:
	pushq	$\vec			/* the CPU already pushed the error */
	jmp	trap_common
	.endm

/*
 * And the four that go somewhere else, for a reason that is about %gs and
 * not about error codes (#440).
 *
 * The common path below decides whether to exchange %gs by looking at the
 * ring in the saved code segment.  That is right for every vector whose
 * arrival the kernel controls, and wrong for the ones whose arrival it does
 * not — because there are two instruction boundaries where the processor is
 * already at ring 0 and %gs still belongs to a user program: after SYSCALL
 * and before the entry's own swapgs, and after the exit's swapgs and before
 * SYSRET.  A vector delivered there reads a ring-0 code segment, concludes
 * correctly that it must not swap, and proceeds to run the kernel on a
 * segment base the user chose.
 *
 * Which vectors can be delivered there is not a matter of taste.  Both
 * windows run with interrupts disabled — SYSCALL clears IF through FMASK on
 * the way in, and the way out never sets it — so every maskable interrupt is
 * excluded by the flag.  What is left is exactly what IF does not cover:
 *
 *   #DB   armed by something other than the code it interrupts, so it can
 *         land on any instruction, including these;
 *   NMI   not maskable, which is the whole of its name;
 *   #DF   the fault whose own handler faulted; it arrives when the machine
 *         is already not in a state anyone arranged;
 *   #MC   asynchronous and reported when the hardware says so.
 *
 * So the set is the complement of what the flag protects, and not a list of
 * vectors that seemed dangerous.
 */
	.macro ISR_PARANOID_NOERR vec
	.align 16
isr_\vec:
	pushq	$0
	pushq	$\vec
	jmp	trap_paranoid
	.endm

	.macro ISR_PARANOID_ERR vec
	.align 16
isr_\vec:
	pushq	$\vec
	jmp	trap_paranoid
	.endm

/*
 * #DB keeps its own stack for ring 0, where it can land inside the window
 * above, and leaves it at once when it comes from ring 3 (#650).
 *
 * From ring 3 the trap is the thread's.  It becomes EXC_BREAKPOINT, and
 * exception() blocks while a handler reads and writes the thread's state at
 * pcb->user.  On this processor's interrupt stack the thread would block
 * where the next #DB here starts again, and the state the handler read would
 * be the frame of the thread's previous entry into the kernel -- which is
 * what fault_test's fifth arm saw.  So the seven words the processor and this
 * stub pushed are copied to where a gate without a stack of its own puts
 * them, the thread's frame in its pcb (#770), and the trap goes on as any
 * other from ring 3: SAVE_REGS completes the frame at pcb->user.
 *
 * From ring 3 the saved cs is the truth and %gs is the user's: the window is
 * a ring-0 matter.  An interrupt gate has turned interrupts off, so nothing
 * runs on this stack between the copy and the switch.
 */
	.macro ISR_DEBUG vec
	.align 16
isr_\vec:
	pushq	$0
	pushq	$\vec
	testb	$3, 24(%rsp)		/* the saved cs: from ring 3? */
	jz	trap_paranoid
	swapgs				/* the kernel's block, for the stack */
	pushq	%rax
	pushq	%rcx
	movq	%gs:PERCPU_KERNEL_RSP, %rax	/* this thread's pcb->user */
	addq	$TF_VECTOR, %rax
	movq	16(%rsp), %rcx		/* vector */
	movq	%rcx, 0(%rax)
	movq	24(%rsp), %rcx		/* error */
	movq	%rcx, 8(%rax)
	movq	32(%rsp), %rcx		/* rip */
	movq	%rcx, 16(%rax)
	movq	40(%rsp), %rcx		/* cs */
	movq	%rcx, 24(%rax)
	movq	48(%rsp), %rcx		/* rflags */
	movq	%rcx, 32(%rax)
	movq	56(%rsp), %rcx		/* rsp */
	movq	%rcx, 40(%rax)
	movq	64(%rsp), %rcx		/* ss */
	movq	%rcx, 48(%rax)
	popq	%rcx
	xchgq	%rax, (%rsp)		/* %rax back; its slot holds the new stack */
	movq	(%rsp), %rsp
	swapgs				/* the user's again: trap_common decides */
	jmp	trap_common
	.endm

	ISR_NOERR 0
	ISR_DEBUG 1
	ISR_PARANOID_NOERR 2
	ISR_NOERR 3
	ISR_NOERR 4
	ISR_NOERR 5
	ISR_NOERR 6
	ISR_NOERR 7
	ISR_PARANOID_ERR 8
	ISR_NOERR 9
	ISR_ERR   10
	ISR_ERR   11
	ISR_ERR   12
	ISR_ERR   13
	ISR_ERR   14
	ISR_NOERR 15
	ISR_NOERR 16
	ISR_ERR   17
	ISR_PARANOID_NOERR 18
	ISR_NOERR 19
	ISR_NOERR 20
	ISR_NOERR 21
	ISR_NOERR 22
	ISR_NOERR 23
	ISR_NOERR 24
	ISR_NOERR 25
	ISR_NOERR 26
	ISR_NOERR 27
	ISR_NOERR 28
	ISR_NOERR 29
	ISR_NOERR 30
	ISR_NOERR 31

/*
 * And the two hundred and twenty-four above them, which are ours to assign.
 *
 * None pushes an error code — that is a property of the exceptions, and an
 * external interrupt never has one — so they are all of the first kind, and
 * writing them out by hand would be two hundred and twenty-four chances to
 * type the wrong number in the one field that distinguishes them.
 *
 * .altmacro is what makes `isr_\vec` become `isr_240` rather than the
 * literal text: the % below evaluates the counter instead of passing its
 * name.  Turned off again immediately, because it also changes how strings
 * are quoted for everything that follows.
 */
	.altmacro
	vec = 32
	.rept 224
	ISR_NOERR %vec
	vec = vec + 1
	.endr
	.noaltmacro

/*
 * Registers are pushed in reverse of the order they are declared in struct
 * trap_frame, because a push moves down: whatever goes last ends up at the
 * lowest address, which is the first field.
 *
 * A macro rather than two copies, because there are now two paths that build
 * this frame and a disagreement between them about its shape would not be a
 * build error — it would be a handler reading the wrong registers, correctly,
 * forever.
 *
 * The stack is 16-byte aligned after these by construction: the CPU aligns
 * it before pushing its own five words, the stub adds two, and fifteen more
 * bring the total back to a multiple of sixteen.  So no fixup is needed and
 * none is done, which keeps %rsp pointing at the frame itself.
 */
	.macro SAVE_REGS
	pushq	%rax
	pushq	%rbx
	pushq	%rcx
	pushq	%rdx
	pushq	%rsi
	pushq	%rdi
	pushq	%rbp
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	.endm

	.macro RESTORE_REGS
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rbp
	popq	%rdi
	popq	%rsi
	popq	%rdx
	popq	%rcx
	popq	%rbx
	popq	%rax
	.endm

/* The common path, for the vectors whose saved code segment can be believed. */
trap_common:
	/*
	 * If this came from ring 3, %gs is the user's and has to become the
	 * kernel's before anything reads it.
	 *
	 * The processor does not do this — unlike the stack, which a gate
	 * switches, the segment base is left exactly as the interrupted code
	 * had it.  So a fault from a user program arrives with %gs pointing
	 * wherever that program put it, and any kernel code reading %gs:0
	 * would be following a pointer a user chose.  Nothing in this path
	 * reads it today; the day something does, it must already be right,
	 * because the symptom then is not a crash.
	 *
	 * The saved code segment is the only trustworthy record of where the
	 * trap came from, and its low two bits are the ring.  It sits three
	 * words above the vector this stub pushed.
	 */
	testb	$3, 24(%rsp)
	jz	1f
	swapgs
1:
	/*
	 * 🔴 DF cleared on entry, before any kernel C runs (#792).
	 *
	 * A gate clears TF, VM, RF and NT, and IF for an interrupt gate, and
	 * nothing else (SDM Vol. 3A, 253668-093US, Sec. 7.12.1.3) -- so DF
	 * arrives as the interrupted code set it.  With it set, the kernel's
	 * rep-string copies (memset, memcpy, copyin, copyout) step backward;
	 * the System V ABI has DF clear on entry (psABI 1.0, Sec. 3.2.1), and
	 * the kernel's C is built to that.  The SYSCALL path clears it through
	 * SYSCALL_FMASK (syscall.c); the gates did not.
	 *
	 * AC is the other flag a gate preserves, and it is already handled:
	 * trap_dispatch() clears it when a trap arrives with it set (#468), and
	 * trap_dispatch_paranoid() reaches trap_dispatch() too -- so both gates
	 * are covered there, and clearing it here as well would only blind that
	 * path's count of the windows it closes.  DF has no such handler, so it
	 * is cleared here, the once.
	 */
	cld
	SAVE_REGS

	movq	%rsp, %rdi		/* the frame is the argument */

	/*
	 * And C does not run on it (#770).  From ring 3 the frame is the one
	 * the processor built at the TSS's rsp0 -- the thread's own, which a
	 * reader of its state finds through pcb->user -- and C runs on
	 * kernel_stack, the thread's stack, which is not where the frame is.
	 * From ring 0 the frame is on the stack this was already running on,
	 * and C goes on there.  %rbx carries the frame across the call: the
	 * user's %rbx is saved in it, and C preserves the register, through a
	 * block and a resume on another processor as well.
	 *
	 * And from ring 3 the thread's account of its time there stops (#788),
	 * the word under the frame.
	 */
	movq	%rsp, %rbx
	testb	$3, TF_CS(%rsp)
	jz	3f
	USER_TIME_STOP %rsp
	movq	%gs:PERCPU_KERNEL_STACK, %rsp
3:
	call	trap_dispatch

	/*
	 * 🔴 And to ring 3 only through a frame iretq will take (#780).
	 *
	 * A rip that is not canonical makes the iretq below fault at CPL 0,
	 * with %rsp in the thread's pcb: the fault's frame and the C reporting
	 * it would go over the pcb.  It can be there -- thread_set_state() on
	 * a thread stopped inside a trap writes this frame -- so it is asked
	 * here, in C, on kernel_stack and before the cli, where the thread can
	 * still be given its fault instead.  Read off the frame rather than
	 * remembered from the way in, for the reason the swapgs below gives.
	 */
	testb	$3, TF_CS(%rbx)
	jz	4f
	movq	%rbx, %rdi
	call	trap_user_return_check	/* returns only if iretq will take it */
4:

	/*
	 * Back onto the frame with interrupts off (#770).  From here to the
	 * iretq %rsp may be inside the thread's pcb, and an interrupt taken
	 * there would push its own frame below ours -- into the pcb.  The
	 * vectors that ignore IF run on stacks of their own (IST), and iretq
	 * gives the interrupted code its flags back.
	 *
	 * And with interrupts off the thread's account of its time in ring 3
	 * starts again (#788), if ring 3 is where the frame goes: asked of the
	 * frame, for the reason the swapgs below gives.
	 */
	cli
	movq	%rbx, %rsp
	testb	$3, TF_CS(%rsp)
	jz	5f
	USER_TIME_START %rsp
5:
	RESTORE_REGS

	/*
	 * And back, on the same evidence — read again rather than remembered,
	 * because the handler is entitled to change where this returns to.
	 * The recovery from a fault in ring 3 does exactly that: it rewrites
	 * the frame to resume in the kernel, and a return that swapped on the
	 * strength of how it arrived would hand the kernel the user's %gs.
	 */
	testb	$3, 24(%rsp)
	jz	2f
	incq	%gs:PERCPU_USER_RETURNS	/* #599: work, for the quiet census */
	swapgs
2:
	addq	$16, %rsp		/* drop the vector and error code */
	iretq

/*
 * The path for the four vectors that can arrive inside the window (#440).
 *
 * It asks the machine instead of the frame.  IA32_GS_BASE holds the base
 * that is loaded *right now*, which is the one fact the window cannot
 * misrepresent: the kernel's block is in the upper half of the address space
 * and a user's base is in the lower half, always, because §11.1 gives the
 * two halves to two different owners and nothing may write a base that
 * crosses that line.  So the sign bit of the base is the answer.
 *
 * Bit 63 rather than a comparison against KERNEL_HALF_BASE, and they are the
 * same test: WRMSR refuses a non-canonical base, so every value this can
 * read is canonical, and for a canonical address bit 63 set and "at or above
 * 0xffff800000000000" are the same statement.  One instruction instead of
 * loading a 64-bit immediate and comparing.
 *
 * ⚠️ The test is only as good as that ownership.  Two things could break it,
 * and both are decided rather than assumed: CR4.FSGSBASE is left clear, so
 * ring 3 cannot write its own base at all, and a base arriving from outside
 * through thread state is refused unless it is in the lower half.  If either
 * ever changes, this instruction stops being a proof and the entry has to
 * find the per-CPU block without %gs instead.
 *
 * The cost is an RDMSR on four vectors, three of which mean the machine is
 * in trouble and the fourth of which is a debugger single-stepping.  Nothing
 * is being optimised on any of them.
 */
trap_paranoid:
	cld				/* #792: as trap_common; AC is trap_dispatch's (#468) */
	SAVE_REGS

	/*
	 * The frame's address before anything else goes on the stack — the two
	 * words pushed below sit under it, and the C side is handed the frame,
	 * not the stack pointer.
	 */
	movq	%rsp, %rdi

	movl	$MSR_GS_BASE, %ecx
	rdmsr				/* edx:eax, zero-extended into the 64s */
	shlq	$32, %rdx
	orq	%rdx, %rax
	movq	%rax, %rsi		/* the base the window left in place */

	xorl	%edx, %edx		/* and what this path decided to do */
	testq	%rsi, %rsi
	js	1f			/* upper half: already the kernel's */
	swapgs
	movl	$1, %edx
1:
	/*
	 * Kept, because the way out cannot work them out again.
	 *
	 * The exit has to undo exactly what the entry did, and by then the base
	 * is the kernel's either way — the evidence the entry read is gone.
	 * Nor can the base simply be written back with WRMSR: swapgs moved
	 * *both* halves of the pair, so restoring one of them would leave
	 * IA32_KERNEL_GS_BASE holding the user's base and the next entry
	 * swapping to it.  The inverse of swapgs is swapgs, which means the
	 * only thing that has to survive the call is whether it happened.
	 */
	pushq	%rsi			/* what was found */
	pushq	%rdx			/* whether it was exchanged */

	call	trap_dispatch_paranoid

	popq	%rdx
	popq	%rsi
	testl	%edx, %edx
	jz	2f
	swapgs
2:
	RESTORE_REGS

	addq	$16, %rsp		/* drop the vector and error code */
	iretq

/*
 * trap_probe_write(addr) — store a recognisable pattern at addr and report
 * whether the machine allowed it.  Returns 0 when the store completed and 1
 * when it faulted, the handler having been told to resume at
 * trap_probe_faulted.
 *
 * A pattern rather than a zero, so the caller can check that an allowed
 * store actually landed.  Storing zero would leave a caller unable to tell a
 * store that happened from one that never needed to: most of what it might
 * probe is zero already.
 *
 * In assembly on purpose.  The obvious C version — take the address of a
 * label, arm the handler with it, fault, resume there — is exactly the case
 * the compiler manual warns about: a label whose address escapes into
 * another function is not reachable in the control-flow graph, so the block
 * is optimised away and the address resolves to whatever is nearby.  It did
 * here, landing back in the prologue and looping.
 *
 * Two instructions and a known symbol have no such opinions.  The resume
 * point is in this same frame, which is what makes the return safe: iretq
 * restores the stack pointer too, and nothing here has moved it.
 */
	.globl	trap_probe_write
	.globl	trap_probe_faulted
	.align	16
trap_probe_write:
	movl	$0x5a5a5a5a, (%rdi)
	xorl	%eax, %eax		/* the store was allowed */
	ret
trap_probe_faulted:
	movl	$1, %eax		/* the store was refused */
	ret

/*
 * Probes that raise one particular exception each, so the stubs can be
 * checked against the machine rather than against the manual I read while
 * writing them.  Thirty-two of them were assigned an error-code convention
 * by hand, and until something fires them only two of those assignments have
 * ever been tested.
 *
 * All of them share trap_probe_faulted as their resume point and return the
 * same way as trap_probe_write: 0 if the instruction completed, 1 if the
 * handler had to step over it.  None pushes, so the frame the resume lands
 * in is still the caller's.
 */

/*
 * A segment load through the LDT (#781): %fs is loaded with the selector in
 * %edi and given back its own if the load went through.  Through a null LDTR
 * the load is a general protection fault naming the selector, before any
 * memory is read; the selector and %fs are untouched when it faults.
 */
	.globl	trap_probe_ldt
	.align	16
trap_probe_ldt:
	movw	%fs, %ax		/* what it holds */
	movw	%di, %fs		/* through the LDT */
	movw	%ax, %fs		/* it went through: give it back */
	xorl	%eax, %eax
	ret

/* Invalid opcode: no error code, and the CPU is certain about it. */
	.globl	trap_probe_ud
	.align	16
trap_probe_ud:
	ud2
	xorl	%eax, %eax
	ret

/* Breakpoint: a trap rather than a fault, so the saved rip is the one after. */
	.globl	trap_probe_bp
	.align	16
trap_probe_bp:
	int3
	xorl	%eax, %eax
	ret

/* Divide error: edx:eax over a zero divisor. */
	.globl	trap_probe_de
	.align	16
trap_probe_de:
	xorl	%edx, %edx
	movl	$1, %eax
	xorl	%ecx, %ecx
	divl	%ecx
	xorl	%eax, %eax
	ret

/*
 * General protection: load a selector past the end of the GDT.  The point of
 * this one is the error code — the CPU pushes the offending selector, which
 * is the case the stubs must *not* invent a zero for.
 */
	.globl	trap_probe_gp
	.align	16
trap_probe_gp:
	movw	$0x30, %ax
	movw	%ax, %ds
	xorl	%eax, %eax
	ret

/*
 * The stub addresses, in vector order, so trap_init() can install them
 * without needing two hundred and fifty-six declarations of things that
 * differ only by a number.
 *
 * The first thirty-two are written out because they are the ones worth
 * reading against the error-code table above; the rest are generated the
 * same way they were defined, from the same counter, so the two cannot
 * disagree about how many there are.
 */
	.section .rodata
	.align	8
	.globl	isr_table
isr_table:
	.quad	isr_0,  isr_1,  isr_2,  isr_3,  isr_4,  isr_5,  isr_6,  isr_7
	.quad	isr_8,  isr_9,  isr_10, isr_11, isr_12, isr_13, isr_14, isr_15
	.quad	isr_16, isr_17, isr_18, isr_19, isr_20, isr_21, isr_22, isr_23
	.quad	isr_24, isr_25, isr_26, isr_27, isr_28, isr_29, isr_30, isr_31

	.altmacro
	.macro ISR_ENTRY vec
	.quad	isr_\vec
	.endm

	vec = 32
	.rept 224
	ISR_ENTRY %vec
	vec = vec + 1
	.endr
	.noaltmacro

/*
 * ⚠️ Back to .text, and this line is not decoration.
 *
 * The file switched to .rodata further up for the vector table, and an
 * assembler stays where it was put: code appended after that lands in a
 * section the kernel maps read-only and NO-EXECUTE.  It assembles, it links,
 * and `nm' reports the symbols with a lower-case `r' -- and the first jump
 * to one of them faults.  Caught here by reading nm's type letter, which is
 * the only place it showed (#453).
 */
	.section .text

/*
 * ── Returning to a thread rather than from a trap (#453) ──────────────
 *
 * The machine-independent kernel has four ways of leaving the kernel that
 * are not "return from the trap that got us here", and all four end in the
 * same place: restore the thread's saved user frame and iretq -- or SYSRET,
 * when the frame shows it would do the same (#771).
 *
 * The difference from trap_common's tail above is where the frame comes
 * from.  There, it is on the stack because the processor and SAVE_REGS put
 * it there.  Here, the thread is being resumed from somewhere else entirely
 * -- an exception was handled, a new thread is starting, a system call is
 * being re-run -- and the frame to restore is the one in the thread's pcb.
 *
 * ⚠️ These do not return.  Each switches to its thread's frame and leaves
 * ring 0; there is no caller left to come back to, which is why they are
 * written here rather than as C functions with a tail call the compiler
 * would be entitled to turn into something else.
 *
 * ⚠️ And each takes pending ASTs FIRST, which they did not (#422).  i386 gets
 * this for nothing -- its thread_bootstrap_return is a label on
 * return_from_trap, whose first act is the AST check -- and here the three
 * went straight to act_user_frame.  A thread created by thread_create() has
 * AST_APC pending and suspends itself when it takes it; without the check it
 * never took it, and reached act_user_frame with no frame to return to.  See
 * thread_return_ast() in trap/trap.c.
 */

	.globl	thread_exception_return
	.globl	thread_bootstrap_return
	.globl	restart_mach_syscall

/*
 * 🔴 The three ways a thread goes back to ring 3 from C, and each starts by
 * putting %rsp back at the top of its kernel stack (#780).
 *
 * They are called, and never return, so every frame below their caller is
 * dead -- and since #770 the thread's user state is in its pcb, not on this
 * stack, so nothing on it is needed to get back to ring 3.  Starting again at
 * kernel_stack is what Mach i386 does in thread_exception_return, and it is
 * not tidiness:
 *
 *   - the way back can turn into an exception and come here again: a frame
 *     whose rip iretq would refuse is given its #GP (trap_user_return_check()),
 *     and a handler that answers "resume" without moving rip sends the thread
 *     through here once more.  Without the reset each round would sit below
 *     the last until the stack ran out;
 *   - the calls below run on the ABI's alignment.  Entered by a call, %rsp
 *     was eight off sixteen, and the callq's took it to their callees
 *     sixteen-aligned -- the opposite of what a C function is compiled for.
 *     kernel_stack is the stack's top, aligned.
 *
 * %rbp is cleared with it, as i386's call_continuation clears %ebp: it still
 * named a frame in the region just discarded, and a backtrace taken below
 * here would have walked into it.
 *
 * An exception has been handled and the thread should carry on where it was.
 *
 * The frame in the pcb is what trap entry saved on the way in, possibly
 * rewritten by thread_set_state() while the thread was stopped -- which is
 * the whole point: a debugger that moved the instruction pointer expects the
 * thread to resume there.
 */
thread_exception_return:
	movq	%gs:PERCPU_KERNEL_STACK, %rsp	/* nothing below is live (#780) */
	xorl	%ebp, %ebp			/* and no frame above it */
	callq	thread_return_ast	/* AST_APC first: see trap.c */
	jmp	thread_user_frame_return

/*
 * A thread that has never run, starting for the first time.
 *
 * Identical to the above, and separate because the machine-independent side
 * calls them from different places and a machine may want to distinguish
 * them.  This one does not -- a thread that has never run has a frame
 * prepared by thread_set_state(), and resuming it is resuming it.
 */
thread_bootstrap_return:
	movq	%gs:PERCPU_KERNEL_STACK, %rsp	/* nothing below is live (#780) */
	xorl	%ebp, %ebp			/* and no frame above it */
	callq	thread_return_ast	/* AST_APC first: see trap.c */
	jmp	thread_user_frame_return

/*
 * Run the system call again -- which on this port nothing asks for.
 *
 * exception() calls this only for EXC_MACH_SYSCALL with the host as the
 * handler, and only i386 raises that exception (its locore); here a Mach call
 * the table does not have is answered ENOSYS (syscall/entry.S).
 *
 * ⚠️ And a return from here would NOT run it again.  This said the frame's
 * rip still points AT the syscall instruction; it points past it: SYSCALL
 * loads rcx with the address of the next instruction, and that is what the
 * entry saves as the frame's rip.  A port that raised EXC_MACH_SYSCALL would
 * have to rewind rip by the instruction's two bytes first (#780).
 */
restart_mach_syscall:
	movq	%gs:PERCPU_KERNEL_STACK, %rsp	/* nothing below is live (#780) */
	xorl	%ebp, %ebp			/* and no frame above it */
	callq	thread_return_ast	/* AST_APC first: see trap.c */
	jmp	thread_user_frame_return

/*
 * The tail all three share: this thread's frame, and ring 3.
 *
 * ⚠️ Interrupts off BEFORE %rsp goes to the frame (#770), for trap_common's
 * reason: the frame is in the thread's pcb, and an interrupt taken with %rsp
 * there would push its frame into the pcb.  One copy of that, here, rather
 * than one in each of the three.  And the frame is asked first whether iretq
 * will take it (act_user_return_frame(), #780), on kernel_stack and with
 * interrupts as they were: a fault iretq raises lands in the pcb, and IF
 * does not stop it.
 *
 * swapgs unconditionally, because every one of these is a return TO USER --
 * unlike trap_common's tail, which has to test, because a trap may have come
 * from either ring.
 *
 * And it is entered at the top of the kernel stack, where each of the three
 * puts %rsp: anything else is a tail that kept the stack it was called on,
 * said here the first time (tail_off_its_stack) rather than once the stack
 * has grown into memory nothing guards (#780).
 */
/*
 * 🔴 THE WAY OUT OF A CALL THAT SLEPT, TIMED AS THE OTHER WAY OUT IS (#777).
 *
 * syscall/entry.S times its SYSRET tail from just after thread_return_ast()
 * to just before the registers are cleared, into the processor's block, and
 * the profile prints that as the trap's return.  Since #771 a receive that
 * blocked leaves through here instead, and nothing timed it: on omen's metal
 * the return counted 16 of every 32 traps, the ones that did not block, and
 * "31 against 31" said nothing about the path #771 had changed.
 *
 * So the same span here, into a sum and count of its own: from this tail's
 * top -- one jmp after thread_return_ast() in each of the three callers -- to
 * the RESTORE_REGS of either way, for the frames thread_set_syscall_return()
 * marked as calls that slept.  Both ends are taken with interrupts off, as
 * thread_return_ast() leaves them (trap.c), and act_user_return_frame() in
 * between does not block: it returns, or gives the thread a #GP and never
 * comes back here, leaving a mark nobody reads.
 *
 * ⚠️ Not the same instructions at either end: past both timers this way
 * loads fifteen registers where the SYSRET one clears six, and counts two
 * more things.  A few cycles, outside both, and swapgs and sysretq or iretq
 * outside both as well.
 */
	.macro	FRAME_RETURN_MARK
#if	SYSCALL_PROFILE
	lfence
	rdtsc
	shlq	$32, %rdx
	orq	%rdx, %rax
	movq	%rax, %gs:PERCPU_FRAME_RET_MARK
#endif
	.endm

	/* %rsp at the frame; %rax and %rdx free: RESTORE_REGS is next. */
	.macro	FRAME_RETURN_TIMED
#if	SYSCALL_PROFILE
	cmpq	$TF_VECTOR_SLEPT, TF_VECTOR(%rsp)
	jne	1f
	lfence
	rdtsc
	shlq	$32, %rdx
	orq	%rdx, %rax
	subq	%gs:PERCPU_FRAME_RET_MARK, %rax
	addq	%rax, %gs:PERCPU_FRAME_RET_CYC
	incq	%gs:PERCPU_FRAME_RET_CNT
1:
#endif
	.endm

thread_user_frame_return:
	FRAME_RETURN_MARK			/* #777: the way out began */
	cmpq	%gs:PERCPU_KERNEL_STACK, %rsp	/* where each tail puts it (#780) */
	jne	tail_off_its_stack
	callq	act_user_return_frame	/* %rax = the frame, iretq-able (#780) */
	cli
	movq	%rax, %rsp
	USER_TIME_START %rsp		/* ring 3 again, by either way (#788) */

	/*
	 * 🔥 BY SYSRET WHEN IT WOULD LEAVE RING 3 EXACTLY AS IRETQ WOULD (#771).
	 *
	 * Since #771 this is how every system call that slept leaves -- a
	 * receive that blocked resumes in its continuation and ends here, not
	 * in syscall/entry.S's SYSRET -- and iretq is the slow way to ring 3.
	 * SYSRET loads cs and ss from STAR, rip from rcx and rflags from r11,
	 * less RF.  So it returns through this frame as iretq would when:
	 *
	 *   - cs and ss are the two STAR names: act_user_frame() has panicked
	 *     on any others, and cpu/desc.c asserts they are SYSRET's pair;
	 *   - rcx and r11 already hold rip and rflags, as the syscall entry
	 *     leaves them: SYSRET would otherwise overwrite two registers the
	 *     frame says something else about;
	 *   - neither RF nor TF is set: SYSRET drops the one and takes the
	 *     single-step trap on the other one instruction early;
	 *   - rip is canonical, asked again HERE, with interrupts off: on Intel
	 *     a SYSRET to a non-canonical rip faults in ring 0 on the user's
	 *     stack (CVE-2012-0217), so the check that makes it safe is the
	 *     one next to it, not act_user_return_frame()'s a call earlier --
	 *     which runs with interrupts off as well, as thread_return_ast()
	 *     leaves them (trap.c), and is simply not the instruction that
	 *     would fault.
	 *
	 * Anything else is an iretq, as before.  The registers are read here
	 * for the decision only: RESTORE_REGS loads all fifteen either way.
	 *
	 * Measured on omen under KVM, release kernels, median of fifteen boots
	 * each: a null RPC to a receiver that had blocked took 1.863 us with
	 * every such return an iretq and 1.700 with this; 1.669 before #771,
	 * when it went back through SYSRET at the end of the C chain.  The
	 * census says which way they went (quiet_frame_returns_so_far()).
	 */
	movq	TF_RIP(%rsp), %rdx
	cmpq	TF_RCX(%rsp), %rdx
	jne	.Lframe_iretq
	movq	%rdx, %rcx
	shlq	$16, %rcx
	sarq	$16, %rcx
	cmpq	%rdx, %rcx
	jne	.Lframe_iretq
	movq	TF_RFLAGS(%rsp), %rdx
	cmpq	TF_R11(%rsp), %rdx
	jne	.Lframe_iretq
	testl	$TF_RFLAGS_IRETQ_ONLY, %edx
	jnz	.Lframe_iretq
	FRAME_RETURN_TIMED			/* #777 */
	RESTORE_REGS
	/*
	 * #771: a system call that slept, by the mark thread_set_syscall_return()
	 * left in the vector slot -- where RESTORE_REGS leaves %rsp -- counted
	 * here with the way it left, so that no census can hold one count and
	 * not the other; and taken off, so that the next return through this
	 * frame is counted for what it is.
	 */
	cmpq	$TF_VECTOR_SLEPT, (%rsp)
	jne	.Lframe_sysret_counted
	movq	$0, (%rsp)
	incq	%gs:PERCPU_FRAME_SYSCALLS
.Lframe_sysret_counted:
	movq	(TF_RSP - TF_VECTOR)(%rsp), %rsp	/* the thread's own stack */
	incq	%gs:PERCPU_USER_RETURNS	/* #599: work, for the quiet census */
	incq	%gs:PERCPU_FRAME_SYSRETS	/* and which way, for the same */
	swapgs
	sysretq

.Lframe_iretq:
	FRAME_RETURN_TIMED			/* #777 */
	RESTORE_REGS
	cmpq	$TF_VECTOR_SLEPT, (%rsp)	/* #771: as on the SYSRET way */
	jne	.Lframe_iretq_counted
	movq	$0, (%rsp)
	incq	%gs:PERCPU_FRAME_SYSCALLS
.Lframe_iretq_counted:
	incq	%gs:PERCPU_USER_RETURNS	/* #599: work, for the quiet census */
	incq	%gs:PERCPU_FRAME_IRETQS	/* #771: and which way */
	swapgs
	addq	$16, %rsp		/* drop the vector and error code */
	iretq

/*
 * A tail came into the shared one off the top of its kernel stack.  Under the
 * stack it kept, the overflow it would grow into faulted on victus and, on
 * OMEGA under KVM, said nothing at all: so it is said here (#780).
 */
tail_off_its_stack:
	movq	%gs:PERCPU_KERNEL_STACK, %rdi
	movq	%rsp, %rsi
	andq	$-16, %rsp
	callq	trap_tail_off_its_stack	/* panics */
