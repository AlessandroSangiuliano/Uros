/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * kill_by_name.h -- a task ended by its name, as an administrator would end a driver (#964):
 * chora_test's, gpu_test's (#970) and driver_killed_test's (#968).
 */

#ifndef _KILL_BY_NAME_H_
#define _KILL_BY_NAME_H_

/*
 * The task named `name' among those that the master host port lists, which the line in
 * bootstrap.conf gives this task with -H, terminated.  NULL, or why not.
 */
const char	*kill_by_name(const char *name);

#endif /* _KILL_BY_NAME_H_ */
