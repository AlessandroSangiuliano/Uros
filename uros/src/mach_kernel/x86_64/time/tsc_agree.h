/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * tsc_agree: whether every processor's counter agrees with the master's
 * (#318); the timebase leaves the TSC where one does not.
 */

#ifndef _X86_64_TIME_TSC_AGREE_H_
#define _X86_64_TIME_TSC_AGREE_H_

void tsc_agree_check(void);

#endif	/* _X86_64_TIME_TSC_AGREE_H_ */
