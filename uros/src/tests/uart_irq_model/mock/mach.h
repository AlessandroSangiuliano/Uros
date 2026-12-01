/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * NOT MACH.  The few Mach types, constants and calls uart.c, ps2_mouse.c and
 * char_module_abi.h name, for uart_irq_model (#1034) and ps2_mouse_model
 * (#1042) on the build machine.
 * The values are Mach's where uart.c compares them; the calls are the
 * model's, in uart_irq_model.c.
 */

#ifndef _UART_IRQ_MODEL_MACH_H_
#define _UART_IRQ_MODEL_MACH_H_

#include <stdint.h>
#include <stddef.h>

typedef unsigned int	natural_t;
typedef int		integer_t;
typedef int		kern_return_t;
typedef int		boolean_t;
typedef natural_t	mach_port_t;
typedef unsigned int	mach_msg_bits_t;
typedef natural_t	mach_msg_size_t;
typedef integer_t	mach_msg_id_t;
typedef integer_t	mach_msg_option_t;
typedef natural_t	mach_msg_timeout_t;
typedef kern_return_t	mach_msg_return_t;
typedef natural_t	mach_msg_type_number_t;

/* The size of Mach's, for the module ABI's event messages; never read. */
typedef struct {
	unsigned char	mig_vers, if_vers, reserved1, mig_encoding;
	unsigned char	int_rep, char_rep, float_rep, reserved2;
} NDR_record_t;

typedef struct {
	mach_msg_bits_t	msgh_bits;
	mach_msg_size_t	msgh_size;
	mach_port_t	msgh_remote_port;
	mach_port_t	msgh_local_port;
	mach_msg_size_t	msgh_reserved;
	mach_msg_id_t	msgh_id;
} mach_msg_header_t;

#define MACH_PORT_NULL			((mach_port_t)0)
#define KERN_SUCCESS			0
#define KERN_FAILURE			5
#define KERN_RESOURCE_SHORTAGE		6
#define MACH_MSG_SUCCESS		0
#define MACH_SEND_MSG			0x00000001
#define MACH_SEND_TIMEOUT		0x00000010
#define MACH_SEND_TIMED_OUT		0x10000004
#define MACH_MSG_TYPE_COPY_SEND		19
#define MACH_MSGH_BITS(remote, local)	((remote) | ((local) << 8))

mach_port_t		mach_task_self(void);
kern_return_t		mach_port_deallocate(mach_port_t task, mach_port_t name);
mach_msg_return_t	mach_msg(mach_msg_header_t *msg, mach_msg_option_t option,
				 mach_msg_size_t send_size,
				 mach_msg_size_t rcv_size, mach_port_t rcv_name,
				 mach_msg_timeout_t timeout, mach_port_t notify);
void			mach_print(const char *s);

#endif /* _UART_IRQ_MODEL_MACH_H_ */
