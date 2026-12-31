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
 * Revision 2.5.5.1  92/03/28  10:10:55  jeffreyh
 * 	Pick up changes from MK71
 * 	[92/03/20  13:18:18  jeffreyh]
 * 
 * Revision 2.6  92/02/19  13:43:42  elf
 * 	Add include of <kern/assert.h>. Under MACH_ASSERT conditionals,
 * 	 make the loop in timer_grab fail assertion fail if it loops more
 * 	 than 10000 times.
 * 	[92/01/15            danner]
 * 	Added version to timer grab that can be called by the kernel debugger.
 * 	Will work even if the time is not normalized.
 * 	[91/09/19  13:47:32  danner]
 * 
 * Revision 2.6  92/02/18  18:00:20  elf
 * 	Merged up.
 * 	[92/01/22  18:45:01  danner]
 * 
 * Revision 2.5  91/07/31  17:51:35  dbg
 * 	Allow all routines to be defined in machine-dependent code.
 * 	[91/07/30  17:08:39  dbg]
 * 
 * Revision 2.4  91/05/14  16:49:52  mrt
 * 	Correcting copyright
 * 
 * Revision 2.3  91/02/05  17:31:02  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:20:58  mrt]
 * 
 * Revision 2.2  90/08/07  17:59:21  rpd
 * 	Converted timer_grab to a real function.
 * 	Picked up optimized timer_normalize and timer_grab,
 * 	based on new timer representation.
 * 	[90/08/07            rpd]
 * 
 * Revision 2.1  89/08/03  15:47:54  rwd
 * Created.
 * 
 *  8-Dec-88  David Golub (dbg) at Carnegie-Mellon University
 *	Fixed include files for MACH_KERNEL.
 *
 * 26-Oct-88  David Black (dlb) at Carnegie-Mellon University
 *	New overflow logic.  Check low_bits directly for risk of
 *	overflow.  Gets rid of service_timers().  Suggested by dbg.
 *
 * 20-Oct-88  David Golub (dbg) at Carnegie-Mellon University
 *	Use macro_help to avoid lint.
 *
 * 18-May-88  David Golub (dbg) at Carnegie-Mellon University
 *	HC compiler does not consider '| =' to be the same as '|='.
 *
 *  9-May-88  David Golub (dbg) at Carnegie-Mellon University
 *	Added register declarations.  Not all machines enjoy the luxury
 *	of a reasonable compiler.
 *
 * 20-Apr-88  David Black (dlb) at Carnegie-Mellon University
 *	Removed thread_times system call.
 *
 * 29-Mar-88  David Black (dlb) at Carnegie-Mellon University
 *	Normalize old timer on interrupt exit if needed.
 *
 * 19-Feb-88  David Black (dlb) at Carnegie-Mellon University
 *	Massive changes - parametrize most constants to deal with
 *	different clock frequencies, field name changes in timer
 *	structure.  Replace array in thread structure with individual
 *	timers.  Implemented timer_delta and timer_current_delta routines
 *	to efficiently read timing information for scheduler.
 *
 * 12-Feb-88  David Black (dlb) at Carnegie-Mellon University
 *	Use time_value_t's instead of struct timeval's.
 *
 * 28-Jan-88  David Black (dlb) at Carnegie-Mellon University
 *	Rewrote thread_times for new port naming and thread referencing
 *	logic.
 *
 * 26-Mar-87  David Black (dlb) at Carnegie-Mellon University
 *	Changed trap entry and exit routines to always set correct timer
 *	regardless of current timer.
 *
 * 18-Mar-87  David L. Black (dlb) at Carnegie-Mellon University
 *	Moved kickoff of service_timers() into init_main.c because
 *	callout queue is not initialized when init_timers is called.
 *
 * 23-Feb-87  David L. Black (dlb) at Carnegie-Mellon University
 *	Created.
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

#include <mach/kern_return.h>
#include <mach/port.h>
#include <kern/queue.h>
#include <kern/thread.h>
#include <mach/time_value.h>
#include <kern/cpu_time.h>

#include <kern/assert.h>
#include <kern/macro_help.h>

/* Forwards */
void		timer_grab(
			timer_t		timer,
			timer_save_t	save);

/*
 *	timer_init initializes a single timer.
 */
void
timer_init(
	register timer_t	this_timer)
{
	this_timer->low_bits = 0;
	this_timer->high_bits = 0;
	this_timer->high_bits_check = 0;
}

/*
 *	timer_normalize normalizes the value of a timer.  It is
 *	called only rarely, to make sure low_bits never overflows.
 */

void
timer_normalize(
	register timer_t	timer)
{
	unsigned int	high_increment;

	/*
	 *	Calculate high_increment, then write high check field first
	 *	followed by low and high.  timer_grab() reads these fields in
	 *	reverse order so if high and high check match, we know
	 *	that the values read are ok.
	 */

	high_increment = timer->low_bits/TIMER_HIGH_UNIT;
	timer->high_bits_check += high_increment;
	timer->low_bits %= TIMER_HIGH_UNIT;
	timer->high_bits += high_increment;
}

/*
 *	timer_grab() retrieves the value of a timer.
 *
 *	Critical scheduling code uses TIMER_DELTA macro in timer.h
 *	(called from cpu_time_delta below).
 */

void
timer_grab(
	timer_t		timer,
	timer_save_t	save)
{
#if MACH_ASSERT
	unsigned int passes=0;
#endif
	do {
		(save)->high = (timer)->high_bits;
		(save)->low = (timer)->low_bits;
	/*
	 *	If the timer was normalized while we were doing this,
	 *	the high_bits value read above and the high_bits check
	 *	value will not match because high_bits_check is the first
	 *	field touched by the normalization procedure, and
	 *	high_bits is the last.
	 *
	 *	Additions to timer only touch low bits and
	 *	are therefore atomic with respect to this.
	 */
#if MACH_ASSERT
		passes++;
		assert(passes < 10000);
#endif		
	} while ( (save)->high != (timer)->high_bits_check);
}

/*
 *	What a processor has done since it started, in ticks: what
 *	hertz_tick() counted, on the processor itself.
 */
void
cpu_load_read(
	int		cpu,
	natural_t	ticks[CPU_STATE_MAX])
{
	int	state;

	for (state = 0; state < CPU_STATE_MAX; state++)
		ticks[state] = (natural_t) *(volatile integer_t *)
			&machine_slot[cpu].cpu_ticks[state];
}

/*
 *	thread_read_times reads the user and system times from a thread.
 *	Time accumulated since last timestamp is not included.  Should
 *	be called at splsched() to avoid having user and system times
 *	be out of step.  Doesn't care if caller locked thread.
 */
void
thread_read_times(
	thread_t 	thread,
	time_value_t	*user_time_p,
	time_value_t	*system_time_p)
{
	timer_save_data_t	temp;
	register timer_t	timer;

	timer = &thread->user_timer;
	timer_grab(timer, &temp);

	user_time_p->seconds = temp.high + temp.low/1000000;
	user_time_p->microseconds = temp.low % 1000000;

	timer = &thread->system_timer;
	timer_grab(timer, &temp);

	system_time_p->seconds = temp.high + temp.low/1000000;
	system_time_p->microseconds = temp.low % 1000000;
}

/*
 *	timer_delta takes the difference of a saved timer value
 *	and the current one, and updates the saved value to current.
 *	The difference is returned as a function value.  See
 *	TIMER_DELTA macro (timer.h) for optimization to this.
 */

unsigned
timer_delta(
	register timer_t timer,
	timer_save_t	save)
{
	timer_save_data_t	new_save;
	register unsigned	result;

	timer_grab(timer,&new_save);
	result = (new_save.high - save->high) * TIMER_HIGH_UNIT +
		new_save.low - save->low;
	save->high = new_save.high;
	save->low = new_save.low;
	return(result);
}

/*
 *	cpu_time_delta takes care of both thread timers: what the ticks
 *	charged the thread since it was last called, in microseconds.
 */

unsigned
cpu_time_delta(
	thread_t	thread)
{
	register unsigned	delta = 0;

	TIMER_DELTA(thread->system_timer, thread->system_timer_save, delta);
	TIMER_DELTA(thread->user_timer, thread->user_timer_save, delta);
	return(delta);
}
