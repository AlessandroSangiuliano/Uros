/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * libposix-uros -- posix_spawn() as a spawn of a new task (#1165).
 *
 * musl's posix_spawn() started its child with __clone(CLONE_VM|CLONE_VFORK)
 * and expected a process sharing the caller's memory until its execve(); the
 * __clone() here is the pthreads' recipe, a thread of the caller's own task,
 * with no TLS.  At one processor posix_spawn() answered at once with the
 * thread's port name for a pid and the program never started; at four the
 * thread's first touch of its own thread state ended the caller.  musl's
 * posix_spawn.c now hands its request here.
 *
 * The child is made from the image by __uros_spawn_ext(), registered with
 * proc_server as the caller's child, as execve()'s spawn is when it does not
 * replace its caller, and handed in the handoff page (uros_fd_handoff.h):
 *
 *   - the descriptors an execve would hand over, marked lent: the caller goes
 *     on holding them, and the child's last close of one must not close it
 *     at its server, which counts no holders (#932);
 *   - the close-on-exec files the file actions dup2() from, which the child
 *     closes once its actions have run;
 *   - its signal mask -- the attributes', or the caller's -- and the signals
 *     it keeps ignored -- the caller's, less POSIX_SPAWN_SETSIGDEF's;
 *   - the file actions, in the order they were added, which the child runs
 *     before its main() (posix_exec_fds.c), as POSIX has a child run them
 *     before its exec.  The caller's own table is never touched.
 *
 * A new session and a process group are asked of proc_server before the
 * child's thread is resumed.  glibc's posix_spawn_file_actions_addtcsetpgrp_np()
 * is a file action here too: the child makes its group the foreground one of
 * the terminal it names, in its order among the actions, before any code of
 * the program's own runs.  What cannot be honoured is refused with an
 * errno, not ignored: chdir() and fchdir() actions (Uros has no current
 * directory, and no chdir()), and the scheduling attributes.  RESETIDS is
 * nothing to do with one user, and USEVFORK nothing at all.
 */

#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <mach.h>

#include "proc_types.h"
#include "uros_fd_handoff.h"

/* musl's posix_spawn.c has the same: one action, in its order. */
struct __uros_spawn_op {
    int         cmd, fd, srcfd, oflag;
    mode_t      mode;
    const char *path;
};

/* musl's fdop.h's commands. */
#define SPAWN_OP_CLOSE   1
#define SPAWN_OP_DUP2    2
#define SPAWN_OP_OPEN    3
#define SPAWN_OP_CHDIR   4
#define SPAWN_OP_FCHDIR  5
#define SPAWN_OP_TCSETPGRP  6   /* Uros's fdop.h: glibc's addtcsetpgrp_np */

/* What PATH is when the environment has none, as musl's execvp() takes it. */
#define SPAWN_DEFAULT_PATH  "/usr/local/bin:/bin:/usr/bin"
#define SPAWN_NAME_MAX      1024

extern int  __uros_spawn_ext(const char *path, char *const argv[],
                             char *const envp[], mach_port_t *out_task,
                             mach_port_t *out_thread, proc_pid_t *out_pid,
                             int replace_self,
                             const struct uros_fd_handoff *fds,
                             const void *spawn, size_t spawn_bytes,
                             int setsid_child, int setpgid_child,
                             proc_pid_t pgrp);
extern int  __uros_serialize_fds_lent(struct uros_fd_handoff *blob,
                                      const int *src, int nsrc);
extern void __uros_sig_snapshot(uint64_t *mask, uint64_t *ignored);

int __uros_posix_spawnx(pid_t *res, const char *path, int search,
                        const struct __uros_spawn_op *ops, int nops,
                        int flags, pid_t pgrp, const sigset_t *mask,
                        const sigset_t *def, char *const argv[],
                        char *const envp[]);

/* A sigset_t's signals 1 to 64, bit n - 1 for signal n. */
static uint64_t
sigset64(const sigset_t *s)
{
    uint64_t v = 0;

    memcpy(&v, s, sizeof v);
    return v;
}

/*
 * The second half of the handoff page: the signal state and the actions.
 * Returns its bytes, or a negative errno: ENOSYS for an action Uros cannot
 * run, ENOMEM when they do not fit.  `src' gets the dup2()s' sources.
 */
static long
spawn_section(unsigned char *sp, const struct __uros_spawn_op *ops, int nops,
              int flags, const sigset_t *mask, const sigset_t *def,
              int *src, int *nsrc)
{
    struct uros_spawn_handoff *h = (struct uros_spawn_handoff *)sp;
    unsigned char *p = sp + sizeof *h;
    unsigned char *const end = sp + UROS_SPAWN_HANDOFF_ROOM;
    uint64_t caller_mask, caller_ignored;
    int i;

    memset(sp, 0, UROS_SPAWN_HANDOFF_ROOM);
    __uros_sig_snapshot(&caller_mask, &caller_ignored);
    h->magic   = UROS_SPAWN_HANDOFF_MAGIC;
    h->flags   = UROS_SPAWN_HAS_MASK;
    h->sigmask = (flags & POSIX_SPAWN_SETSIGMASK) && mask ? sigset64(mask)
                                                          : caller_mask;
    h->ignored = caller_ignored;
    if ((flags & POSIX_SPAWN_SETSIGDEF) && def)
        h->ignored &= ~sigset64(def);

    *nsrc = 0;
    for (i = 0; i < nops; i++) {
        struct uros_spawn_action *a = (struct uros_spawn_action *)p;
        size_t len = sizeof *a, pathlen = 0;

        switch (ops[i].cmd) {
        case SPAWN_OP_CLOSE:
            break;
        case SPAWN_OP_DUP2:
            if (*nsrc < UROS_FD_HANDOFF_MAX)
                src[(*nsrc)++] = ops[i].srcfd;
            break;
        case SPAWN_OP_TCSETPGRP:
            break;
        case SPAWN_OP_OPEN:
            pathlen = strlen(ops[i].path) + 1;
            if (pathlen > UINT16_MAX)
                return -ENAMETOOLONG;
            len = (sizeof *a + pathlen + 7) & ~(size_t)7;
            break;
        default:        /* chdir, fchdir: no current directory here */
            return -ENOSYS;
        }
        if (len > (size_t)(end - p))
            return -ENOMEM;
        a->cmd     = (uint16_t)(ops[i].cmd == SPAWN_OP_CLOSE ?
                                UROS_SPAWN_ACT_CLOSE :
                                ops[i].cmd == SPAWN_OP_DUP2 ?
                                UROS_SPAWN_ACT_DUP2 :
                                ops[i].cmd == SPAWN_OP_TCSETPGRP ?
                                UROS_SPAWN_ACT_TCSETPGRP : UROS_SPAWN_ACT_OPEN);
        a->pathlen = (uint16_t)pathlen;
        a->fd      = ops[i].fd;
        a->srcfd   = ops[i].srcfd;
        a->oflag   = ops[i].oflag;
        a->mode    = (uint32_t)ops[i].mode;
        if (pathlen > 0)
            memcpy(a + 1, ops[i].path, pathlen);
        p += len;
        h->nactions++;
    }
    h->bytes = (uint32_t)(p - (sp + sizeof *h));
    return (long)(p - sp);
}

/* One try of `path': 0 and the pid in *res, or an errno. */
static int
spawn_one(pid_t *res, const char *path, const struct uros_fd_handoff *blob,
          const unsigned char *sp, size_t spb, int flags, pid_t pgrp,
          char *const argv[], char *const envp[])
{
    proc_pid_t pid = 0;
    int r;

    r = __uros_spawn_ext(path, argv, envp, NULL, NULL, &pid, 0, blob, sp,
                         spb, (flags & POSIX_SPAWN_SETSID) != 0,
                         (flags & POSIX_SPAWN_SETPGROUP) != 0,
                         (proc_pid_t)pgrp);
    if (r != 0)
        return -r;
    if (res)
        *res = (pid_t)pid;
    return 0;
}

int
__uros_posix_spawnx(pid_t *res, const char *path, int search,
                    const struct __uros_spawn_op *ops, int nops, int flags,
                    pid_t pgrp, const sigset_t *mask, const sigset_t *def,
                    char *const argv[], char *const envp[])
{
    struct uros_fd_handoff *blob;
    unsigned char *sp;
    int src[UROS_FD_HANDOFF_MAX], nsrc = 0, r, eacces = 0;
    long spb;
    const char *dirs, *d, *e;
    char name[SPAWN_NAME_MAX];

    if (flags & (POSIX_SPAWN_SETSCHEDPARAM | POSIX_SPAWN_SETSCHEDULER))
        return ENOSYS;
    /* Off the stack: two pages' worth, and posix_spawn() is no leaf. */
    blob = malloc(sizeof *blob + UROS_SPAWN_HANDOFF_ROOM);
    if (blob == NULL)
        return ENOMEM;
    sp = (unsigned char *)(blob + 1);
    spb = spawn_section(sp, ops, nops, flags, mask, def, src, &nsrc);
    if (spb < 0) {
        free(blob);
        return (int)-spb;
    }
    (void)__uros_serialize_fds_lent(blob, src, nsrc);

    if (!search || strchr(path, '/') != NULL) {
        r = spawn_one(res, path, blob, sp, (size_t)spb, flags, pgrp, argv,
                      envp);
        free(blob);
        return r;
    }

    /*
     * posix_spawnp(): each directory of PATH in turn, as execvp() searches
     * it.  A name not there, or a directory that is none, is the next one's
     * to try; a refusal to run it is said once no other ran; anything else
     * ends the search.
     */
    dirs = getenv("PATH");
    if (dirs == NULL)
        dirs = SPAWN_DEFAULT_PATH;
    r = ENOENT;
    for (d = dirs; ; d = e + 1) {
        size_t dl, nl = strlen(path);

        e = strchr(d, ':');
        if (e == NULL)
            e = d + strlen(d);
        dl = (size_t)(e - d);
        if (dl + 1 + nl + 1 <= sizeof name) {
            memcpy(name, d, dl);
            name[dl] = '/';
            memcpy(name + dl + 1, path, nl + 1);
            r = spawn_one(res, dl ? name : path, blob, sp, (size_t)spb,
                          flags, pgrp, argv, envp);
            if (r == 0)
                break;
            if (r == EACCES)
                eacces = 1;
            else if (r != ENOENT && r != ENOTDIR)
                break;
        }
        if (*e == '\0')
            break;
    }
    free(blob);
    if (r == ENOENT && eacces)
        r = EACCES;
    return r;
}
