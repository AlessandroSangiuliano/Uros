/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * <machine_time.h> for x86-64 (#1024): what the machine keeps time by, for
 * host_info(HOST_TIME_INFO).  The TSC's rate the kernel arms its timer by, the
 * tick's rate and the clock event's backend (x86_64/time/clock_event.c).
 */

#ifndef _X86_64_MACHINE_TIME_H_
#define _X86_64_MACHINE_TIME_H_

#include <stdint.h>

#define	MACHINE_TIME_INFO	1

struct machine_time_info {
	uint64_t	tsc_hz;		/* 0 where there is none, or no longer */
	unsigned	hz;		/* ticks per second */
	unsigned	backend;	/* HOST_TIME_BACKEND_* */
};

void	machine_time_info(struct machine_time_info *t);

#endif	/* _X86_64_MACHINE_TIME_H_ */
