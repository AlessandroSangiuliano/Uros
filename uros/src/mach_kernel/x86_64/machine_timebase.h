/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * <machine_timebase.h> for x86-64 (#318): `time', the kept time of
 * kern/posixtime.c, is set from the timebase (x86_64/time/timebase.c) at every
 * tick instead of advanced by one, so that a tick held back costs it no time
 * (#717); and the time of day set or seeded reaches the timebase.
 */

#ifndef _X86_64_MACHINE_TIMEBASE_H_
#define _X86_64_MACHINE_TIMEBASE_H_

#include <mach/time_value.h>

#define	MACHINE_TIMEBASE	1

/*
 * utime_tick()'s: `*t' from the timebase, adjtime()'s slew carried on the
 * timebase's offset as it was on `time'.  0 before the timebase starts, and
 * utime_tick() advances `time' by the tick as before.
 */
int	machine_timebase_tick(volatile time_value_t *t, integer_t *timedelta,
			      integer_t tickdelta);

/* utime_set()'s and utime_init()'s: the time of day, to the timebase. */
void	machine_timebase_set(time_value_t t);

#endif	/* _X86_64_MACHINE_TIMEBASE_H_ */
