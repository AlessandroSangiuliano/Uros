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
 * What a processor is about to run is a thread, and whole.
 *
 * The activation is inside its thread and points back to it, from the thread's
 * making to its end (#1073): thread_free() clears the pointer with the rest of
 * the activation, and memory that was never a thread's does not have it.  So
 * one compare says of every thread that is switched to that it is one and has
 * not been freed.  Asked before ast_context(), which reads the activation.
 * It was asked of two objects, each of which could be the other's no more
 * (#1072).
 *
 * Development kernels alone: a load and a compare at a switch.
 */
extern void	thread_activation_wrong(thread_t thread)
			__attribute__((__cold__));

static __inline__ void
thread_activation_check(thread_t thread)
{
	if (thread->top_act->thread != thread)
		thread_activation_wrong(thread);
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
