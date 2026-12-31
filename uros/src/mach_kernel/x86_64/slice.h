/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * <machine/slice.h> for x86-64 (#1027): what a thread's slice is timed by
 * (kern/sched.h).
 *
 *	machine_slice_now()		the clock's reading
 *	machine_slice_due()		the one that a tick looks at an end by,
 *					which it takes for come if it is near
 *	machine_slice_counts(us)	that many microseconds of it
 *	machine_slice_set()		processor->slice_end is another one:
 *					the processor's timer is to know
 *
 * The TSC, and the timer armed for it (time/clock_event.c).  Every reading
 * that one slice is told by is of one processor: what is left of a slice goes
 * to another processor as a length, so nothing here asks the TSCs to agree.
 * The rate is the last that the TSC was given, withdrawn or not
 * (time/tsc.h): a slice wants a clock that goes on, and the tick looks at its
 * end too.
 *
 * With no timer to arm for a deadline -- the HPET's broadcast -- a slice ends
 * at the tick that is nearest to its own end.
 */

#ifndef _X86_64_SLICE_H_
#define _X86_64_SLICE_H_

#include <time/tsc.h>

static __inline__ unsigned long
machine_slice_now(void)
{
	return rdtsc();
}

static __inline__ unsigned long
machine_slice_counts(unsigned us)
{
	return us * tsc_per_us;
}

extern unsigned long	machine_slice_due(void);
extern void		machine_slice_set(void);

#endif	/* _X86_64_SLICE_H_ */
