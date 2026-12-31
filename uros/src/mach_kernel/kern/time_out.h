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
 * Revision 2.5  91/07/31  17:51:15  dbg
 * 	Fix race condition.
 * 	[91/07/30  17:08:00  dbg]
 * 
 * Revision 2.4  91/05/14  16:49:27  mrt
 * 	Correcting copyright
 * 
 * Revision 2.3  91/02/05  17:30:51  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:20:31  mrt]
 * 
 * Revision 2.2  90/11/05  14:32:00  rpd
 * 	Changed untimeout to return boolean.
 * 	[90/10/29            rpd]
 * 
 * Revision 2.1  89/08/03  15:57:24  rwd
 * Created.
 * 
 * 14-Jun-88  David Golub (dbg) at Carnegie-Mellon University
 *	Created.
 *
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

#ifndef	_KERN_TIME_OUT_H_
#define	_KERN_TIME_OUT_H_

/*
 * Mach time-out and time-of-day facility.
 */

#include <mach/boolean.h>
#include <kern/lock.h>
#include <kern/queue.h>
#include <kern/zalloc.h>
#include <kern/processor.h>
#include <machine_timebase.h>		/* MACHINE_TIMEBASE (#1026) */

/*
 *	Timers in kernel:
 */
extern unsigned long elapsed_ticks; /* number of ticks elapsed since bootup */
extern int	hz;		/* number of ticks per second */
extern int	tick;		/* number of usec per tick */

typedef void (*timeout_fcn_t)(void *);

/* Initialize timeout module */
extern void	timeout_init(void);

/*
 * ⚠️ vm_offset_t, not natural_t.
 *
 * The argument is a program counter, and natural_t is 32 bits on every
 * target -- so on a 64-bit machine the interface itself truncated the
 * instruction pointer before the profiler ever saw it, and every kernel
 * sample would have carried the low half of an address whose upper half is
 * what says it is a kernel address at all (#453, #415).
 */
extern void	hertz_tick(
			boolean_t	usermode, /* executing user code */
			vm_offset_t	pc);

/* Clock ticks since boot, counted by the master's hertz_tick(); a plain
   read is a snapshot (#787: tests bound their waits on it).  No timer
   counts by it since #1025: the callout queues run by the time in ns.

   #1026: where the machine keeps a timebase it is the time since the start,
   in ticks, and nobody counts: the master has no tick while it has nothing to
   run, and a wait on another processor bounded by its count had no end.  It
   never steps back, on whichever processor it is read. */
#ifdef	MACHINE_TIMEBASE
#define	timeout_ticks	machine_timeout_ticks()
#else	/* MACHINE_TIMEBASE */
extern	natural_t	timeout_ticks;
#endif	/* MACHINE_TIMEBASE */

/* for public timer elements */

/* Set timeout */
extern void		timeout(
				timeout_fcn_t	fcn,
				void		*param,
				int		interval);

/* Cancel timeout */
extern boolean_t	untimeout(
				timeout_fcn_t	fcn,
				void		*param);

#endif	/* _KERN_TIME_OUT_H_ */
