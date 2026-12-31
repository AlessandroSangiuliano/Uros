/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The wait for a thread that a self-test gave to a processor, and the line for
 * one that never ran there (#1122).  bound_thread.h says why it is WRONG.
 */

#include <stdint.h>

#include <kern/lock.h>			/* mutex_pause() */
#include <kern/misc_protos.h>

#include <cpu/bound_thread.h>
#include <cpu/regs.h>
#include <time/tsc.h>

void
bound_thread_never_ran(const char *test, const char *who, int cpu)
{
	if (cpu >= 0)
		printf("%s: WRONG — %s did not run on processor %d in %u s: a "
		       "wakeup was lost, or that processor takes no more work "
		       "(#1122)\n", test, who, cpu, BOUND_THREAD_WAIT_S);
	else
		printf("%s: WRONG — %s did not run in %u s, bound to no "
		       "processor: a wakeup was lost, or none takes more work "
		       "(#1122)\n", test, who, BOUND_THREAD_WAIT_S);
}

boolean_t
bound_thread_ran(const char *test, const char *who, int cpu,
		 volatile int *there)
{
	uint64_t	hz = tsc_hz(), t0 = rdtsc();
	unsigned	pauses;

	/* Each pause is a millisecond at least, where the TSC has no rate. */
	for (pauses = 0; *there == 0; pauses++) {
		if (hz != 0 ? rdtsc() - t0 >= hz * BOUND_THREAD_WAIT_S
			    : pauses >= BOUND_THREAD_WAIT_S * 1000) {
			bound_thread_never_ran(test, who, cpu);
			return FALSE;
		}
		mutex_pause();
	}
	return TRUE;
}
