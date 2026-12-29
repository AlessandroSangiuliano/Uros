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
uint64_t	timebase_floor(uint64_t mono);	/* nor below one given out */
/* what the clocks give out: that time, by the floor, and the time of day */
void		timebase_both_ns(uint64_t *mono, uint64_t *real);
void		timebase_start(uint64_t rate);	/* the boot's calibration */
void		timebase_rate(uint64_t rate);	/* the refinement */
void		timebase_withdraw_tsc(void);	/* tsc_agree's or the watchdog's */
void		timebase_withdraw_hpet(void);	/* the watchdog named the HPET */
void		timebase_set_real(uint64_t real_ns);
void		timebase_keep_start(void);	/* the callout queues are up */
const char	*timebase_source_name(void);
uint64_t	timebase_hz(void);		/* the source's counts a second */
unsigned	timebase_width(void);		/* its count's bits, 64 or 32 */
uint64_t	timebase_resolution_ns(void);	/* one count, rounded up */
const char	*timebase_why(void);		/* why the source is that one */
const char	*timebase_asked(void);		/* timebase= not done, or "" */
const char	*timebase_wrong(void);		/* null, or the rule's source */
int		timebase_wrap_in(uint64_t ns);	/* clock_walk: a 32-bit wrap */
uint64_t	timebase_count(void);		/* clock_walk: the count now */
uint64_t	timebase_tsc_hz(void);		/* the TSC against it (#788) */

#endif	/* _X86_64_TIME_TIMEBASE_H_ */
