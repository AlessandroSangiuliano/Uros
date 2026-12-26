/*
 * libposix-uros — POSIX execve over exec_server (#254 / Phase 5).
 *
 * On Uros, POSIX execve("path", argv, envp) becomes:
 *   1. Serialise argv + envp into the NUL-separated blob format
 *      exec_server expects (exec_blob_t in exec_types.h).
 *   2. task_create() a child of this task, and RPC `exec_load` to
 *      exec_server: it loads the requested ELF into that task and
 *      gives back its first thread, suspended (#926).
 *   3. proc_register the new task with proc_server so SIGCHLD wires
 *      up correctly later.
 *   4. task_terminate(self) — the calling task vanishes, the new task
 *      keeps running, matching POSIX "replace current image" within
 *      one tolerable nuance (the task port name changes, where Linux
 *      keeps it stable).
 *
 * The Phase 5b fork+exec pattern will use this same primitive via
 * the `__uros_spawn` helper below, which is also what `posix_spawn`
 * eventually plugs into.  Until fork lands, calling execve from a
 * useful program is rare (you become the new image and die), so
 * the runtime smoke for Phase 5 lives in posix_wait.c — execve is
 * available as a syscall but not yet exercised end-to-end.
 *
 * Author: Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * License: MIT
 */

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <mach.h>
#include <mach/mach_port.h>
#include <mach/mach_traps.h>
#include <mach/mach_interface.h>
#include <mach_init.h>
#include <servers/netname.h>

#include "exec.h"
#include "exec_types.h"
#include "proc.h"
#include "proc_types.h"
#include "uros_fd_handoff.h"
#include "internal.h"       /* #927: __uros_process_port */

/* posix_exec_fds.c: serialise the surviving fd set into 'blob'. */
extern int __uros_serialize_fds(struct uros_fd_handoff *blob);
extern int __uros_waitpid(int pid, int *status, int options);
extern void __uros_sig_snapshot(uint64_t *mask, uint64_t *ignored);  /* #1169 */
extern int  __uros_sig_exec_begin(void);                            /* #1200 */
extern void __uros_sig_exec_failed(void);                           /* #1200 */
extern int __uros_pipe_spawn_token(unsigned int child, unsigned int child_pid,
                                   unsigned int port, unsigned int name,
                                   int write_end);                  /* #1165 */

extern mach_port_t  __uros_proc_port;
extern unsigned int __uros_my_pid;

/* Cached exec_server send right — looked up once.  MACH_PORT_NULL
 * means "not yet resolved" (lookup is lazy on first execve call). */
static mach_port_t __uros_exec_port = MACH_PORT_NULL;

/* Phase 5b (#255) hooks for posix_fork.c.  Keeps __uros_exec_port
 * file-static here while letting fork inherit the cached send right
 * into the child's IPC space. */
mach_port_t __uros_get_exec_port(void) { return __uros_exec_port; }
void        __uros_set_exec_port(mach_port_t p) { __uros_exec_port = p; }

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static kern_return_t
lookup_exec_server(mach_port_t *out)
{
    if (name_server_port == MACH_PORT_NULL)
        return KERN_INVALID_ARGUMENT;
    char host[80] = "";
    char serv[80] = "exec_server";
    return netname_look_up(name_server_port, host, serv, out);
}

/*
 * Serialise a NULL-terminated array of C strings into the
 * NUL-separated + double-NUL-terminated wire format.  Returns the
 * total byte count (including the trailing NUL).  buf may be NULL in
 * which case we just measure — caller passes a fitting buffer on the
 * second pass.  Stops early (returns -E2BIG) if the result exceeds
 * EXEC_BLOB_MAX, matching exec_server's limit.
 */
static long
serialise_blob(char *const *vec, char *buf, size_t buf_size)
{
    size_t total = 0;

    if (vec) {
        for (size_t i = 0; vec[i]; i++) {
            size_t n = strlen(vec[i]) + 1;
            if (total + n + 1 > EXEC_BLOB_MAX)
                return -E2BIG;
            if (buf) {
                if (total + n > buf_size)
                    return -E2BIG;
                memcpy(buf + total, vec[i], n);
            }
            total += n;
        }
    }
    /* Trailing empty string ("" + its NUL = single byte). */
    if (buf) {
        if (total >= buf_size)
            return -E2BIG;
        buf[total] = '\0';
    }
    total += 1;
    return (long)total;
}

/*
 * #1051: an execve ends every thread of the old image but the caller's.
 * Here they end with the old task, after its pid has gone to the new
 * image, and until then one of them could still ask proc_server things in
 * the pid's name: a wait asked again after the hand-off let its waits go,
 * whose report would go with the old task and take a child's exit from the
 * new image.  So they stop before the hand-off.  thread_suspend() answers
 * once the thread no longer runs, so a request one of them had sent is in
 * proc_server's queue ahead of the hand-off, and its wait is let go with
 * the others.  Nothing in this image runs them again: the task ends.
 */
static void
stop_other_threads(void)
{
    thread_act_array_t      list = NULL;
    mach_msg_type_number_t  n = 0, i;
    mach_port_t             self = mach_thread_self();

    if (task_threads(mach_task_self(), &list, &n) == KERN_SUCCESS) {
        for (i = 0; i < n; i++) {
            if (list[i] != self)
                (void)thread_suspend(list[i]);
            (void)mach_port_deallocate(mach_task_self(), list[i]);
        }
        (void)vm_deallocate(mach_task_self(), (vm_address_t)list,
                            n * sizeof(*list));
    }
    (void)mach_port_deallocate(mach_task_self(), self);
}

/* ------------------------------------------------------------------ */
/* Public: spawn (used by execve below + by Phase 5 smoke directly)    */
/* ------------------------------------------------------------------ */

/*
 * __uros_spawn — implementation primitive shared between execve()
 * and the Phase 5 smoke driver.  Loads `path` via exec_server and
 * registers the new task with proc_server, returning the assigned
 * pid + the task/thread send rights.  Returns 0 on success, negative
 * errno on failure.
 *
 * Out arguments may be NULL when the caller doesn't need them — for
 * an execve-style "replace and die" the caller only cares that the
 * spawn succeeded so it can task_terminate itself.
 */
/*
 * #1165: and what a posix_spawn() adds to it.  `fds', when not NULL, is the
 * child's descriptors, made by the caller (posix_spawn.c), in place of the
 * ones an execve hands over; `spawn' and `spawn_bytes', when not 0, the
 * second half of the handoff page (uros_fd_handoff.h); `setsid_child' and
 * `setpgid_child' a new session and a process group `pgrp' (0: the child's
 * own) for the child, asked of proc_server before its thread is resumed, in
 * that order, as musl's child asked them of itself.
 */
static pthread_mutex_t  handoff_lock = PTHREAD_MUTEX_INITIALIZER;

int
__uros_spawn_ext(const char *path,
                 char *const argv[],
                 char *const envp[],
                 mach_port_t *out_task,
                 mach_port_t *out_thread,
                 proc_pid_t *out_pid,
                 int replace_self,
                 const struct uros_fd_handoff *fds,
                 const void *spawn,
                 size_t spawn_bytes,
                 int setsid_child,
                 int setpgid_child,
                 proc_pid_t pgrp)
{
    kern_return_t kr;
    int rc;

    /* Resolve exec_server on first use. */
    if (__uros_exec_port == MACH_PORT_NULL) {
        kr = lookup_exec_server(&__uros_exec_port);
        if (kr != NETNAME_SUCCESS)
            return -ENOSYS;
    }

    /* Two-pass blob serialisation: measure, allocate on the stack,
     * then fill.  EXEC_BLOB_MAX = 4 KiB ceiling matches exec_server. */
    long argv_n = serialise_blob(argv, NULL, 0);
    long envp_n = serialise_blob(envp, NULL, 0);
    if (argv_n < 0) return (int)argv_n;
    if (envp_n < 0) return (int)envp_n;

    char argv_blob[EXEC_BLOB_MAX];
    char envp_blob[EXEC_BLOB_MAX];
    (void)serialise_blob(argv, argv_blob, sizeof argv_blob);
    (void)serialise_blob(envp, envp_blob, sizeof envp_blob);

    mach_port_t new_task = MACH_PORT_NULL;
    mach_port_t new_thread = MACH_PORT_NULL;

    /*
     * What the new image starts with blocked and ignored, for proc_server,
     * which has a signal that comes before it takes its own wait for it, or
     * drops it, as they say (#1200, #1201).
     */
    proc_sigset_t held = 0, ignored = 0;

    if (spawn_bytes >= sizeof(struct uros_spawn_handoff)) {
        const struct uros_spawn_handoff *h = spawn;

        if (h->flags & UROS_SPAWN_HAS_MASK)
            held = (proc_sigset_t)h->sigmask;
        ignored = (proc_sigset_t)h->ignored;
    }

    /*
     * #1165: the pipe ends a spawned child is handed, as their records name
     * them, for tokens of its own once it has a pid.
     */
    unsigned int spawn_pipe_port[UROS_FD_HANDOFF_MAX];
    unsigned int spawn_pipe_name[UROS_FD_HANDOFF_MAX];
    int          spawn_pipe_write[UROS_FD_HANDOFF_MAX];
    int          spawn_npipes = 0;

    /* MIG name_t / exec_path_t is char[1024]; size the local buffer
     * properly so -Wstringop-overflow is satisfied. */
    char path_buf[EXEC_PATH_MAX];
    size_t path_len = strlen(path);
    if (path_len >= sizeof path_buf)
        return -ENAMETOOLONG;
    memcpy(path_buf, path, path_len + 1);

    /*
     * #926: the child is made here, and is ours; exec_server is lent it to
     * load into and is handed nothing else of this task.  It used to be
     * handed this task's own port, to make the child with, and kept it.
     */
    kr = task_create(mach_task_self(), NULL, 0, FALSE, &new_task);
    if (kr != KERN_SUCCESS)
        return -EAGAIN;

    rc = EXEC_ERR_PARSE;
    /* #743: the new program's policy is derived from ours, so our
     * per-task port goes with the request (mach_cap_port, or null). */
    kr = exec_load(__uros_exec_port,
                   new_task,
                   mach_cap_port,
                   path_buf,
                   (vm_offset_t)argv_blob, (mach_msg_type_number_t)argv_n,
                   (vm_offset_t)envp_blob, (mach_msg_type_number_t)envp_n,
                   &new_thread, &rc);
    if (kr != KERN_SUCCESS || rc != EXEC_OK) {
        int err;

        if (kr != KERN_SUCCESS)
            err = -EIO;
        else
            switch (rc) {
            case EXEC_ERR_NOT_FOUND:           err = -ENOENT;  break;
            case EXEC_ERR_READ:                err = -EIO;     break;
            case EXEC_ERR_PARSE:               err = -ENOEXEC; break;
            case EXEC_ERR_NOT_STATIC:          err = -ENOEXEC; break;
            case EXEC_ERR_VM_SETUP:            err = -ENOMEM;  break;
            case EXEC_ERR_THREAD_CREATE:       err = -EAGAIN;  break;
            case EXEC_ERR_BAD_BLOB:            err = -EINVAL;  break;
            case EXEC_ERR_TOO_BIG:             err = -E2BIG;   break;
            case EXEC_ERR_PERMISSION:          err = -EACCES;  break;
            default:                           err = -EIO;     break;
            }
        /* A failed load can leave the child half made; it is ours to end. */
        (void)task_terminate(new_task);
        (void)mach_port_deallocate(mach_task_self(), new_task);
        return err;
    }

    /*
     * #262 step 3: hand the surviving (non-O_CLOEXEC) fds to the new
     * image, which exec_server returned SUSPENDED.  We plant a handoff
     * page at the fixed VA, insert each fs_server send right into the
     * new task's IPC space (under the same name the blob records), then
     * vm_write the blob.  The new task's __uros_absorb_inherited_fds
     * reads it before main.  Skip entirely when nothing is inheritable.
     */
    {
        /*
         * The page as it goes to the child: the descriptors' records, and a
         * posix_spawn()'s half after them (#1165), so that one vm_write() of
         * a whole page carries both.  Static, ~4 KiB, so under its lock: two
         * threads may spawn at once.
         */
        static union {
            struct uros_fd_handoff  blob;
            unsigned char           bytes[EXEC_FD_HANDOFF_SIZE];
        } page;
        struct uros_fd_handoff *const bp = &page.blob;
        int nfd;

        pthread_mutex_lock(&handoff_lock);
        memset(&page, 0, sizeof page);
        if (fds != NULL) {
            *bp = *fds;
            nfd = (int)bp->count;
        } else {
            nfd = __uros_serialize_fds(bp);
        }
        if (spawn_bytes > UROS_SPAWN_HANDOFF_ROOM)
            spawn_bytes = 0;        /* posix_spawn.c refused it before this */
        if (spawn_bytes > 0)
            memcpy(page.bytes + UROS_SPAWN_HANDOFF_OFFSET, spawn, spawn_bytes);
        if (nfd > 0 || spawn_bytes > 0) {
            vm_address_t hv = (vm_address_t)EXEC_FD_HANDOFF_VA;
            if (vm_allocate(new_task, &hv, EXEC_FD_HANDOFF_SIZE, FALSE)
                == KERN_SUCCESS) {
                int i, j;
                for (i = 0; i < nfd; i++) {
                    mach_port_t name = (mach_port_t)bp->recs[i].fs_port;
                    mach_port_t right = MACH_PORT_NULL;
                    mach_msg_type_name_t acq = 0;
                    int dup = 0;
                    for (j = 0; j < i; j++)
                        if (bp->recs[j].fs_port == bp->recs[i].fs_port) {
                            dup = 1; break;
                        }
                    if (dup)
                        continue;
                    if (mach_port_extract_right(mach_task_self(), name,
                            MACH_MSG_TYPE_COPY_SEND, &right, &acq)
                        == KERN_SUCCESS)
                        (void)mach_port_insert_right(new_task, name,
                                                     right, acq);
                }
                /*
                 * #904: a pipe end's token, under the name its record keeps
                 * in handle: the pipe's port went above, once a pipe, and
                 * its two ends' tokens differ.  A copy: this task's goes
                 * when it dies, and the new image's keeps the end held,
                 * for the same process.
                 *
                 * #1165: a posix_spawn()'s child is another process, which
                 * a copy of this task's token would not make a holder of
                 * the end: pipe_server counts holders by their tokens, and
                 * this task's close of its own copy, at once in a shell,
                 * would leave the end held by nobody.  The child gets a
                 * token of its own, as a fork child does, once it has a
                 * pid, below.
                 */
                for (i = 0; i < nfd; i++) {
                    mach_port_t name = (mach_port_t)bp->recs[i].handle;
                    mach_port_t right = MACH_PORT_NULL;
                    mach_msg_type_name_t acq = 0;
                    if (bp->recs[i].type != UROS_FD_HANDOFF_FIFO ||
                        bp->recs[i].same_as != 0 || name == MACH_PORT_NULL)
                        continue;
                    if (!replace_self) {
                        spawn_pipe_port[spawn_npipes] = bp->recs[i].fs_port;
                        spawn_pipe_name[spawn_npipes] = (unsigned int)name;
                        spawn_pipe_write[spawn_npipes] =
                            (bp->recs[i].flags &
                             UROS_FD_HANDOFF_PIPE_WRITE) != 0;
                        spawn_npipes++;
                        continue;
                    }
                    if (mach_port_extract_right(mach_task_self(), name,
                            MACH_MSG_TYPE_COPY_SEND, &right, &acq)
                        == KERN_SUCCESS)
                        (void)mach_port_insert_right(new_task, name,
                                                     right, acq);
                }
                (void)vm_write(new_task, (vm_address_t)EXEC_FD_HANDOFF_VA,
                               (vm_offset_t)page.bytes, sizeof page.bytes);
            }
        }
        pthread_mutex_unlock(&handoff_lock);
    }

    /* #1051: the old image's other threads stop before its pid is handed
     * off, as an execve ends them. */
    if (replace_self)
        stop_other_threads();

    /* Register the new task with proc_server BEFORE resuming it (#287).
     * The fresh image's libposix init self-registers with its own task
     * port; proc_register is idempotent by task port, so this exec-side
     * registration must win the race to seed the inherited pgrp + session
     * (otherwise the child self-registers as a new self-leader and loses
     * the controlling tty).  Failure here is non-fatal for SIGCHLD/waitpid
     * but would cost the session inheritance, so do it while the thread is
     * still suspended. */
    proc_pid_t new_pid = 0;
    int prc = PROC_ERR_INVAL;
    if (__uros_proc_port != MACH_PORT_NULL) {
        char cmd[128];
        size_t cl = path_len;
        for (size_t i = path_len; i > 0; i--) {
            if (path[i - 1] == '/') { cl = path_len - i; break; }
        }
        if (cl >= sizeof cmd) cl = sizeof cmd - 1;
        memcpy(cmd, path + path_len - cl, cl);
        cmd[cl] = '\0';
        /* #927: proc_server is handed the child's reduced port, not its
         * task port, which it would refuse. */
        mach_port_t proc_task = MACH_PORT_NULL;
        if (__uros_process_port(new_task, &proc_task) != KERN_SUCCESS)
            proc_task = MACH_PORT_NULL;
        if (replace_self) {
            /* execve (#287): the caller is about to suicide, so the new
             * task must inherit the caller's *exact* pid — the shell's
             * waitpid()/kill()/job-control all use the pid it got from
             * fork(), which must stay attached to the running program.
             * Hand off our pid to new_task instead of minting a new one. */
            if (MACH_PORT_VALID(proc_task))
                (void)proc_exec_handoff(__uros_proc_port, __uros_my_pid,
                                        proc_task, cmd, held, ignored, &prc);
            new_pid = __uros_my_pid;
        } else if (MACH_PORT_VALID(proc_task)) {
            (void)proc_register(__uros_proc_port, __uros_my_pid,
                                proc_task, cmd, held, ignored, &new_pid, &prc);
        }
        if (MACH_PORT_VALID(proc_task))
            (void)mach_port_deallocate(mach_task_self(), proc_task);
    }

    /*
     * #1165: a posix_spawn()'s session and group for its child, which has
     * not run, and its own token for each pipe end it was handed, asked of
     * pipe_server for its pid.  A child with no pid, one proc_server would
     * not move, or one pipe_server would give no token, is ended and reaped
     * here, and posix_spawn() answers why.
     */
    if (!replace_self &&
        (setsid_child || setpgid_child || fds != NULL || spawn_npipes > 0)) {
        int err = 0, r = PROC_ERR_INVAL, i;

        if (new_pid == 0 || prc != PROC_OK)
            err = -EAGAIN;
        if (err == 0 && setsid_child) {
            proc_pid_t sid = 0;

            (void)proc_setsid(__uros_proc_port, new_pid, &sid, &r);
            if (r != PROC_OK)
                err = -EPERM;
        }
        if (err == 0 && setpgid_child) {
            r = PROC_ERR_INVAL;
            (void)proc_setpgid(__uros_proc_port, new_pid, pgrp, &r);
            if (r != PROC_OK)
                err = r == PROC_ERR_NOT_FOUND ? -ESRCH : -EPERM;
        }
        for (i = 0; err == 0 && i < spawn_npipes; i++)
            err = __uros_pipe_spawn_token(new_task, (unsigned int)new_pid,
                                          spawn_pipe_port[i],
                                          spawn_pipe_name[i],
                                          spawn_pipe_write[i]);
        if (err != 0) {
            int st = 0;

            (void)task_terminate(new_task);
            (void)mach_port_deallocate(mach_task_self(), new_task);
            (void)mach_port_deallocate(mach_task_self(), new_thread);
            if (new_pid != 0)
                (void)__uros_waitpid((int)new_pid, &st, 0);
            return err;
        }
    }

    /* The initial thread came back suspended (#262 step 3) — start it now
     * that the fd handoff is in place and proc knows its identity. */
    (void)thread_resume(new_thread);

    if (out_task)   *out_task = new_task;
    else            (void)mach_port_deallocate(mach_task_self(), new_task);
    if (out_thread) *out_thread = new_thread;
    else            (void)mach_port_deallocate(mach_task_self(), new_thread);
    if (out_pid)    *out_pid = new_pid;

    return 0;
}

int
__uros_spawn(const char *path,
             char *const argv[],
             char *const envp[],
             mach_port_t *out_task,
             mach_port_t *out_thread,
             proc_pid_t *out_pid,
             int replace_self)
{
    return __uros_spawn_ext(path, argv, envp, out_task, out_thread, out_pid,
                            replace_self, NULL, NULL, 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* POSIX execve                                                       */
/* ------------------------------------------------------------------ */

/*
 * Replace the current task image with `path`.  On Uros this is a
 * "spawn + suicide" — see top-of-file rationale.  Successful return
 * never happens; failure returns a negative errno.
 */
int
__uros_execve(const char *path, char *const argv[], char *const envp[])
{
    /*
     * #1169: and the signal state an exec keeps -- the calling thread's mask,
     * and each signal ignored, ignored still; a caught one goes back to its
     * default, where the new image starts.  The spawn's half of the handoff
     * page carries them, with no actions (uros_fd_handoff.h), and the image
     * takes them before its main() as a posix_spawn()'s child does.  It
     * started from the defaults, every signal at SIG_DFL and nothing blocked.
     * The signals pending are not among them: they are the pid's, and wait
     * for the new image where they waited for this one, in proc_server, with
     * those that come until it takes them (#1200).
     */
    struct uros_spawn_handoff h;
    uint64_t mask, ignored;
    int signals_held = __uros_sig_exec_begin();

    __uros_sig_snapshot(&mask, &ignored);
    memset(&h, 0, sizeof h);
    h.magic   = UROS_SPAWN_HANDOFF_MAGIC;
    h.flags   = UROS_SPAWN_HAS_MASK;
    h.sigmask = mask;
    h.ignored = ignored;
    int r = __uros_spawn_ext(path, argv, envp, NULL, NULL, NULL,
                             1 /* replace_self: hand our pid to the new task */,
                             NULL, &h, sizeof h, 0, 0, 0);
    if (r != 0) {
        if (signals_held)
            __uros_sig_exec_failed();
        return r;
    }
    /* New task is alive — politely vanish.  task_terminate doesn't
     * return; the for(;;) is just to satisfy non-void return type. */
    (void)task_terminate(mach_task_self());
    for (;;) { /* unreachable */ }
    return -EIO;
}
