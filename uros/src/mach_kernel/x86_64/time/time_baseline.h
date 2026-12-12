/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The time before the change, the kernel's half (#1024): an idle processor's
 * wakeups by vector, and one arm of the timer.  A development kernel's, every
 * boot; time_idle=N makes the window N seconds.
 */

#ifndef _X86_64_TIME_TIME_BASELINE_H_
#define _X86_64_TIME_TIME_BASELINE_H_

void time_baseline_report(void);

#endif	/* _X86_64_TIME_TIME_BASELINE_H_ */
