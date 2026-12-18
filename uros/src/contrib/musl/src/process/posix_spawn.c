/*
 * Uros patch (#1165): a posix_spawn() here is a spawn of a new task -- made
 * from the image, given its descriptors and its file actions -- and not a
 * __clone() whose child shares the caller's memory until its execve().
 * libposix-uros's __clone() makes a thread of the caller's own task, the
 * pthreads' recipe (clone.s): musl's "child" had the caller's memory, no TLS,
 * and its port name for a pid.  At one processor posix_spawn() answered at
 * once with that name and the program never started; at four the thread's
 * first touch of its own thread state ended the caller.
 *
 * The actions go to libposix-uros in the order they were added, which the
 * child runs before its main(), as POSIX has a child run them before its
 * exec; the attributes as they are; posix_spawnp() is the same with a search
 * of PATH, which it marks by setting __fn.
 */
#define _GNU_SOURCE
#include <spawn.h>
#include <stdlib.h>
#include <errno.h>
#include <signal.h>
#include "fdop.h"

/* libposix-uros's posix_spawn.c has the same: one action, in its order. */
struct __uros_spawn_op {
	int cmd, fd, srcfd, oflag;
	mode_t mode;
	const char *path;
};

int __uros_posix_spawnx(pid_t *, const char *, int,
	const struct __uros_spawn_op *, int, int, pid_t,
	const sigset_t *, const sigset_t *, char *const [], char *const []);

int posix_spawn(pid_t *restrict res, const char *restrict path,
	const posix_spawn_file_actions_t *fa,
	const posix_spawnattr_t *restrict attr,
	char *const argv[restrict], char *const envp[restrict])
{
	struct __uros_spawn_op *ops = 0;
	struct fdop *op;
	int n = 0, i = 0, ret;

	if (fa && fa->__actions) {
		for (op = fa->__actions; op->next; op = op->next) n++;
		n++;
		ops = malloc(n * sizeof *ops);
		if (!ops) return ENOMEM;
		/* The list's head is the action added last: from its tail back. */
		for (; op; op = op->prev, i++) {
			ops[i].cmd = op->cmd;
			ops[i].fd = op->fd;
			ops[i].srcfd = op->srcfd;
			ops[i].oflag = op->oflag;
			ops[i].mode = op->mode;
			ops[i].path = op->path;
		}
	}
	ret = __uros_posix_spawnx(res, path, attr && attr->__fn, ops, n,
		attr ? attr->__flags : 0, attr ? attr->__pgrp : 0,
		attr ? &attr->__mask : 0, attr ? &attr->__def : 0, argv, envp);
	free(ops);
	return ret;
}
