/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -c: the quiet census walks the threads while other processors end them (#657),
 * and what it takes for a machine that has stopped (#805).
 */

#ifndef _X86_64_CPU_CENSUS_TEST_H_
#define _X86_64_CPU_CENSUS_TEST_H_

void census_test(void);
void census_quiet_test(void);
void census_stop_test(void);

#endif	/* _X86_64_CPU_CENSUS_TEST_H_ */
