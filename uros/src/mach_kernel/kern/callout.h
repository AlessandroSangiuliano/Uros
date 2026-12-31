/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1990, 1993
 *	The Regents of the University of California.  All rights reserved.
 * (c) UNIX System Laboratories, Inc.
 * All or some portions of this file are derived from material licensed
 * to the University of California by American Telephone and Telegraph
 * Co. or Unix System Laboratories, Inc. and are reproduced herein with
 * the permission of UNIX System Laboratories, Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
/*
 * Ported to UrMach from FreeBSD's sys/sys/callout.h and sys/sys/_callout.h
 * at main c4f92e9f77ef (#1025).  The changes Copyright (c) 2026 Alessandro
 * Sangiuliano (Slex) <alex22_7@hotmail.com>, under the terms above.
 *
 * A callout is a function to run at a deadline: a time in nanoseconds since
 * boot, on the clock the machine keeps (<machine_timebase.h>), and a
 * precision, how far past the deadline it may run so that near callouts share
 * one interrupt.  It never runs before its deadline, and it runs before its
 * deadline and its precision unless its processor is held.
 *
 * What changed from FreeBSD, and why:
 *
 *   - The time is nanoseconds in a uint64_t, the timebase's (#318), where
 *     FreeBSD's is a 32.32 sbintime_t.  UINT64_MAX is never.
 *   - A callout has no lock for the queue to take before its function
 *     (FreeBSD's c_lock, callout_init_mtx() and its kin): nothing here asks
 *     for one yet, and #479, which brings FreeBSD's network stack, adds it if
 *     the stack does (#1025, decided 12/12).
 *   - The lists are Mach's queues, not <sys/queue.h>.
 *   - No callout_reset() in ticks: a caller says a time, from now or absolute.
 */

#ifndef	_KERN_CALLOUT_H_
#define	_KERN_CALLOUT_H_

#include <stdint.h>
#include <kern/queue.h>

typedef void callout_func_t(void *);

struct callout {
	queue_chain_t	c_links;	/* first: in a bucket or the expire queue */
	uint64_t	c_time;		/* the deadline, ns since boot */
	uint64_t	c_precision;	/* how far past it the function may run */
	void		*c_arg;		/* function argument */
	callout_func_t	*c_func;	/* function to call */
	short		c_flags;	/* the caller's state: CALLOUT_ACTIVE */
	short		c_iflags;	/* the queue's state, under its lock */
	volatile int	c_cpu;		/* the processor whose queue it is on */
};

/* c_flags: the caller's, read and cleared under the caller's own lock. */
#define	CALLOUT_ACTIVE		0x0002	/* set by a reset, cleared by a stop */

/* c_iflags: the queue's, under the lock of the queue the callout is on. */
#define	CALLOUT_PENDING		0x0004	/* waiting for its deadline */
#define	CALLOUT_DFRMIGRATION	0x0040	/* to move when its run is over */
#define	CALLOUT_PROCESSED	0x0080	/* on the expire queue, not the wheel */
#define	CALLOUT_DIRECT		0x0100	/* runs in the clock's interrupt */

/* callout_reset_on()'s flags. */
#define	C_DIRECT_EXEC		0x0001	/* run it in the clock's interrupt */
#define	C_PRELBITS		7
#define	C_PRELRANGE		((1 << C_PRELBITS) - 1)
#define	C_PREL(x)		(((x) + 1) << 1)	/* precision: 2^-x of it */
#define	C_PRELGET(x)		(int)((((x) >> 1) & C_PRELRANGE) - 1)
#define	C_ABSOLUTE		0x0200	/* `when' is a deadline, not from now */

/*
 * The precision of a wait that says none, as a power of two of its length:
 * a sixteenth, FreeBSD's tc_precexp at its default 5% (#1025, decided 12/12)
 * -- and 10 ms at most, the tick that used to run it by then (#1026).
 */
#define	CALLOUT_PRECEXP		4
#define	CALLOUT_PRECMAX		10000000ULL

/* _callout_stop_safe()'s flags. */
#define	CS_DRAIN		0x0001	/* wait for a run in progress to end */

#define	callout_active(c)	((c)->c_flags & CALLOUT_ACTIVE)
#define	callout_deactivate(c)	((c)->c_flags &= ~CALLOUT_ACTIVE)
#define	callout_pending(c)	((c)->c_iflags & CALLOUT_PENDING)

/* Before a callout is first reset: on no queue, the boot processor's. */
void	callout_init(struct callout *c);

/*
 * Run `fn(arg)' at `when', on `cpu''s queue (-1: the one it was last on),
 * within `precision' past it, or a larger one the flags ask for.  `when' is
 * from now unless C_ABSOLUTE: then it is the deadline.  A callout already
 * pending is moved.  Answers 1 if it was pending, 0 if not.
 */
int	callout_reset_on(struct callout *c, uint64_t when, uint64_t precision,
			 callout_func_t *fn, void *arg, int cpu, int flags);
#define	callout_reset(c, when, prec, fn, arg, flags)			\
	callout_reset_on((c), (when), (prec), (fn), (arg), -1, (flags))

/*
 * Stop it: 1 if it was pending and now is not, 0 if it is running and could
 * not be stopped, -1 if it was neither.  With CS_DRAIN, a run in progress is
 * waited for, so the caller may block: then the function is not running when
 * this returns, nor going to.
 */
int	_callout_stop_safe(struct callout *c, int flags);
#define	callout_stop(c)		_callout_stop_safe((c), 0)
#define	callout_drain(c)	_callout_stop_safe((c), CS_DRAIN)

/*
 * Whether its function is running now, in a clock's interrupt or a softclock
 * thread.  Not FreeBSD's: for a check that what a drain promised holds.
 */
int	callout_running(struct callout *c);

/*
 * Whether `c' is the callout this processor's clock interrupt is running now,
 * as one that may run there (C_DIRECT_EXEC): what a callout's function asks to
 * know it was not handed to a softclock thread (#1025).  Not FreeBSD's.
 */
int	callout_running_direct(struct callout *c);

/* The deadline and the precision callout_reset_on() would take. */
void	callout_when(uint64_t when, uint64_t precision, int flags,
		     uint64_t *when_res, uint64_t *prec_res);

/*
 * The clock's interrupt on this processor, at `now': the callouts due run,
 * or go to the processor's softclock thread, and the next event is given to
 * machine_callout_new().  Answers how many were due.
 */
int	callout_process(uint64_t now);

/*
 * #1026: the machine's clock is to be told this processor's next event exactly,
 * the whole queue looked at, by machine_callout_new() called from inside:
 * before the processor, with nothing to run, sleeps with no tick.
 */
void	callout_next_event(void);

/* #1026: whether nothing waits on `cpu''s queue. */
boolean_t	callout_queue_empty(int cpu);

/*
 * The clock the queues run by.  A machine that keeps a timebase
 * (<machine_timebase.h>'s MACHINE_TIMEBASE) gives them, and runs
 * callout_process() from its own clock's interrupt; on any other, they are
 * kern/mach_clock.c's, from the master processor's ticks, and every
 * processor's tick runs its queue from hertz_tick() (#1025, decided 12/12).
 *
 *   machine_callout_now()         the time, ns since boot
 *   machine_callout_resolution()  one count of its source, ns
 *   machine_callout_at_the_tick() whether the tick alone looks at the queues,
 *                                 so that no wait ends between two (#1027)
 *   machine_callout_new()         `cpu''s queue wants its next interrupt by
 *                                 `latest' and no earlier than `earliest':
 *                                 FreeBSD's cpu_new_callout().  UINT64_MAX
 *                                 is none: nothing waits.  Called under that
 *                                 queue's lock, at splsched().
 */
uint64_t	machine_callout_now(void);
uint64_t	machine_callout_resolution(void);
boolean_t	machine_callout_at_the_tick(void);
void		machine_callout_new(int cpu, uint64_t latest, uint64_t earliest);

/* The queues, once, on the boot processor, before the first reset. */
void	callout_cpu_init_all(void);

/* The softclock threads, one bound to each processor, once threads can be. */
void	callout_start_softclocks(void);

/* #461: `cpu''s softclock thread once it has reached its loop, null before. */
struct thread;
struct thread	*callout_softclock_thread(int cpu);

#endif	/* _KERN_CALLOUT_H_ */
