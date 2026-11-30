/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/* NOT MACH: <mach/thread_switch.h> for uart_irq_model (#1034); the call is
 * the model's, and returns at once. */
#ifndef _UART_IRQ_MODEL_THREAD_SWITCH_H_
#define _UART_IRQ_MODEL_THREAD_SWITCH_H_

#include <mach.h>

#define SWITCH_OPTION_NONE	0
#define SWITCH_OPTION_DEPRESS	1
#define SWITCH_OPTION_WAIT	2

kern_return_t thread_switch(mach_port_t thread, int option,
			    mach_msg_timeout_t time);

#endif
