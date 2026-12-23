/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * <machine/cpu_time.h> for x86-64 (#788): the processor time a thread is
 * charged, by the TSC.
 *
 * A thread has two accounts, in counts of the TSC: the time it has had a
 * processor, thread->cpu_time, and the part of it in ring 3, pcb->user_time.
 * What is left is its time in the kernel: its own calls and faults, and the
 * interrupts that came while it ran.
 *
 * ── An account is one word, and its sign says whether it runs ──────────
 *
 * An account is started by taking the TSC from it, and stopped by adding the
 * TSC to it.  Stopped, it holds what was counted, which is not negative.
 * Running, it holds that less the reading it was started at, which is: the
 * TSC counts from the machine's reset, and nothing has run for longer.  So a
 * switch, a way into the kernel and a way out of it are an addition to one
 * word each; there is no stamp and no current timer beside it to keep; and a
 * reader on another processor finds the word before the change or after it,
 * and never half of one.
 *
 * What stops an account was read on the processor that started it, since a
 * thread leaves its processor through a switch and ring 3 through the kernel.
 * So what is charged asks nothing of the other processors' TSCs.  Reading an
 * account that runs on another processor does: it is off by as much as the
 * two TSCs are apart.
 *
 * ── Who starts them and stops them ────────────────────────────────────
 *
 * thread->cpu_time: every switch, the two threads' at one reading, in
 * thread_switch_prepare() (kern/thread_switch.h); and the first thread of a
 * processor, which nobody switches to.
 *
 * pcb->user_time: the entry paths, where %rsp is the thread's frame and the
 * account is the word under it.  Stopped on the two ways in from ring 3,
 * SYSCALL's and a gate's, and started on the three ways back
 * (trap/user_time.h, which syscall/entry.S and trap/entry.S use).  A way that
 * forgot its half would be off by the whole TSC, and a development kernel says
 * so at the thread's next switch: cpu_time_check().
 *
 * The NMI, #DF and #MC are not among those ways: each runs on a stack of its
 * own and goes back to what it interrupted, and its time is that's.  A #DB
 * from ring 3 leaves its own stack at once, and is a gate's way in as any other
 * (#650).
 */

#ifndef _X86_64_CPU_TIME_H_
#define _X86_64_CPU_TIME_H_

#include <stdint.h>

#include <uros_development.h>
#include <kern/thread.h>
#include <time/tsc.h>

/* thread->cpu_usage counts microseconds (thread_info(), kern/thread.c). */
#define	TIMER_RATE	1000000

/* pcb->user_time starts at zero with its pcb (act_machine_create()). */
#define	cpu_time_init(thread)						\
	((void) ((thread)->cpu_time = 0, (thread)->cpu_time_seen = 0,	\
		 (thread)->user_time_told = 0,				\
		 (thread)->system_time_told = 0))

#if	UROS_DEVELOPMENT
extern void	cpu_time_wrong(thread_t old, thread_t fresh, int64_t now)
			__attribute__((__cold__));

/*
 * What each switch finds if every start had its stop.  The thread that leaves
 * is being charged and the one that comes is not; and the one that leaves is
 * in the kernel, so its account of ring 3 is stopped, and it was there no
 * longer than it ran.  A way into the kernel that did not stop that account
 * leaves it running, and a way out that did not start it leaves more in it, at
 * the next way in, than the thread ever ran.
 *
 * The activation is there at a thread's last switch as well: the reaper takes
 * it once thread_dispatch(), after the switch, has cleared TH_RUN.
 */
static __inline__ void
cpu_time_check(thread_t old, thread_t fresh, int64_t now)
{
	int64_t		user = old->top_act->mact.pcb->user_time;

	if (old->cpu_time >= 0 || fresh->cpu_time < 0
	    || user < 0 || user > old->cpu_time + now)
		cpu_time_wrong(old, fresh, now);
}
#else	/* UROS_DEVELOPMENT */
#define	cpu_time_check(old, fresh, now)	((void) 0)
#endif	/* UROS_DEVELOPMENT */

static __inline__ void
cpu_time_start(thread_t thread)
{
	thread->cpu_time -= (int64_t) rdtsc();
}

/* One reading for the two: no time is charged twice, and none is lost. */
static __inline__ void
cpu_time_switch(thread_t old, thread_t fresh)
{
	int64_t		now = (int64_t) rdtsc();

	cpu_time_check(old, fresh, now);
	old->cpu_time += now;
	fresh->cpu_time -= now;
}

#endif	/* _X86_64_CPU_TIME_H_ */
