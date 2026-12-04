/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -s: a wake of a waiting processor reaches it before its next tick (#738).
 */

#ifndef _X86_64_CPU_IDLE_WAKE_TEST_H_
#define _X86_64_CPU_IDLE_WAKE_TEST_H_

#include <stdint.h>

void idle_wake_test(void);

/*
 * Called by machine_idle() between its last read and its wait -- by the widen's
 * call site only (ablations/738-widen-window-before-the-wait.patch) -- with
 * interrupts off.  For the processor the test armed it for, it holds the wait
 * back until the test has woken that processor; for any other, it returns.
 */
void idle_wake_window_probe(int cpu);

/*
 * Called by a cross-call's sender once every target has answered and before
 * it empties the call's mask -- by the widen's call site only
 * (ablations/738-widen-retire-late.patch) -- with call_lock held.  For the
 * test's call to the processor it armed it for, it holds the call open until
 * that processor is back in its wait or a count of pauses is up; for any
 * other call, it returns.
 */
void idle_wake_retire_probe(uint64_t mask);

#endif	/* _X86_64_CPU_IDLE_WAKE_TEST_H_ */
