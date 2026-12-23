/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What every switch does with the thread it switches to, before
 * switch_context() runs it (#1072).
 *
 * switch_context() has two callers: thread_invoke(), and mach_msg()'s direct
 * switch to a waiting receiver, which does not go through thread_invoke()
 * because that is what makes it fast.  Each had these lines of its own; they
 * are here once, and both call them.
 */

#ifndef	_KERN_THREAD_SWITCH_H_
#define	_KERN_THREAD_SWITCH_H_

#include <kern/ast.h>
#include <kern/cpu_data.h>
#include <kern/cpu_number.h>
#include <kern/thread.h>
#include <kern/timer.h>

/*
 * The new thread's ASTs become this processor's, and its timer the one that
 * runs.  At splsched, the thread claimed: nobody else can run it.
 */
static __inline__ void
thread_switch_prepare(thread_t thread)
{
	mp_disable_preemption();
	ast_context(thread->top_act, cpu_number());
	mp_enable_preemption();
	timer_switch(&thread->system_timer);
}

#endif	/* _KERN_THREAD_SWITCH_H_ */
