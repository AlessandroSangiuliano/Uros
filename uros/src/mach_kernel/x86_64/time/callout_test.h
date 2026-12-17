/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * callout_test: a callout on another processor's queue runs there at its
 * deadline, a wait timer's wakeup runs in the clock's interrupt, and where the
 * queues run at the tick no timer is armed for them (#1025).
 * Every development boot, from machine_processors_ready().
 */
#ifndef	_X86_64_TIME_CALLOUT_TEST_H_
#define	_X86_64_TIME_CALLOUT_TEST_H_

void	callout_test(void);

#endif	/* _X86_64_TIME_CALLOUT_TEST_H_ */
