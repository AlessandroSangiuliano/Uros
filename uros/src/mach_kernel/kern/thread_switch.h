/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What every switch does with the thread it switches to, before
 * switch_context() runs it (#1072).
 *
 * switch_context() has two callers: thread_invoke(), and mach_msg()'s direct
 * switch to a waiting receiver, which does not go through thread_invoke()
 * because that is what makes it fast.  Each had these lines of its own, and a
 * check in one of them says nothing of the threads the other runs -- the
 * direct switch's are most of the switches of a system whose work is RPCs.
 * So they are here once, and both call them.
 */

#ifndef	_KERN_THREAD_SWITCH_H_
#define	_KERN_THREAD_SWITCH_H_

#include <uros_development.h>
#include <kern/ast.h>
#include <kern/cpu_data.h>
#include <kern/cpu_number.h>
#include <kern/cpu_time.h>
#include <kern/thread.h>

#if	UROS_DEVELOPMENT
/*
 * A thread has one activation, its own, with nothing above or below it and in
 * no pool.
 *
 * OSF's migrating RPC ran a client's shuttle on a server's activation, pushed
 * on the shuttle's chain and taken from a port's pool.  Nothing does since
 * #783, and an activation runs only on the stack of the shuttle it was made
 * with (#770), so every reader of top_act and of act->thread takes the two for
 * one thread.  #1053 takes the machinery out and #1071 makes the two objects
 * one: what both rely on is asked here, of every thread a processor is about
 * to run, and one that is otherwise is said by name.  Asked before ast_context(),
 * which reads the activation: a null one is said too, and is not a page fault
 * at a small address.
 *
 * Development kernels alone: five loads and five compares at a switch.
 */
extern void	thread_activation_wrong(thread_t thread, const char *field)
			__attribute__((__cold__));

static __inline__ void
thread_activation_check(thread_t thread)
{
	thread_act_t	act = thread->top_act;

	if (act == THR_ACT_NULL)
		thread_activation_wrong(thread, "top_act");
	if (act->thread != thread)
		thread_activation_wrong(thread, "thread");
	if (act->lower != THR_ACT_NULL)
		thread_activation_wrong(thread, "lower");
	if (act->higher != THR_ACT_NULL)
		thread_activation_wrong(thread, "higher");
	if (act->pool_port != 0)
		thread_activation_wrong(thread, "pool_port");
}
#else	/* UROS_DEVELOPMENT */
#define	thread_activation_check(thread)	((void) 0)
#endif	/* UROS_DEVELOPMENT */

/*
 * The new thread's ASTs become this processor's, and the processor's time is
 * charged to it and no longer to the old one (#788).  At splsched, the new
 * thread claimed: nobody else can run it.
 */
static __inline__ void
thread_switch_prepare(thread_t old_thread, thread_t new_thread)
{
	thread_activation_check(new_thread);

	mp_disable_preemption();
	ast_context(new_thread->top_act, cpu_number());
	mp_enable_preemption();
	cpu_time_switch(old_thread, new_thread);
}

#endif	/* _KERN_THREAD_SWITCH_H_ */
