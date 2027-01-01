/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The sixteen vector registers, whole: loaded from an image, and compared with
 * it (#1122).
 *
 * fpu_probe() and fpu_stress() wrote one number in the low half of each XMM
 * register, and read that half back.  A switch that lost the other half passed
 * both, and one that lost the upper half of the YMM registers did: XSAVE keeps
 * those apart from the rest, as a state component of their own with a bit of
 * its own in the mask that is asked for (SDM Vol. 1, 253665-093US, §13.5.3).
 *
 * An image has four words for each register, in the registers' order, and the
 * registers take all four with AVX and two without.  No two words of it are
 * alike, so that a register that comes back in another's place shows, and none
 * is like a word of another pattern's.
 */

#ifndef _X86_64_THREAD_VECTOR_IMAGE_H_
#define _X86_64_THREAD_VECTOR_IMAGE_H_

#define	VECTOR_IMAGE_WORDS	(16 * 4)

#ifdef	__ASSEMBLER__

/* \avx is a 32-bit register, not zero where the kernel carries AVX state. */
	.macro	VECTOR_IMAGE_LOAD image, avx
	testl	\avx, \avx
	jz	.Lvector_load_xmm\@
	.irp	n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
	vmovdqu	(32 * \n)(\image), %ymm\n
	.endr
	jmp	.Lvector_loaded\@
.Lvector_load_xmm\@:
	.irp	n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
	movdqu	(32 * \n)(\image), %xmm\n
	.endr
.Lvector_loaded\@:
	.endm

/*
 * Every word compared, and each difference put in \acc by itself: folded
 * together first, two wrong ones could cancel.  \slot is where thirty-two free
 * bytes of the stack begin, from %rsp.
 */
	.macro	VECTOR_IMAGE_DIFF image, avx, slot, acc, tmp
	testl	\avx, \avx
	jz	.Lvector_diff_xmm\@
	.irp	n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
	vmovdqu	%ymm\n, \slot(%rsp)
	.irp	w, 0, 8, 16, 24
	movq	(\slot + \w)(%rsp), \tmp
	xorq	(32 * \n + \w)(\image), \tmp
	orq	\tmp, \acc
	.endr
	.endr
	jmp	.Lvector_compared\@
.Lvector_diff_xmm\@:
	.irp	n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
	movdqu	%xmm\n, \slot(%rsp)
	.irp	w, 0, 8
	movq	(\slot + \w)(%rsp), \tmp
	xorq	(32 * \n + \w)(\image), \tmp
	orq	\tmp, \acc
	.endr
	.endr
.Lvector_compared\@:
	.endm

#else	/* __ASSEMBLER__ */

#include <stdint.h>

/* The pattern, with the word's number laid over each of its bytes. */
static inline void
vector_image_fill(uint64_t image[VECTOR_IMAGE_WORDS], uint64_t pattern)
{
	for (unsigned i = 0; i < VECTOR_IMAGE_WORDS; i++)
		image[i] = pattern ^ i * 0x0101010101010101ULL;
}

#endif	/* __ASSEMBLER__ */

#endif	/* _X86_64_THREAD_VECTOR_IMAGE_H_ */
