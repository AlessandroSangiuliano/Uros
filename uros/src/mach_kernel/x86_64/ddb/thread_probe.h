/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Two threads made to be looked at (#428, #771, #1078); the reasoning is in
 * thread_probe.c.
 */

#ifndef _X86_64_DDB_THREAD_PROBE_H_
#define _X86_64_DDB_THREAD_PROBE_H_

/*
 * -L: a thread asleep under two functions with names of their own, and the
 * debugger's prompt opened on it.
 */
void	sleeper_start(void);

/*
 * -l: a thread whose first function returns; the machine stops naming it.
 * Returns only when it did not.
 */
void	start_return_start(void);

#endif	/* _X86_64_DDB_THREAD_PROBE_H_ */
