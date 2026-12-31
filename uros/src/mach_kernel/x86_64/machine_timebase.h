/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * <machine_timebase.h> for x86-64 (#318): the time of day that
 * kern/posixtime.c gives out is the timebase's (x86_64/time/timebase.c), read
 * when it is asked for, and what sets it or slews it goes there.  A tick held
 * back costs it no time (#717), and neither does one that an idle processor
 * did not have (#1026).
 */

#ifndef _X86_64_MACHINE_TIMEBASE_H_
#define _X86_64_MACHINE_TIMEBASE_H_

#include <stdint.h>
#include <mach/time_value.h>

#define	MACHINE_TIMEBASE	1

/*
 * utime_get()'s: the time of day, as REALTIME_CLOCK gives it.  0 before the
 * timebase starts.
 */
int	machine_timebase_get(time_value_t *t);

/* kern/time_out.h's timeout_ticks (#1026): the ticks since the start. */
natural_t	machine_timeout_ticks(void);

/*
 * host_adjust_time()'s: the time of day is to move by `us' microseconds, at
 * `ppm' of them a second.  Answers what was left of the slew before.
 */
int64_t	machine_timebase_adjust(int64_t us, unsigned ppm);

/* utime_set()'s and utime_init()'s: the time of day, to the timebase. */
void	machine_timebase_set(time_value_t t);

#endif	/* _X86_64_MACHINE_TIMEBASE_H_ */
