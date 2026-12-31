/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * blk_driver.c -- blk_driver.h.
 *
 * The HAL says that a driver runs from when it has started its task, and the task has a name
 * once it has its device; chora answers on the port of that name when all that it serves is
 * to be found.  In between, and while the HAL has not heard yet that one has died, it is to
 * come.
 */

#include <mach.h>
#include <mach/module_pool.h>
#include <mach/task_name.h>
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <string.h>

#include "blk_driver.h"
#include "chora.h"			/* chora.defs's client half */
#include "hal.h"			/* hal.defs's */
#include "hal_device.h"			/* HAL_DRIVER_* */

static int
serves(const char *driver)
{
	mach_port_t		control = MACH_PORT_NULL;
	module_name_t		module;
	mach_msg_type_number_t	n = sizeof module;
	unsigned int		device;
	kern_return_t		kr;

	if (strchr(driver, '@') == NULL ||
	    netname_look_up(name_server_port, "", (char *)driver, &control)
	    != KERN_SUCCESS)
		return 0;
	kr = chora_status(control, module, &n, &device);
	(void)mach_port_deallocate(mach_task_self(), control);
	return kr == KERN_SUCCESS;
}

enum blk_driver
blk_driver_of(uint32_t device)
{
	const unsigned int	bus = device >> 8, slot = device >> 3 & 31, func = device & 7;
	urmach_task_name_data_t	name = "";
	mach_msg_type_number_t	len = sizeof name;
	mach_port_t		hal = MACH_PORT_NULL;
	int			state = HAL_DRIVER_NONE, starts = 0;

	if (netname_look_up(name_server_port, "", (char *)"hal", &hal) != KERN_SUCCESS)
		return BLK_DRIVER_NONE;
	if (hal_get_driver_state(hal, bus, slot, func, &state, &starts) != KERN_SUCCESS)
		state = HAL_DRIVER_NONE;
	if (state == HAL_DRIVER_RUNNING &&
	    (hal_get_device_driver(hal, bus, slot, func, name, &len) != KERN_SUCCESS ||
	     len == 0))
		name[0] = '\0';
	(void)mach_port_deallocate(mach_task_self(), hal);
	switch (state) {
	case HAL_DRIVER_RUNNING:
		return serves(name) ? BLK_DRIVER_SERVES : BLK_DRIVER_TO_COME;
	case HAL_DRIVER_RESTARTING:
	case HAL_DRIVER_UPDATING:
		return BLK_DRIVER_TO_COME;
	default:
		return BLK_DRIVER_NONE;
	}
}
