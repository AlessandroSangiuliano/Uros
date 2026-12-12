/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The timebase (#318): time since the start and time of day, in nanoseconds,
 * read from the TSC on any processor.  See timebase.c.
 */

#ifndef _X86_64_TIME_TIMEBASE_H_
#define _X86_64_TIME_TIMEBASE_H_

#include <stdint.h>

int		timebase_ready(void);		/* started, from some source */
int		timebase_on_tsc(void);		/* and the source is the TSC */
uint64_t	timebase_mono_ns(void);		/* since the start; 0 before */
uint64_t	timebase_real_ns(void);		/* the time of day; 0 before */
void		timebase_both_ns(uint64_t *mono, uint64_t *real);
void		timebase_start(uint64_t rate);	/* the boot's calibration */
void		timebase_rate(uint64_t rate);	/* the refinement */
void		timebase_withdraw_tsc(void);	/* the watchdog's verdict */
void		timebase_set_real(uint64_t real_ns);
void		timebase_slew(int64_t delta_ns);
const char	*timebase_source_name(void);

#endif	/* _X86_64_TIME_TIMEBASE_H_ */
