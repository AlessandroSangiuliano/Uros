/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Holding vector state across a switch nobody asked for (#408).
 *
 * ⚠️ HOW THIS DIFFERS FROM fpu_probe() IN context.S, WHICH ALREADY EXISTS.
 * That one builds two contexts by hand and calls context_switch() between
 * them, on the boot processor, before there is a scheduler.  It proves the
 * switch saves and restores the register file WHEN THE THREAD ASKS FOR IT --
 * and that was the only kind of switch this machine had when it was written.
 *
 * Preemption is the other kind, and it is a different claim: the switch
 * arrives at an instruction boundary this code did not choose, from an
 * interrupt, on a processor that may not be the one it started on.  Nothing
 * has ever tested that here, because until #459 gave this target a clock and
 * #461 gave it processors, an involuntary switch could not happen at all.
 *
 * Necessarily assembly.  The kernel is compiled -mgeneral-regs-only so that it
 * never dirties state it is holding for somebody else, so these registers are
 * named nowhere else in the tree.
 *
 *	uint64_t fpu_stress(const uint64_t *image, volatile int *stop,
 *			    int avx);
 *
 * Fills all sixteen vector registers from `image', whole (vector_image.h), then
 * re-reads them until `*stop' is set, and answers with the OR of everything
 * that ever differed.  Zero means the state came back intact from every switch
 * that happened in between; any other value names, bit by bit, what came back
 * wrong.
 *
 * ⚠️ It never reloads.  The registers are written ONCE, before the loop, so
 * every later read is asking the scheduler what it kept -- a reload inside the
 * loop would repair the damage it is trying to measure.
 *
 * ⚠️ And it calls nothing.  A call would put the compiler's code between the
 * write and the read, and although this kernel emits no vector instructions,
 * "although" is the word that makes a test prove something else.
 */

#include <x86_64/thread/vector_image.h>

	.section .text
	.globl	fpu_stress
	.align	16
fpu_stress:
	subq	$32, %rsp		/* where a register is read back */
	VECTOR_IMAGE_LOAD %rdi, %edx

	xorq	%rax, %rax		/* everything that ever differed */

	/*
	 * Sixteen registers compared every turn, and each word OR'ed in
	 * separately.  Folding them together first -- summing, or XOR'ing the
	 * lot into one word -- would let two wrong registers cancel, and would
	 * make a register restored as zero look exactly like one restored
	 * right when the pattern is zero.  The same criterion fpu_probe() uses,
	 * and for the same reason.
	 */
1:
	VECTOR_IMAGE_DIFF %rdi, %edx, 0, %rax, %r8

	cmpl	$0, (%rsi)
	je	1b

	addq	$32, %rsp
	ret
