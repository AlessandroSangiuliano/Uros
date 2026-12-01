/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/* NOT sa_mach's <sys/timers.h>: the build machine's struct timespec and the
 * model's clock, for uart_irq_model (#1034) and ps2_mouse_model (#1042). */
#ifndef _UART_IRQ_MODEL_TIMERS_H_
#define _UART_IRQ_MODEL_TIMERS_H_

#include <time.h>

#define TIMEOFDAY	1

int getclock(int clock, struct timespec *ts);

#endif
