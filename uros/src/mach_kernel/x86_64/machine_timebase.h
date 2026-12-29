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
 * Whether the timebase keeps the time of day, so that utime_tick() has none of
 * it to do; 0 before it starts, and `time' is the tick's until then.
 */
int	machine_timebase_keeps(void);

/* utime_get()'s: the time of day, as REALTIME_CLOCK gives it.  0 before. */
int	machine_timebase_get(time_value_t *t);

/*
 * host_adjust_time()'s: the time of day is to move by `new_us' microseconds, at
 * `ppm' of them a second; `*old_us' is what was left of the slew before.  0
 * before the timebase starts.
 */
int	machine_timebase_adjust(int64_t new_us, unsigned ppm, int64_t *old_us);

/* utime_set()'s and utime_init()'s: the time of day, to the timebase. */
void	machine_timebase_set(time_value_t t);

#endif	/* _X86_64_MACHINE_TIMEBASE_H_ */
