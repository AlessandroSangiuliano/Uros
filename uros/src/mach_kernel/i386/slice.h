/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * <machine/slice.h> for i386 (#1027): what a thread's slice is timed by
 * (kern/sched.h, and x86_64/slice.h for the names).
 *
 * There is no clock here but the tick, so a slice ends at one, as it did: as
 * many after the last as it has ticks in it.  One that begins between two is
 * shorter by the part that had gone by, and one that begins where another
 * ended, at a tick, has it all.
 */

#ifndef _I386_SLICE_H_
#define _I386_SLICE_H_

#include <kern/time_out.h>		/* timeout_ticks */

extern int	tick;			/* microseconds in one */

#define	machine_slice_now()	((unsigned long) timeout_ticks)
#define	machine_slice_due()	machine_slice_now()
#define	machine_slice_counts(us) \
	((unsigned long) (((us) + tick - 1) / tick))
#define	machine_slice_set()	((void) 0)

#endif	/* _I386_SLICE_H_ */
