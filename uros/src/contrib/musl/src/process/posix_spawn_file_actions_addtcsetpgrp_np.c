/*
 * Uros patch (#1165): glibc's posix_spawn_file_actions_addtcsetpgrp_np(),
 * which glibc has had since 2.35 and musl does not.  The child makes its own
 * process group the foreground one of the terminal `fd' is, as
 * tcsetpgrp(fd, getpgrp()) would, in its order among the file actions and
 * before any code of the program's own has run.  A shell that starts the
 * first command of a foreground job with posix_spawn() needs it: a fork child
 * takes the terminal before its exec, and a spawned child would otherwise run
 * in the background until the shell gave the terminal to it, and be stopped
 * by SIGTTIN if it read first.  libposix-uros's child runs it
 * (posix_exec_fds.c).
 *
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <spawn.h>
#include <stdlib.h>
#include <errno.h>
#include "fdop.h"

int posix_spawn_file_actions_addtcsetpgrp_np(posix_spawn_file_actions_t *fa, int fd)
{
	if (fd < 0) return EBADF;
	struct fdop *op = malloc(sizeof *op);
	if (!op) return ENOMEM;
	op->cmd = FDOP_TCSETPGRP;
	op->fd = fd;
	if ((op->next = fa->__actions)) op->next->prev = op;
	op->prev = 0;
	fa->__actions = op;
	return 0;
}
