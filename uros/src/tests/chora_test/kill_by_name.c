/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/* kill_by_name.c -- kill_by_name.h. */

#include <mach.h>
#include <mach/bootstrap.h>		/* bootstrap_ports() */
#include <mach/mach_host.h>
#include <mach/task_name.h>
#include <mach_init.h>
#include <string.h>

#include "kill_by_name.h"

const char *
kill_by_name(const char *name)
{
	mach_port_t		host = MACH_PORT_NULL, dev = MACH_PORT_NULL;
	mach_port_t		wired = MACH_PORT_NULL, paged = MACH_PORT_NULL;
	mach_port_t		sec = MACH_PORT_NULL, pset_name = MACH_PORT_NULL;
	mach_port_t		pset = MACH_PORT_NULL, me = mach_task_self();
	task_port_array_t	tasks = 0;
	mach_msg_type_number_t	ntasks = 0, i;
	const char		*why = "no task of that name";
	kern_return_t		kr;

	kr = bootstrap_ports(bootstrap_port, &host, &dev, &wired, &paged, &sec);
	if (kr == KERN_SUCCESS)
		kr = processor_set_default(host, &pset_name);
	if (kr == KERN_SUCCESS &&
	    host_processor_set_priv(host, pset_name, &pset) != KERN_SUCCESS)
		return "not asked: the host port this line has is not the master "
		       "host port (no -H)";
	if (kr == KERN_SUCCESS)
		kr = processor_set_tasks(pset, &tasks, &ntasks);
	if (kr != KERN_SUCCESS)
		return "not asked: the tasks could not be listed";
	for (i = 0; i < ntasks; i++) {
		char			got[URMACH_TASK_NAME_MAX];
		mach_msg_type_number_t	cnt = sizeof got;

		memset(got, 0, sizeof got);
		if (why != NULL && tasks[i] != me &&
		    urmach_task_get_name(tasks[i], got, &cnt) == KERN_SUCCESS &&
		    strcmp(got, name) == 0) {
			why = task_terminate(tasks[i]) == KERN_SUCCESS ? NULL
			      : "task_terminate() refused";
		}
		(void)mach_port_deallocate(me, tasks[i]);
	}
	if (tasks != 0)
		(void)vm_deallocate(me, (vm_address_t)tasks,
				    ntasks * sizeof(*tasks));
	if (MACH_PORT_VALID(pset))
		(void)mach_port_deallocate(me, pset);
	if (MACH_PORT_VALID(pset_name))
		(void)mach_port_deallocate(me, pset_name);
	return why;
}
