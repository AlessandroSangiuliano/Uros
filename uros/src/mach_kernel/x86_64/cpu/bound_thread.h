/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The verdict on a thread that a self-test gave to a processor and that never
 * ran there (#1122).
 *
 * It is WRONG, said after the line that the test begins with, and one line says
 * it for all of them.  Eleven tests said NOT ASKED, as their own question had
 * not been asked, and most of them before that line, so that a boot which
 * stopped in the wait had no test left open; five said WRONG.  The processor is
 * one that the scheduler has, and a thread bound to it has to run there: where
 * it does not a wakeup was lost, or that processor takes no more work, and no
 * other line of the boot need say so.  A host that does not run its guest for a
 * while is no excuse: the longest that one of ours has taken is 1.9 s, and this
 * waits ten.
 *
 * bound_thread_ran()		waits for *there, which the thread sets once it
 *				runs where it was bound; FALSE, and the line,
 *				where it does not in BOUND_THREAD_WAIT_S.
 * bound_thread_never_ran()	the line alone, for a test with a wait of its
 *				own.
 * bound_thread_done()		waits for *done, which the thread sets at its
 *				end, for as long as *at moves, the round that it
 *				is at; FALSE where it stays at one of them for
 *				CPU_SPIN_BUDGET pauses.
 *
 * `cpu' is -1 for a thread that any processor could have run.
 */

#ifndef _X86_64_CPU_BOUND_THREAD_H_
#define _X86_64_CPU_BOUND_THREAD_H_

#include <mach/boolean.h>

#define	BOUND_THREAD_WAIT_S	10

boolean_t	bound_thread_ran(const char *test, const char *who, int cpu,
				 volatile int *there);
void		bound_thread_never_ran(const char *test, const char *who,
				       int cpu);
boolean_t	bound_thread_done(volatile int *done,
				  volatile unsigned int *at);

#endif	/* _X86_64_CPU_BOUND_THREAD_H_ */
