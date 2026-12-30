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
#include <machine/slice.h>

#if	UROS_DEVELOPMENT
/*
 * What a processor is about to run is a thread, and has not been freed.
 *
 * A thread keeps its own address from its making to its end (`itself'):
 * act_teardown() clears it as the thread is freed, and memory that was never a
 * thread's does not have it.  So one compare says it of every thread that is
 * switched to.  Asked before ast_context(), which reads the thread.
 *
 * Development kernels alone: a load and a compare at a switch.
 */
extern void	thread_switch_wrong(thread_t thread)
			__attribute__((__cold__));

static __inline__ void
thread_switch_check(thread_t thread)
{
	if (thread->itself != thread)
		thread_switch_wrong(thread);
}
#else	/* UROS_DEVELOPMENT */
#define	thread_switch_check(thread)	((void) 0)
#endif	/* UROS_DEVELOPMENT */

/*
 * The new thread's ASTs become this processor's, and the processor's time is
 * charged to it and no longer to the old one (#788).  At splsched, the new
 * thread claimed: nobody else can run it.  When that was, by the slices' clock
 * (#1027): thread_invoke() begins one from it, and mach_msg()'s switch does
 * not, whose receiver goes on with the sender's.
 */
static __inline__ unsigned long
thread_switch_prepare(thread_t old_thread, thread_t new_thread)
{
	thread_switch_check(new_thread);

	mp_disable_preemption();
	ast_context(new_thread, cpu_number());
	mp_enable_preemption();
	return cpu_time_switch(old_thread, new_thread);
}

#endif	/* _KERN_THREAD_SWITCH_H_ */
