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
 * Revision 2.16.4.5  92/09/15  17:21:33  jeffreyh
 * 	Added kernel task & threads profiling.
 * 	[92/07/17            bernadat]
 * 
 * Revision 2.16.4.4  92/04/30  11:59:08  bernadat
 * 	Consider user pc when profiling a user thread in kernel mode
 * 	[92/04/14            bernadat]
 * 
 * Revision 2.16.4.3  92/02/21  14:23:10  jsb
 * 	Removed include of norma_ipc.h (again).
 * 
 * Revision 2.16.4.2  92/02/18  19:09:02  jeffreyh
 * 	Added call to profile in clock_interrupt()
 * 	(Bernard Tabib & Andrei Danes @ gr.osf.org)
 * 	[92/01/02            bernadat]
 * 
 * Revision 2.16.4.1  92/01/21  21:50:49  jsb
 * 	Removed NORMA_IPC code.
 * 	[92/01/17  11:38:55  jsb]
 * 
 * Revision 2.16  91/08/03  18:18:56  jsb
 * 	NORMA_IPC: added call to netipc_timeout in hardclock.
 * 	[91/07/24  22:30:22  jsb]
 * 
 * Revision 2.15  91/07/31  17:45:57  dbg
 * 	Fixed timeout race.  Implemented host_adjust_time.
 * 	[91/07/30  17:03:54  dbg]
 * 
 * Revision 2.14  91/05/18  14:32:29  rpd
 * 	Fixed timeout/untimeout to use a fixed-size array of timers
 * 	instead of a zone.
 * 	[91/03/31            rpd]
 * 	Fixed host_set_time to update the mapped time value.
 * 	Changed the mapped time value to include a check field.
 * 	[91/03/19            rpd]
 * 
 * Revision 2.13  91/05/14  16:44:06  mrt
 * 	Correcting copyright
 * 
 * Revision 2.12  91/03/16  14:50:45  rpd
 * 	Updated for new kmem_alloc interface.
 * 	[91/03/03            rpd]
 * 	Use counter macros to track thread and stack usage.
 * 	[91/03/01  17:43:15  rpd]
 * 
 * Revision 2.11  91/02/05  17:27:45  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:14:47  mrt]
 * 
 * Revision 2.10  91/01/08  15:16:22  rpd
 * 	Added continuation argument to thread_block.
 * 	[90/12/08            rpd]
 * 
 * Revision 2.9  90/11/05  14:31:27  rpd
 * 	Unified untimeout and untimeout_try.
 * 	[90/10/29            rpd]
 * 
 * Revision 2.8  90/10/12  18:07:29  rpd
 * 	Fixed calls to thread_bind in host_set_time.
 * 	Fix from Philippe Bernadat.
 * 	[90/10/10            rpd]
 * 
 * Revision 2.7  90/09/09  14:32:18  rpd
 * 	Use decl_simple_lock_data.
 * 	[90/08/30            rpd]
 * 
 * Revision 2.6  90/08/27  22:02:48  dbg
 * 	Add untimeout_try for multiprocessors.  Reduce lint.
 * 	[90/07/17            dbg]
 * 
 * Revision 2.5  90/06/02  14:55:04  rpd
 * 	Converted to new IPC and new host port technology.
 * 	[90/03/26  22:10:04  rpd]
 * 
 * Revision 2.4  90/01/11  11:43:31  dbg
 * 	Switch to master CPU in host_set_time.
 * 	[90/01/03            dbg]
 * 
 * Revision 2.3  89/08/09  14:33:09  rwd
 * 	Include mach/vm_param.h and use PAGE_SIZE instead of NBPG.
 * 	[89/08/08            rwd]
 * 	Removed timemmap to machine/model_dep.c
 * 	[89/08/08            rwd]
 * 
 * Revision 2.2  89/08/05  16:07:11  rwd
 * 	Added mappable time code.
 * 	[89/08/02            rwd]
 * 
 * 14-Jan-89  David Golub (dbg) at Carnegie-Mellon University
 *	Split into two new files: mach_clock (for timing) and priority
 *	(for priority calculation).
 *
 *  8-Dec-88  David Golub (dbg) at Carnegie-Mellon University
 *	Use sentinel for root of timer queue, to speed up search loops.
 *
 * 30-Jun-88  David Golub (dbg) at Carnegie-Mellon University
 *	Created.
 *
 */ 
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990,1989,1988 Carnegie Mellon University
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
 *	File:	clock_prim.c
 *	Author:	Avadis Tevanian, Jr.
 *	Date:	1986
 *
 *	Clock primitives.
 */
#include <cpus.h>
#include <stat_time.h>
#include <mach_prof.h>
#include <kernel_test.h>
#include <gprof.h>

#include <mach/boolean.h>
#include <mach/machine.h>
#include <mach/time_value.h>
#include <mach/vm_param.h>
#include <mach/vm_prot.h>
#include <kern/counters.h>
#include <kern/cpu_number.h>
#include <kern/cpu_time.h>		/* #788: cpu_time_sample */
#include <kern/host.h>
#include <kern/lock.h>
#include <kern/mach_param.h>
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/profile.h>
#include <kern/posixtime.h>
#include <kern/sched.h>
#include <kern/sched_prim.h>
#include <kern/spl.h>
#include <kern/thread.h>
#include <kern/thread_swap.h>
#include <kern/time_out.h>
#include <kern/callout.h>
#include <machine_timebase.h>		/* MACHINE_TIMEBASE (#1025) */
#include <vm/vm_kern.h>
#include <sys/time.h>
#include <machine/mach_param.h>	/* HZ */

#include <mach/mach_server.h>
#include <mach/mach_host_server.h>

#include <profile/profile-mk.h>

#if	STAT_TIME
#define	TICKBUMP(t)	timer_bump(t, (1000000/HZ))
#else
#define	TICKBUMP(t)
#endif

/* Forwards */
static void	timeout_callouts_init(void);	/* #1025 */

boolean_t profile_kernel_services = TRUE;	/* Indicates wether or not we
						 * account kernel services 
						 * samples for user task */


#if KERNEL_TEST

#include <ddb/kern_test_defs.h>

extern unsigned int kern_test_intr_enable;
extern void kernel_test_intr(void);

#endif	/* KERNEL_TEST */


#ifndef	MACHINE_TIMEBASE
/*
 * The callout queues' clock where the machine keeps no timebase (#1025,
 * decided 12/12): the master processor's ticks, in nanoseconds.
 *
 * Sixty-four bits, so that it does not wrap, where timeout_ticks wraps after
 * 497 days at 100 Hz and a timeout across the wrap fires early (#722).  And
 * read whole: on i386 a 64-bit load is two loads, and one between the master's
 * two stores could read a count a turn of the low half away -- so read and
 * advanced with cmpxchg8b (__sync_*), which -march=i686 has.
 */
static volatile uint64_t	callout_tick_count;

static void
callout_tick_advance(void)
{
	(void) __sync_add_and_fetch(&callout_tick_count, 1);
}

uint64_t
machine_callout_now(void)
{
	return __sync_val_compare_and_swap(&callout_tick_count, 0, 0) *
	       (uint64_t) (1000000000 / hz);
}

uint64_t
machine_callout_resolution(void)
{
	return (uint64_t) (1000000000 / hz);
}

boolean_t
machine_callout_at_the_tick(void)
{
	return TRUE;
}

/*
 * Nothing to arm: every processor's tick runs its queue from hertz_tick(), so
 * a callout runs at its processor's first tick at or past its deadline --
 * within a tick past it whatever its precision, the clock's resolution, which
 * callout_when() adds to a wait asked from now so that none ends early.
 */
void
machine_callout_new(int cpu, uint64_t latest, uint64_t earliest)
{
	(void) cpu;
	(void) latest;
	(void) earliest;
}
#endif	/* MACHINE_TIMEBASE */


/*
 * Hertz rate clock interrupt servicing. Primarily used to
 * update CPU statistics, recompute thread priority, and to
 * do profiling
 */
void
hertz_tick(
	boolean_t	usermode,	/* executing user code */
	vm_offset_t	pc)
{
	extern char		etext;
	boolean_t		inkernel;
	register int		my_cpu;
	register thread_t	thread = current_thread();
	int			state;
	boolean_t		overide_idle = FALSE;
#if GPROF
	struct profile_vars	*pv;
	prof_uptrint_t		s;
#endif

#ifdef	lint
	pc++;
#endif	/* lint */

	mp_disable_preemption();
	my_cpu = cpu_number();

	/*
	 *	The system startup sequence initializes the clock
	 *	before kicking off threads.   So it's possible,
	 *	especially when debugging, to wind up here with
	 *	no thread to bill against.  So ignore the tick.
	 */
	if (thread == THREAD_NULL) {
		mp_enable_preemption();
		return;
	}

	/* Which half of its time the tick found the thread in (#788). */
	cpu_time_sample(thread, usermode);

	/*
	 * In kernel TEXT, which is narrower than "not in user mode": a sample
	 * taken at interrupt level in a trampoline, or past the end of the
	 * image, is neither.  Compared at pointer width -- the old cast to
	 * unsigned int kept the low half of both sides, which agreed with
	 * itself only for as long as the whole image sat inside one 4 GiB
	 * window (#453).
	 */
	inkernel = !usermode && (pc < (vm_offset_t)&etext);

	/*
	 * Hertz processing performed by all processors
	 * includes statistics gathering, state tracking,
	 * and quantum updating.
	 */
	counter(c_clock_ticks++);

#if     GPROF
	pv = PROFILE_VARS(my_cpu);
#endif

	if (usermode) {
		if (thread->sched_pri == DEPRESSPRI) {
			/* Treat depressed pri threads as if they were the
			 * the idle thread running in user mode:
			 */
			TICKBUMP(&current_processor()->idle_thread->
								user_timer);
			overide_idle = TRUE;
			state = CPU_STATE_IDLE;
#if GPROF
			if (pv->active)
			    PROF_CNT_INC(pv->stats.idle_ticks);
#endif
		} else {
			TICKBUMP(&thread->user_timer);
			if (thread->priority > BASEPRI_USER) {
				state = CPU_STATE_NICE;
			} else {
				state = CPU_STATE_USER;
			}
#if GPROF
			if (pv->active)
			    PROF_CNT_INC(pv->stats.user_ticks);
#endif
		}
	} else {
		if (thread->sched_pri == DEPRESSPRI) {
			/* Treat depressed pri threads as if they were the
			 * the idle thread running in kernel mode:
			 */
			TICKBUMP(&current_processor()->idle_thread->
								system_timer);
			overide_idle = TRUE;
			state = CPU_STATE_IDLE;
		} else {
			switch(processor_ptr[my_cpu]->state) {
			case PROCESSOR_VIDLE:
				/*
				 * If we are a user thread doing an idle loop (VIDLE
				 * state), donate our time to the idle thread for
				 * this processor:
				 */
				TICKBUMP(&processor_ptr[my_cpu]->
					 idle_thread->system_timer);
				overide_idle = TRUE;
				state = CPU_STATE_IDLE;
				break;

			case PROCESSOR_IDLE:
				TICKBUMP(&thread->system_timer);
				state = CPU_STATE_IDLE;
				break;

			default:
				TICKBUMP(&thread->system_timer);
				state = CPU_STATE_SYSTEM;
				break;
			}
		}
#if GPROF
		if (pv->active) {
			if (state == CPU_STATE_SYSTEM) {
				PROF_CNT_INC(pv->stats.kernel_ticks);
			} else {
				PROF_CNT_INC(pv->stats.idle_ticks);
			}

			if ((prof_uptrint_t)pc < _profile_vars.profil_info.lowpc) {
				PROF_CNT_INC(pv->stats.too_low);

			} else {
				s = (prof_uptrint_t)pc - _profile_vars.profil_info.lowpc;
				if (s < pv->profil_info.text_len) {
					LHISTCOUNTER *ptr = (LHISTCOUNTER *) pv->profil_buf;
					LPROF_CNT_INC(ptr[s / HISTFRACTION]);
				} else {
					PROF_CNT_INC(pv->stats.too_high);
				}
			}
		}
#endif
	}
	cpu_load_sample(my_cpu, state);
	thread_quantum_update(my_cpu, thread, 1,
			      overide_idle?CPU_STATE_SYSTEM:state);

#ifndef	MACHINE_TIMEBASE
	/*
	 * Hertz processing performed by the master-cpu
	 * exclusively.
	 *
	 * #1026: where the machine keeps a timebase there is none.  The time
	 * of day and the ticks since boot are read from it, whoever ticks and
	 * whoever does not.
	 */
	if (my_cpu == master_cpu) {
		timeout_ticks++;	/* the ticks since boot (#1025) */
		utime_tick();		/* update Unix (universal) time */
	}

	/*
	 * #1025: where the machine keeps no timebase, every processor's tick
	 * runs its own callout queue, at the time the master's ticks count.
	 * A machine that keeps one runs its queues from its own clock.
	 */
	if (my_cpu == master_cpu)
		callout_tick_advance();
	callout_process(machine_callout_now());
#endif	/* MACHINE_TIMEBASE */

#if	MACH_PROF
#if     DCI
/*
 * Do profile/trace stuff. Function profile located in profile.c
 */
	if (thread->act_profiled &&
	    processor_ptr[my_cpu]->state != PROCESSOR_VIDLE &&
	    thread->sched_pri != DEPRESSPRI) {
		if (inkernel && thread->map != kernel_map) {
			/* 
			 * Non-kernel thread running in kernel
			 * Register user pc (mach_msg, vm_allocate ...)
			 */
		  	if (profile_kernel_services)
				DCIprofile(my_cpu,
					   (natural_t)thread,
					   user_sp(thread), user_pc(thread),
					   thread->profil_buffer);
		} else {
			/*
			 * User thread and user mode or
			 * kernel thread and kernel mode
			 * register interrupted pc
			 */
			DCIprofile(my_cpu,
				(natural_t)thread,
				user_sp(thread), pc,
				thread->profil_buffer);
		}
	}
	if (kernel_task->task_profiled &&
	    processor_ptr[my_cpu]->state != PROCESSOR_VIDLE &&
	    thread->sched_pri != DEPRESSPRI) {
		if (inkernel && thread->map != kernel_map) {
		  	/*
			 * User thread not profiled in kernel mode,
			 * kernel task profiled, register kernel pc
			 * for kernel task
			 */
			DCIprofile(my_cpu,
				(natural_t)thread,
				user_sp(thread), pc,
				kernel_task->profil_buffer);
		}
	}
#else
	if (thread->act_profiled &&
	    processor_ptr[my_cpu]->state != PROCESSOR_VIDLE &&
	    thread->sched_pri != DEPRESSPRI) {
		if (inkernel && thread->map != kernel_map) {
			/* 
			 * Non-kernel thread running in kernel
			 * Register user pc (mach_msg, vm_allocate ...)
			 */
		  	if (profile_kernel_services)
		  		profile(user_pc(thread),
					thread->profil_buffer);
		} else
			/*
			 * User thread and user mode or
			 * user (server) thread in kernel-loaded server or
			 * kernel thread and kernel mode
			 * register interrupted pc
			 */
			profile(pc, thread->profil_buffer);
	}
	if (kernel_task->task_profiled &&
	    processor_ptr[my_cpu]->state != PROCESSOR_VIDLE &&
	    thread->sched_pri != DEPRESSPRI) {
		if (inkernel && thread->map != kernel_map)
		  	/*
			 * User thread not profiled in kernel mode,
			 * kernel task profiled, register kernel pc
			 * for kernel task
			 */
			profile(pc, kernel_task->profil_buffer);
	}
#endif /* DCI */
#endif	/* MACH_PROF */
#if KERNEL_TEST
	if (my_cpu == master_cpu && kern_test_intr_enable)
		kernel_test_intr();
#endif
	mp_enable_preemption();
}


/*
 * Kernel timeout services.
 */

#ifndef	MACHINE_TIMEBASE
natural_t timeout_ticks = 0;	/* ticks elapsed since bootup */
#endif	/* MACHINE_TIMEBASE */
void
timeout_init(void)
{
#ifndef	MACHINE_TIMEBASE
	timeout_ticks = 0;
#endif	/* MACHINE_TIMEBASE */
	timeout_callouts_init();		/* #1025 */
}

/*
 *	Compatibility for device drivers: timeout() and untimeout() (#1025).
 *
 *	A pool of callouts on the master processor's queue, run by its softclock
 *	thread, where the old list ran every one of these bound to the master
 *	("mandatory for drivers on platforms with asymmetric i/o").  The
 *	interval in ticks, a tick's nanoseconds each, and the precision a wait
 *	that says none gets.  Not allocated from a zone, because these can be
 *	called from interrupt handlers, as the old pool was not.
 *
 *	`set' is the pool's, under its lock: armed and not yet run nor taken
 *	back.  The function checks it there before it calls, so an untimeout()
 *	that comes first wins and one that comes after answers FALSE, as the old
 *	one did for an element already off the list.
 */

#define NTIMERS		20

static struct timeout_callout {
	struct callout	co;
	timeout_fcn_t	fcn;
	void		*param;
	boolean_t	set;
} timeout_callouts[NTIMERS];
decl_simple_lock_data(static, timeout_callouts_lock)

static void
timeout_callouts_init(void)
{
	int	i;

	simple_lock_init(&timeout_callouts_lock, ETAP_MISC_TIMER);
	for (i = 0; i < NTIMERS; i++) {
		callout_init(&timeout_callouts[i].co);
		timeout_callouts[i].set = FALSE;
	}
}

static void
timeout_callout_run(void *arg)
{
	struct timeout_callout	*t = (struct timeout_callout *) arg;
	timeout_fcn_t		fcn;
	void			*param;
	spl_t			s;

	s = splsched();
	simple_lock(&timeout_callouts_lock);
	if (!t->set || callout_pending(&t->co)) {
		/* taken back, or set again for later */
		simple_unlock(&timeout_callouts_lock);
		splx(s);
		return;
	}
	fcn = t->fcn;
	param = t->param;
	t->set = FALSE;
	simple_unlock(&timeout_callouts_lock);
	splx(s);
	(*fcn)(param);
}

/*
 *	Set timeout.
 *
 *	fcn:		function to call
 *	param:		parameter to pass to function
 *	interval:	timeout interval, in hz.
 */
void
timeout(
	timeout_fcn_t	fcn,
	void		*param,
	int		interval)
{
	struct timeout_callout	*t;
	spl_t			s;

	s = splsched();
	simple_lock(&timeout_callouts_lock);
	for (t = &timeout_callouts[0]; t < &timeout_callouts[NTIMERS]; t++)
		if (!t->set)
			break;
	if (t == &timeout_callouts[NTIMERS])
		panic("timeout");
	t->fcn = fcn;
	t->param = param;
	t->set = TRUE;
	(void) callout_reset_on(&t->co,
				(uint64_t) interval * (uint64_t) (1000000000 / hz),
				0, timeout_callout_run, t, master_cpu, 0);
	simple_unlock(&timeout_callouts_lock);
	splx(s);
}

/*
 * Returns a boolean indicating whether the timeout element was found
 * and removed.
 */
boolean_t
untimeout(
	register timeout_fcn_t	fcn,
	register void		*param)
{
	struct timeout_callout	*t;
	boolean_t		found = FALSE;
	spl_t			s;

	s = splsched();
	simple_lock(&timeout_callouts_lock);
	for (t = &timeout_callouts[0]; t < &timeout_callouts[NTIMERS]; t++) {
		if (t->set && t->fcn == fcn && t->param == param) {
			t->set = FALSE;
			(void) callout_stop(&t->co);
			found = TRUE;
			break;
		}
	}
	simple_unlock(&timeout_callouts_lock);
	splx(s);
	return (found);
}

