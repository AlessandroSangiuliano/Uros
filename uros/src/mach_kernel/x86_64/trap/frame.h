/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Where the fields of a trap frame sit, for code that cannot see the struct
 * (#474).
 *
 * The syscall entry has to WRITE that frame rather than build one by pushing:
 * it arrives with %rsp at the frame's base and fills five words in place.  So
 * it needs the offsets as constants, and a constant in a .S file is the
 * classic second half that nothing compares with the first.
 *
 * ⚠️ Which is why this header holds ONLY numbers.  <trap/trap.h> defines the
 * structure and asserts every one of them against __builtin_offsetof, so the
 * two cannot drift: adding a field to that structure moves the real offsets
 * and the build stops here rather than in a boot.  #448 is the reason the
 * assertion is the point and the numbers are an implementation detail of it.
 *
 * Safe to include from assembly: nothing below is C.
 */

#ifndef _X86_64_TRAP_FRAME_H_
#define _X86_64_TRAP_FRAME_H_

#define	TF_R15		0	/* the six the syscall contract preserves */
#define	TF_R14		8
#define	TF_R13		16
#define	TF_R12		24
#define	TF_RBP		64
#define	TF_RBX		104
#define	TF_RAX		112	/* #1198: a call's number, and then its answer */
#define	TF_VECTOR	120	/* #650: where #DB's stub copies its seven words to */
#define	TF_RIP		136
#define	TF_CS		144
#define	TF_RFLAGS	152
#define	TF_RSP		160
#define	TF_SS		168

/*
 * What the vector's word holds when no trap wrote the frame: numbers that no
 * vector has, there being 256 of them (#1198).  Whoever reads the frame, and
 * the way back to ring 3, know by it what the frame has in it.
 *
 *   TF_CALL	a system call's entry wrote it: rip, rflags, rsp, rax and the
 *		six that the contract preserves are the thread's, and the rest is
 *		left from an earlier trap.  The way back is SYSRET, which takes
 *		from here the first three.
 *   TF_WHOLE	all of it is the thread's, to be loaded: thread_set_state() of a
 *		thread in a call writes this over the other, and the way back is
 *		IRETQ, with every register from here.  A thread that has not run
 *		yet begins with it.
 */
#define	TF_CALL		256
#define	TF_WHOLE	257

/* The instruction a way back to ring 3 ends in, for trap_left_unasked() (#1017). */
#define	BACK_BY_SYSRET	0
#define	BACK_BY_IRETQ	1

#endif	/* _X86_64_TRAP_FRAME_H_ */
