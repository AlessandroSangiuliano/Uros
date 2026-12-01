/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * NOT the MIG header: the five device-master routines uart.c calls, with the
 * signatures MIG generates from device_master.defs, answered by the model of
 * the 16550 in uart_irq_model.c (#1034), and by the model of the 8042 in
 * ps2_mouse_model.c for the ones ps2_mouse.c calls (#1042).
 */
#ifndef _UART_IRQ_MODEL_DEVICE_MASTER_H_
#define _UART_IRQ_MODEL_DEVICE_MASTER_H_

#include <mach.h>

kern_return_t device_io_port_read(mach_port_t master_port, natural_t port,
				  natural_t size, natural_t *data);
kern_return_t device_io_port_write(mach_port_t master_port, natural_t port,
				   natural_t size, natural_t data);
kern_return_t device_io_port_claim(mach_port_t master_port, natural_t port,
				   natural_t count, natural_t *console_released,
				   natural_t *klog_from);
kern_return_t device_io_port_unclaim(mach_port_t master_port, natural_t port);
kern_return_t device_io_port_set_divisor(mach_port_t master_port,
					 natural_t port, natural_t divisor,
					 natural_t *readback);

#endif
