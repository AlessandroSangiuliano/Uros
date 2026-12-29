/*
 * Copyright 1991-1998 by Open Software Foundation, Inc. 
 *              All Rights Reserved 
 *  
 * Permission to use, copy, modify, and distribute this software and 
 * its documentation for any purpose and without fee is hereby granted, 
 * provided that the above copyright notice appears in all copies and 
 * that both the copyright notice and this permission notice appear in 
 * supporting documentation. 
 *  
 * OSF DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE 
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS 
 * FOR A PARTICULAR PURPOSE. 
 *  
 * IN NO EVENT SHALL OSF BE LIABLE FOR ANY SPECIAL, INDIRECT, OR 
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM 
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN ACTION OF CONTRACT, 
 * NEGLIGENCE, OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION 
 * WITH THE USE OR PERFORMANCE OF THIS SOFTWARE. 
 */
/*
 * MkLinux
 */
/* CMU_HIST */
/*
 * Revision 2.5  91/05/14  16:46:04  mrt
 * 	Correcting copyright
 * 
 * Revision 2.4  91/02/05  17:28:50  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:16:37  mrt]
 * 
 * Revision 2.3  90/08/07  17:58:47  rpd
 * 	Picked up fix to MACH_FIXPRI version of csw_needed.
 * 	[90/08/07            rpd]
 * 
 * Revision 2.2  90/06/02  14:55:44  rpd
 * 	Updated to new scheduling technology.
 * 	[90/03/26  22:15:22  rpd]
 * 
 * Revision 2.1  89/08/03  15:52:50  rwd
 * Created.
 * 
 * 20-Oct-88  David Golub (dbg) at Carnegie-Mellon University
 *	Use macro_help to avoid lint.
 *
 * 11-Aug-88  David Black (dlb) at Carnegie-Mellon University
 *	Make csw_needed a macro here.  Ignore first_quantum for local_runq.
 *
 *  9-Aug-88  David Black (dlb) at Carnegie-Mellon University
 *	No more runrun.
 *
 * 18-May-88  David Black (dlb) at Carnegie-Mellon University
 *	Added shutdown queue for shutdown thread.
 *
 * 29-Mar-88  David Black (dlb) at Carnegie-Mellon University
 *	SIMPLE_CLOCK: added sched_usec for drift compensation.
 *
 * 25-Mar-88  David Black (dlb) at Carnegie-Mellon University
 *	Added sched_load and related constants.  Moved thread_timer_delta
 *	here because it depends on sched_load.
 *
 * 19-Feb-88  David Black (dlb) at Carnegie-Mellon University
 *	Added sched_tick and shift definitions for more flexible ageing.
 *
 * 18-Nov-87  Avadis Tevanian (avie) at Carnegie-Mellon University
 *	Removed conditionals, purged history.
 */
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990,1989,1988,1987 Carnegie Mellon University
 * All Rights Reserved.
 * 
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 * 
 * CARNEGIE MELLON ALLOWS FREE USE OF THIS SOFTWARE IN ITS "AS IS"
 * CONDITION.  CARNEGIE MELLON DISCLAIMS ANY LIABILITY OF ANY KIND FOR
 * ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 * 
 * Carnegie Mellon requests users of this software to return to
 * 
 *  Software Distribution Coordinator  or  Software.Distribution@CS.CMU.EDU
 *  School of Computer Science
 *  Carnegie Mellon University
 *  Pittsburgh PA 15213-3890
 * 
 * any improvements or extensions that they make and grant Carnegie Mellon
 * the rights to redistribute these changes.
 */
/*
 */
/*
 *	File:	sched.h
 *	Author:	Avadis Tevanian, Jr.
 *	Date:	1985
 *
 *	Header file for scheduler.
 *
 */

#ifndef	_KERN_SCHED_H_
#define _KERN_SCHED_H_

#include <cpus.h>
#include <mach_rt.h>
#include <simple_clock.h>

#include <stdint.h>

#include <mach/policy.h>
#include <kern/kern_types.h>
#include <kern/queue.h>
#include <kern/lock.h>
#include <kern/macro_help.h>

/*
 *	Usage is counted in microseconds, whoever counts it
 *	(kern/cpu_time.h).  18 bit shift yields priorities.  PRI_SHIFT_2
 *	isn't needed.
 */
#define PRI_SHIFT	18

#if	MACH_RT
#define	NRQS	128			/* 128 run queues per cpu */
#else	/* MACH_RT */
#define NRQS	32			/* 32 run queues per cpu */
#endif	/* MACH_RT */

#define NRQBM	(NRQS / 32)		/* number of run queue bit maps */
#define LPRI (NRQS - 3)			/* lowest pri reachable w/o depress*/
#define DEPRESSPRI (NRQS - 2)		/* depress priority */
#define MINPRI	DEPRESSPRI		/* lowest legal priority schedulable */
#define	IDLEPRI	(NRQS - 1)		/* idle thread priority */

/*
 *	Default base priorities for threads.
 */
#define PRI_USER_CHUNK  	(16+(NRQS/8))
#define PRI_KERNEL_CHUNK 	(NRQS-PRI_USER_CHUNK)/2
#define	BASEPRI_KERNEL		0
#define BASEPRI_SYSTEM		PRI_KERNEL_CHUNK
#define BASEPRI_USER		(NRQS-PRI_USER_CHUNK)
#define BASEPRI_SERVER		BASEPRI_SYSTEM+(BASEPRI_USER-BASEPRI_SYSTEM)/2

/*
 *	Macro to check for invalid priorities.
 */
#define invalid_pri(pri) (((pri) < 0) || ((pri) > MINPRI))

/*
 * An RR quantum, in milliseconds as policy.h's structures carry it (#787): one
 * that is a quantum at all, and whose microseconds, which the kernel keeps
 * (#1027), an int can hold.  Zero or negative made a quantum of a tick at most,
 * and above the bound the multiplication overflowed.
 */
#define	POLICY_RR_QUANTUM_MAX	1000000		/* ms */
#define	invalid_rr_quantum(ms)	(((ms) <= 0) || ((ms) > POLICY_RR_QUANTUM_MAX))


struct run_queue {
	queue_head_t		runq[NRQS];	/* one for each priority */
	decl_simple_lock_data(,lock)		/* one lock for all queues */
	int			bitmap[NRQBM];	/* run queue bitmap array */
	int			low;		/* low queue value */
	int			count;		/* count of threads runable */
	int			depress_count;	/* count of depressed threads */
};

typedef struct run_queue	*run_queue_t;
#define RUN_QUEUE_NULL	((run_queue_t) 0)

#if NCPUS > 1

#define csw_needed(thread, processor) (					  \
	(thread)->state & TH_SUSP ||					  \
	((processor)->first_quantum? 					  \
	 ((processor)->runq.low < (thread)->sched_pri ||		  \
	  (processor)->processor_set->runq.low < (thread)->sched_pri) :	  \
	 ((processor)->runq.low <= (thread)->sched_pri ||		  \
	  (processor)->processor_set->runq.low <= (thread)->sched_pri)))

#else /*NCPUS > 1*/

#define csw_needed(thread, processor) (					  \
	(thread)->state & TH_SUSP ||					  \
	((processor)->first_quantum?				  	  \
	  ((processor)->processor_set->runq.low < (thread)->sched_pri) :  \
	 ((processor)->processor_set->runq.low <= (thread)->sched_pri)))

#endif /*NCPUS > 1*/

/*
 *	Scheduler routines.
 */

/* Remove thread from its run queue */
extern run_queue_t	rem_runq(
				thread_t	th);

/* Mach factor computation (in mach_factor.c) */
extern void		compute_mach_factor(void);

/* What a tick asks of the thread that it finds (in priority.c) */
extern void		thread_quantum_update(
				int		mycpu,
				thread_t	thread,
				int		state);

/* And what the end of a slice does, between two ticks too (#1027) */
extern void		thread_slice_update(
				processor_t	myprocessor,
				thread_t	thread,
				unsigned long	now);

extern queue_head_t	action_queue;	/* assign/shutdown queue */

decl_simple_lock_data(extern,action_lock)	/* #300: real definition lives in kern/machine.c */

/*
 * ── A thread's slice (#1027) ───────────────────────────────────────────
 *
 * What a thread may have of its processor before one as good as it takes over.
 * It is a time, and it ends at a deadline: processor->slice_end, by a clock of
 * the machine's (<machine/slice.h>), whose timer is armed for it on x86-64.  It
 * was a count of the ticks that found the thread, and ended at one of them.
 *
 * It begins as the thread is switched to.  A thread that a better one preempts
 * keeps the rest of it (thread->unconsumed_quantum), and one that gives its
 * processor to another by name -- the receiver of an RPC, a futex's waiter,
 * the hint of a thread_switch() -- gives it the rest too: two that hand it to
 * each other have one between them, and not a whole one each time.  A thread
 * whose slice is over runs on, until one as good as it is ready
 * (first_quantum, csw_needed()).
 *
 * A timesharing thread has sched_slice_us, whatever the load.  An RR thread has
 * its own, thread->sched_data, in microseconds as well; a FIFO thread none.
 */
#define	SCHED_SLICE_US	10000
#define	SCHED_SLICE_US_LEAST	100	/* what a command line may ask for */
#define	SCHED_SLICE_US_MOST	1000000
extern unsigned		sched_slice_us;

/*
 *	Macro to check for invalid priorities.
 */

#define invalid_pri(pri) (((pri) < 0) || ((pri) > MINPRI))

/*
 *	Shift structures for holding update shifts.  Actual computation
 *	is  usage = (usage >> shift1) +/- (usage >> abs(shift2))  where the
 *	+/- is determined by the sign of shift 2.
 */
struct shift {
	int	shift1;
	int	shift2;
};

typedef	struct shift	*shift_t, shift_data_t;

/*
 *	sched_tick increments once a second.  Used to age priorities.
 */

extern unsigned	sched_tick;

#define SCHED_SCALE	128
#define SCHED_SHIFT	7

/*
 *	#1189: usage stops at the most its 32 bits hold.  A thread that has a
 *	processor to itself comes to 8/3 of a second's worth, 3.4e8 for each
 *	thread runnable per processor: past 4.29e9 from thirteen on, where the
 *	sum wrapped and the hog had the priority of a thread that hardly runs.
 */
static __inline__ unsigned
sched_usage_sum(
	unsigned	usage,
	uint64_t	more)
{
	return more > (uint64_t) (~0U - usage) ? ~0U : usage + (unsigned) more;
}

/*
 *	thread_timer_delta adds to a thread's usage what it was charged
 *	since the last time, user and system (kern/cpu_time.h).
 */

#define thread_timer_delta(thread)  				\
MACRO_BEGIN							\
	register unsigned	delta;				\
								\
	delta = cpu_time_delta(thread);				\
	(thread)->cpu_delta += delta;				\
	(thread)->sched_delta = sched_usage_sum((thread)->sched_delta, \
		(uint64_t) delta * (thread)->processor_set->sched_load); \
MACRO_END

#if	SIMPLE_CLOCK
/*
 *	sched_usec is an exponential average of number of microseconds
 *	in a second for clock drift compensation.
 */

extern int	sched_usec;
#endif	/* SIMPLE_CLOCK */

#endif	/* _KERN_SCHED_H_ */
