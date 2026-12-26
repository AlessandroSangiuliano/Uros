/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * act_test, arm twenty-six (#771): a Mach trap called the way every program
 * calls one, with a pattern of this file's own in each of the six registers
 * the C ABI and <syscall/syscall.h> preserve -- and what each of them holds
 * when the call comes back.
 *
 * In assembly because C cannot say it.  The compiler owns rbx, rbp and
 * r12-r15, and keeps what it put there across a call by whatever means it
 * likes, so a C function cannot promise that a value is IN r14 while the call
 * runs.  Here the six are loaded, the call is made, and the six are read, with
 * nothing of the compiler's in between.
 *
 * The patterns are arm26_patterns[], and the C side compares against those
 * words rather than a second copy of them.
 */

#include <machine/syscall/syscall.h>	/* SYSCALL_MACH_BASE, for arm 67 */

	.section .rodata
	.align	8
	.globl	arm26_patterns
arm26_patterns:
	.quad	0x2601b1b1b1b1b1b1	/* rbx */
	.quad	0x2602b9b9b9b9b9b9	/* rbp */
	.quad	0x2603c3c3c3c3c3c3	/* r12 */
	.quad	0x2604d4d4d4d4d4d4	/* r13 */
	.quad	0x2605e5e5e5e5e5e5	/* r14 */
	.quad	0x2606f6f6f6f6f6f6	/* r15 */

	.text

/*
 * mach_msg_return_t
 * arm26_trap_with_patterns(const unsigned long args[9], unsigned long got[6])
 *
 *   args	mach_msg_overwrite_trap()'s nine arguments, in order
 *   got	rbx, rbp, r12, r13, r14, r15 as the call gave them back
 *
 * Through libmach's stub and not a bare SYSCALL, because the stub is half of
 * what a program gets: it keeps rbx, r12 and r13 itself, around the three
 * arguments it carries in them, and the kernel keeps the other three.
 */
	.globl	arm26_trap_with_patterns
arm26_trap_with_patterns:
	/* Ours to give back to our own caller, whatever the call does. */
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15

	/*
	 * Six pushes on top of the return address leave %rsp eight past a
	 * sixteen-byte boundary.  Five words more put it on one for the call:
	 * arguments seven to nine where the C ABI wants them, a word of
	 * padding, and `got', kept for after the call.
	 */
	subq	$40, %rsp
	movq	%rsi, 32(%rsp)		/* got                      */
	movq	48(%rdi), %rax
	movq	%rax, 0(%rsp)		/* seven: notify            */
	movq	56(%rdi), %rax
	movq	%rax, 8(%rsp)		/* eight: rcv_msg           */
	movq	64(%rdi), %rax
	movq	%rax, 16(%rsp)		/* nine: rcv_limit          */

	movq	8(%rdi), %rsi		/* two: option              */
	movq	16(%rdi), %rdx		/* three: send_size         */
	movq	24(%rdi), %rcx		/* four: rcv_size           */
	movq	32(%rdi), %r8		/* five: rcv_name           */
	movq	40(%rdi), %r9		/* six: timeout             */
	movq	0(%rdi), %rdi		/* one: msg -- last, rdi held the array */

	movq	arm26_patterns+0(%rip), %rbx
	movq	arm26_patterns+8(%rip), %rbp
	movq	arm26_patterns+16(%rip), %r12
	movq	arm26_patterns+24(%rip), %r13
	movq	arm26_patterns+32(%rip), %r14
	movq	arm26_patterns+40(%rip), %r15

	call	mach_msg_overwrite_trap

	movq	32(%rsp), %rcx		/* got: rcx is the call's to destroy */
	movq	%rbx, 0(%rcx)
	movq	%rbp, 8(%rcx)
	movq	%r12, 16(%rcx)
	movq	%r13, 24(%rcx)
	movq	%r14, 32(%rcx)
	movq	%r15, 40(%rcx)

	addq	$40, %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	ret				/* %eax: the call's answer */

/*
 * void
 * a60_fault(vm_offset_t where, unsigned long *rsp)
 *
 * Arm sixty (#892): load from `where', which nobody mapped, with the stack
 * pointer written at `rsp' just before.  A handler shown the thread's state has
 * to find rip at a60_load and rsp at what was written.
 */
	.globl	a60_fault
	.globl	a60_load
a60_fault:
	movq	%rsp, (%rsi)
a60_load:
	movq	(%rdi), %rax
	ret

/*
 * void
 * a67_call(void)
 *
 * Arm sixty-seven (#1198): mach_msg_overwrite_trap() by a bare SYSCALL, and
 * every register as the thread has it when it is back, in the order of struct
 * x86_64_thread_state.  Between the two nothing is touched, and nothing is
 * assumed: whoever gives the thread its registers while it is in the call may
 * give it any, %rsp too, so that ours is kept in memory and not in one of them.
 *
 * Before the call it stores to a67_page, with a pattern in each of the eight
 * registers that a call destroys and its entry does not save.  Where the page
 * has not been touched that is a trap, and leaves the eight in the thread's
 * frame, for a reader that would answer them as the call's.
 */
	.globl	a67_call
	.globl	a67_back
a67_call:
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	movq	%rsp, a67_rsp(%rip)

	movq	a67_page(%rip), %rax
	movabsq	$0x67f0c1c1c1c1c1c1, %rcx
	movabsq	$0x67f0d1d1d1d1d1d1, %rdx
	movabsq	$0x67f0d2d2d2d2d2d2, %rdi
	movabsq	$0x67f0515151515151, %rsi
	movabsq	$0x67f0080808080808, %r8
	movabsq	$0x67f0090909090909, %r9
	movabsq	$0x67f0101010101010, %r10
	movabsq	$0x67f0111111111111, %r11
	movb	$1, (%rax)

	movq	a67_args+0(%rip), %rdi	/* msg       */
	movq	a67_args+8(%rip), %rsi	/* option    */
	movq	a67_args+16(%rip), %rdx	/* send_size */
	movq	a67_args+24(%rip), %r10	/* rcv_size  */
	movq	a67_args+32(%rip), %r8	/* rcv_name  */
	movq	a67_args+40(%rip), %r9	/* timeout   */
	movq	a67_args+48(%rip), %rbx	/* notify    */
	movq	a67_args+56(%rip), %r12	/* rcv_msg   */
	movq	a67_args+64(%rip), %r13	/* rcv_limit */
	movq	arm26_patterns+8(%rip), %rbp
	movq	arm26_patterns+32(%rip), %r14
	movq	arm26_patterns+40(%rip), %r15
	movl	$(SYSCALL_MACH_BASE + 32), %eax	/* -32 in <mach/syscall_sw.h> */
	syscall
a67_back:
	movq	%rax, a67_got+0(%rip)
	movq	%rbx, a67_got+8(%rip)
	movq	%rcx, a67_got+16(%rip)
	movq	%rdx, a67_got+24(%rip)
	movq	%rdi, a67_got+32(%rip)
	movq	%rsi, a67_got+40(%rip)
	movq	%rbp, a67_got+48(%rip)
	movq	%rsp, a67_got+56(%rip)
	movq	%r8, a67_got+64(%rip)
	movq	%r9, a67_got+72(%rip)
	movq	%r10, a67_got+80(%rip)
	movq	%r11, a67_got+88(%rip)
	movq	%r12, a67_got+96(%rip)
	movq	%r13, a67_got+104(%rip)
	movq	%r14, a67_got+112(%rip)
	movq	%r15, a67_got+120(%rip)

	movq	a67_rsp(%rip), %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	ret

	.bss
	.align	8
	.globl	a67_args, a67_got, a67_page, a67_rsp
a67_args:	.skip	72	/* mach_msg_overwrite_trap()'s nine, in order */
a67_got:	.skip	128	/* rax to r15 */
a67_page:	.skip	8
a67_rsp:	.skip	8
