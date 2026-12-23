/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * A thread's account of its time in ring 3, stopped on the way into the
 * kernel and started on the way out (#788).  For the assembly entry paths;
 * what an account is, and who else reads it, is <machine/cpu_time.h>'s.
 *
 * `frame' holds the address of the thread's saved user frame, pcb->user, and
 * the account is the word under it.  A context with no pcb behind it -- the
 * boot's syscall probe -- has its frame at the top of its stack and C below
 * it, so there the word is stack that nothing holds at either moment, and
 * nobody reads it.
 *
 * With interrupts off, as they are wherever these are used: between a start
 * and the instruction that goes to ring 3 the account runs with the thread
 * still in the kernel, and a switch there would find it running.
 *
 * %rax and %rdx are destroyed.  RDTSC is not fenced: it may run a few
 * instructions early or late, and what one account gains the other loses.
 */

#ifndef _X86_64_TRAP_USER_TIME_H_
#define _X86_64_TRAP_USER_TIME_H_

#include <trap/frame.h>		/* TF_USER_TIME */

	/* In from ring 3: what was counted, less a reading, and this one. */
	.macro	USER_TIME_STOP frame
	rdtsc
	shlq	$32, %rdx
	orq	%rdx, %rax
	addq	%rax, TF_USER_TIME(\frame)
	.endm

	/* Back to ring 3. */
	.macro	USER_TIME_START frame
	rdtsc
	shlq	$32, %rdx
	orq	%rdx, %rax
	subq	%rax, TF_USER_TIME(\frame)
	.endm

#endif	/* _X86_64_TRAP_USER_TIME_H_ */
