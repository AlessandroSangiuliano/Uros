/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -s: a thread put on the set's run queue while a processor goes idle is not
 * left there (#1026).
 */

#ifndef _X86_64_CPU_IDLE_QUEUE_TEST_H_
#define _X86_64_CPU_IDLE_QUEUE_TEST_H_

#include <kern/kern_types.h>

void idle_queue_test(void);

/*
 * Called with a thread that is about to go on the set's run queue, or that is
 * off it while its priority changes -- by the widen's call sites only
 * (ablations/1026-widen-thread-off-the-queue.patch), at splsched, with the
 * thread's lock held.  For the thread the test armed it for, it lets processor
 * P go idle and holds the thread back until P waits, or until a count of
 * pauses is up; for any other, it returns.
 */
void idle_queue_probe(thread_t th);

#endif	/* _X86_64_CPU_IDLE_QUEUE_TEST_H_ */
