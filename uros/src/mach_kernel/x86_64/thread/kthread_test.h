/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -q: a kernel thread that has ended is not resumed by its creator (#1073).
 */

#ifndef _X86_64_THREAD_KTHREAD_TEST_H_
#define _X86_64_THREAD_KTHREAD_TEST_H_

#include <kern/thread_act.h>

void kthread_test(void);

/* Called from kernel_thread_start() by the widen's call site only (#1073). */
void kthread_probe(thread_act_t act);

#endif	/* _X86_64_THREAD_KTHREAD_TEST_H_ */
