/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The processor time a thread is charged, as the machine-independent kernel
 * asks for it (#788).
 *
 * A machine counts it by its own clock, at every switch, and says how in
 * <machine/cpu_time.h>: STAT_TIME 0, x86-64, where the tick is asked only which
 * half of it was in user mode.  Or the tick samples the whole, 10 ms to whoever
 * runs when it comes: STAT_TIME 1, i386 (kern/timer.h, kern/mach_clock.c).
 *
 *	cpu_time_init(thread)		a thread made, and not run yet
 *	cpu_time_start(thread)		the first one a processor runs
 *	cpu_time_switch(old, fresh)	every switch, at splsched: answers with
 *					machine_slice_now()'s reading (#1027)
 *	cpu_time_sample(thread, usermode)
 *					every tick, of the thread it found
 *	thread_read_times()		what it was charged, user and system
 *	cpu_time_delta(thread)		what it was charged since this was
 *					last asked, in microseconds: the usage
 *					timesharing decays (kern/sched.h)
 *
 * The last two with the thread locked, at splsched; the thread may be
 * running, on any processor.
 *
 * And the time of a processor, by what it did with it, CPU_STATE_* (#1026):
 *
 *	cpu_load_sample(cpu, state)
 *					every tick, on that processor
 *	cpu_load_read(cpu, ticks)	since it started, in ticks
 */

#ifndef	_KERN_CPU_TIME_H_
#define	_KERN_CPU_TIME_H_

#include <stat_time.h>
#include <mach/machine.h>		/* CPU_STATE_MAX */
#include <mach/time_value.h>
#include <kern/kern_types.h>

extern void	thread_read_times(
			thread_t	thread,
			time_value_t	*user_time_p,
			time_value_t	*system_time_p);

extern unsigned	cpu_time_delta(
			thread_t	thread);

extern void	cpu_load_read(
			int		cpu,
			natural_t	ticks[CPU_STATE_MAX]);

#if	STAT_TIME
#include <kern/timer.h>
#else	/* STAT_TIME */
#include <machine/cpu_time.h>
#endif	/* STAT_TIME */

#endif	/* _KERN_CPU_TIME_H_ */
