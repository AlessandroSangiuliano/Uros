/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * A census of every thread, printed once the machine has stopped (#476).
 * See kern/quiet_census.c for why this exists and why gdb cannot do it.
 */

#ifndef _KERN_QUIET_CENSUS_H_
#define _KERN_QUIET_CENSUS_H_

#include <kern/kern_types.h>	/* thread_t */
#include <kern/lock.h>		/* mutex_t, for quiet_census_walk() (#1066) */

/*
 * One pass of an idle processor.  Only the boot processor counts; the work
 * that starts the count again is looked for by it, in its own pass, on every
 * processor -- returns to ring 3 (#599; see quiet_census.c).
 *
 * ⚠️ It takes the processor number, and that is a correction.  The first
 * version counted on the boot processor and let ANY processor reset the
 * count, so with four of them waking on every tick the counter could not
 * accumulate at all -- and the failure was silence, which is what an absence
 * always looks like.
 */
extern void	quiet_census_pass(int mycpu);

/* How long the boot processor is idle, with nothing at work, before it speaks. */
#define	QUIET_CENSUS_SECS	5ULL

/*
 * #805: the thread whose running is work while there is no ring 3 yet, the one
 * that makes the kernel's own checks; THREAD_NULL when it has made them, and
 * then a census that has spoken already is said to have been WRONG.
 */
extern void	quiet_census_startup(thread_t startup);

/*
 * #805: whether the census has spoken, and the idle passes it has counted since
 * boot.  For census_test.
 */
extern int	quiet_census_said(unsigned long *passes);

/*
 * The census's walk, under the processor set's lock, for a caller that may
 * sleep (#657: -c).  *watched: the sleepers on `watch', a mutex the caller
 * holds, that the walk followed into it and found held by the caller (#1066).
 */
extern int	quiet_census_walk(int *had, unsigned int *unreadable,
				  const mutex_t *watch, unsigned int *watched);

/*
 * #1024: a wait the kernel makes on purpose, every processor idle, is not a
 * stopped machine: between hold and release the census adds up no time, and
 * after it begins from zero.  For one wait of more than QUIET_CENSUS_SECS.
 */
extern void	quiet_census_hold(void);
extern void	quiet_census_release(void);

#endif	/* _KERN_QUIET_CENSUS_H_ */
