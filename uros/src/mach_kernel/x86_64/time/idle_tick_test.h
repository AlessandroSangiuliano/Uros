/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * idle_tick_test: what a processor whose tick is stopped still answers for
 * (#1026).  Every development boot, from machine_processors_ready().
 */
#ifndef	_X86_64_TIME_IDLE_TICK_TEST_H_
#define	_X86_64_TIME_IDLE_TICK_TEST_H_

void	idle_tick_test(void);

#endif	/* _X86_64_TIME_IDLE_TICK_TEST_H_ */
