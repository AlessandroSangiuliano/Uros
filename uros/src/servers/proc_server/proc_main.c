/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * proc_main.c — main + Mach msg loop + MIG handlers + pid table for
 * proc_server v0.1.0 (#237).
 *
 * Single translation unit for v0.1.0; split when it crosses ~1k lines.
 *
 * What lives here:
 *   - pid_table: PROC_MAX_TASKS-slot fixed array, mutex-protected
 *   - DEAD_NAME notify subscription per registered task
 *   - subscribe_exit waiter slot per pid (single waiter v0.1.0)
 *   - MIG handlers proc_S_register / _subscribe_exit / _list
 *   - vfs.defs handlers (vfs_open / vfs_read / vfs_close /
 *                        vfs_fstat / vfs_stat) for /proc/N/stat
 *   - Multi-subsystem demux: proc + vfs + notify
 */

#include "proc_types.h"

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/bootstrap.h>
#include <mach/mach_port.h>
#include <mach/message.h>
#include <mach/notify.h>
#include <mach/mach_interface.h>
#include <mach/task_info.h>
#include <mach/host_reboot.h>
#include <mach/mach_host.h>    /* host_reboot user stub */
#include <mach/task_rights.h>  /* #927 */
#include <sa_mach.h>
#include <pthread.h>
#include <servers/netname.h>
#include <servers/netname_defs.h>
#include <libcap.h>            /* #716: the /proc mount's capability */
#include <vfs_types.h>
#include <char/char_module_abi.h>  /* CHAR_CTTY_RELEASE_MSGH_ID (#365) */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* MIG-generated headers — proc + vfs + notify. */
#include "proc_server.h"
#include "vfs_server.h"
#include "vfs.h"             /* fs_sync() client stub (#284 shutdown drain) */
#include "notify_server.h"

/* ------------------------------------------------------------------ */
/*  Globals from bootstrap_ports                                       */
/* ------------------------------------------------------------------ */

static mach_port_t      host_port;
static mach_port_t      device_port;
static mach_port_t      security_port;
static mach_port_t      root_ledger_wired;
static mach_port_t      root_ledger_paged;

static mach_port_t      proc_port;        /* proc.defs RPCs */
static mach_port_t      mount_port;       /* /proc fs.defs RPCs */
static mach_port_t      notify_port;      /* DEAD_NAME notifications */
static mach_port_t      port_set;         /* covers all three above */

/* ------------------------------------------------------------------ */
/*  pid_table                                                           */
/* ------------------------------------------------------------------ */

struct pid_entry {
    int             in_use;
    proc_pid_t      pid;
    proc_pid_t      ppid;            /* one that has not ended, or
                                        PROC_PID_INIT or _NONE (#1171) */
    proc_pid_t      pgrp_id;         /* POSIX process group (v0.3.0) */
    proc_pid_t      sid;             /* POSIX session id    (v0.3.0) */

    /* Controlling-tty / job control (v0.4.0 / #247).  Meaningful only on
     * a session-leader entry (pid == sid); other members reach them by
     * looking up their sid's leader.  ctty_port == MACH_PORT_NULL means
     * the session has no controlling terminal. */
    mach_port_t     ctty_port;       /* leader-only: send right to tty */
    proc_pid_t      fg_pgrp_id;      /* leader-only: foreground pgrp */

    /* Job-control stop state: set when proc_server suspends the task for
     * SIGSTOP, cleared on SIGCONT, so a continue can durably resume the
     * whole stopped process group (#247). */
    uint8_t         stopped;
    mach_port_t     task_port;       /* #927: the process's reduced port,
                                        never its task port (see
                                        is_a_full_task_port()) */
    char            cmdline[PROC_CMDLINE_MAX];
    uint8_t         state;           /* PROC_STATE_* */
    int32_t         exit_code;
    /* #580: the process said how it is ending (proc_set_exit_code), so a
     * signal that terminates it afterwards does not rewrite the answer.  A
     * separate flag because 0 is a code a process can declare. */
    uint8_t         exit_declared;

    /* #934: how the process ended, and what its parent's wait has still to
     * be told.  end_signal is the signal that ended it, 0 for an exit with
     * exit_code; exit_code keeps 128 + N for a signal too, for an image whose
     * waitpid reads it the old way.  A stop and a continue are reported
     * once, to a wait that asks WUNTRACED or WCONTINUED. */
    uint8_t         end_signal;
    uint8_t         stop_signal;     /* the signal it is stopped on */
    uint8_t         stop_unreported; /* a stop no wait has reported yet */
    uint8_t         cont_unreported; /* a continue no wait has reported yet */

    /* Single subscriber for v0.1.0; v0.x.0 widens to a list. */
    mach_port_t     exit_notify;     /* send-once right, MACH_PORT_NULL if none */

    /*
     * #1172, #1200, #1201: the signals sent to the process that nobody has
     * acted on yet, one bit each (PROC_SIGBIT()): a second of one that is
     * here is the first, as POSIX has it of a standard signal.  They wait
     * here until the program takes them (proc_S_take_signal()), and not in
     * messages on a port of the process's, which had to have room for them,
     * and which an execve() left behind with those that were on it.
     *
     * A program takes its own, all of them, once it has said so
     * (proc_S_set_signal_port()): sig_served.  Until then, as a new process
     * or a new image, a signal waits for it only if it is in sig_held, the
     * ones it blocks or catches; one in sig_ignored is dropped, and any other
     * has its default action as it comes.  sig_bell, a send-once right of the
     * program's, is told of the next signal, and is then gone until the
     * program gives another.
     */
    proc_sigset_t   sig_pending;
    proc_sigset_t   sig_held;
    proc_sigset_t   sig_ignored;
    uint8_t         sig_served;
    mach_port_t     sig_bell;
    proc_pid_t      sig_child;       /* whose end the pending SIGCHLD says */

    /* Cached resource accounting (v0.4.0 / #240) — refreshed on
     * proc_getrusage() and on /proc/N/stat reads.  Zombies keep the
     * last snapshot taken before task termination. */
    proc_rusage_t   last_rusage;

    /* Open-handle table for /proc/N/stat — one slot per pid_entry. */
    int             stat_handle_in_use;
    vfs_u64_t       stat_handle_id;
    vfs_u64_t       stat_offset;     /* read offset client-side mirror */
};

static struct pid_entry  pid_table[PROC_MAX_TASKS];
static proc_pid_t        next_pid = PROC_PID_INIT + 1;
static pthread_mutex_t   pid_lock = PTHREAD_MUTEX_INITIALIZER;
static vfs_u64_t         next_stat_handle = 1;

static struct pid_entry *
find_by_pid_locked(proc_pid_t pid)
{
    int i;
    for (i = 0; i < PROC_MAX_TASKS; i++)
        if (pid_table[i].in_use && pid_table[i].pid == pid)
            return &pid_table[i];
    return NULL;
}

static struct pid_entry *
find_by_task_locked(mach_port_t task)
{
    int i;
    for (i = 0; i < PROC_MAX_TASKS; i++)
        if (pid_table[i].in_use && pid_table[i].task_port == task)
            return &pid_table[i];
    return NULL;
}

/*
 * Find a session's leader entry — the in-use pid whose pid == sid (a
 * session id is the leader's pid by construction, see proc_setsid).
 * The controlling-tty state (#247) lives there.  Returns NULL if the
 * leader is gone (e.g. the session leader already exited).
 */
static struct pid_entry *
find_session_leader_locked(proc_pid_t sid)
{
    struct pid_entry *e;

    if (sid == 0)
        return NULL;
    e = find_by_pid_locked(sid);
    if (e && e->sid == sid)
        return e;
    return NULL;
}

/*
 * Send the one-shot exit notification to a subscriber.  Caller has
 * dropped the lock so we don't hold it across a mach_msg.  Consumes
 * the send-once right regardless of success.
 */
static void
fire_exit_notify(mach_port_t notify, proc_pid_t pid, int32_t exit_code)
{
    proc_exit_msg_t msg;

    if (notify == MACH_PORT_NULL)
        return;

    memset(&msg, 0, sizeof(msg));
    msg.head.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    msg.head.msgh_size        = sizeof(msg) - sizeof(mach_msg_trailer_t);
    msg.head.msgh_remote_port = notify;
    msg.head.msgh_local_port  = MACH_PORT_NULL;
    msg.head.msgh_id          = PROC_EXIT_MSGID;
    msg.exit_code             = exit_code;
    msg.pid                   = pid;

    (void)mach_msg(&msg.head, MACH_SEND_MSG,
                   sizeof(msg) - sizeof(mach_msg_trailer_t),
                   0, MACH_PORT_NULL,
                   MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

/* ------------------------------------------------------------------ */
/*  Waiting for children (#934)                                        */
/* ------------------------------------------------------------------ */

static void refresh_rusage_for_pid(proc_pid_t pid);

/*
 * A wait that found nothing to report keeps a send-once right here until a
 * matching child has something: proc_S_wait() stores it, wait_poke() sends
 * to it when a child changes.  Each waiting thread has a slot of its own,
 * so several threads of one process may wait at once.
 */
#define PROC_WAITERS_MAX	64

struct waiter {
    int         in_use;
    proc_pid_t  parent;
    int         which;          /* waitpid()'s pid argument */
    int         options;        /* PROC_WAIT_* */
    mach_port_t notify;         /* send-once right */
};

static struct waiter waiters[PROC_WAITERS_MAX];

enum wait_report { REPORT_NONE = 0, REPORT_EXIT, REPORT_STOP, REPORT_CONT };

/* Is `e' a child of `parent' that a wait for `which' asks about?  `pgrp' is
 * the parent's process group, for `which' 0.  The group of a negative
 * `which' is taken in unsigned arithmetic, so INT_MIN names no group
 * rather than overflowing.  Caller holds pid_lock. */
static int
wait_matches_locked(const struct pid_entry *e, proc_pid_t parent,
                    int which, proc_pid_t pgrp)
{
    if (!e->in_use || e->ppid != parent)
        return 0;
    if (which > 0)
        return e->pid == (proc_pid_t)which;
    if (which == -1)
        return 1;
    if (which == 0)
        return e->pgrp_id == pgrp;
    return e->pgrp_id == (proc_pid_t)(0u - (unsigned)which);
}

/* What `e' has for a wait with `options'.  Caller holds pid_lock. */
static enum wait_report
wait_report_locked(const struct pid_entry *e, int options)
{
    if (e->state == PROC_STATE_ZOMBIE)
        return (options & PROC_WAIT_EXITED) ? REPORT_EXIT : REPORT_NONE;
    if ((options & PROC_WAIT_UNTRACED) && e->stopped && e->stop_unreported)
        return REPORT_STOP;
    if ((options & PROC_WAIT_CONTINUED) && e->cont_unreported)
        return REPORT_CONT;
    return REPORT_NONE;
}

/* That report as a wait status, in Linux's encoding.  Caller holds
 * pid_lock. */
static int32_t
wait_status_locked(const struct pid_entry *e, enum wait_report r)
{
    if (r == REPORT_STOP)
        return ((int32_t)e->stop_signal << 8) | 0x7f;
    if (r == REPORT_CONT)
        return 0xffff;
    if (e->end_signal != 0)
        return e->end_signal & 0x7f;
    return (e->exit_code & 0xff) << 8;
}

/*
 * The report reached its waiter: an exit is reaped (the #378 reap), and a
 * stop or a continue is reported -- unless the wait asked PROC_WAIT_NOWAIT,
 * which leaves the child to be waited for again.  The right a reaped entry
 * held comes back in *notify, for the caller to give back with the lock
 * dropped.  Caller holds pid_lock.
 */
static void
wait_consume_locked(struct pid_entry *e, enum wait_report r, int options,
                    mach_port_t *notify)
{
    *notify = MACH_PORT_NULL;
    if (options & PROC_WAIT_NOWAIT)
        return;
    switch (r) {
    case REPORT_EXIT:
        *notify = e->exit_notify;
        memset(e, 0, sizeof(*e));
        break;
    case REPORT_STOP:
        e->stop_unreported = 0;
        break;
    case REPORT_CONT:
        e->cont_unreported = 0;
        break;
    default:
        break;
    }
}

/* Send a report to a waiter's send-once right.  KERN_SUCCESS once it is
 * queued; otherwise the waiter has gone, and the dead right is given back. */
static kern_return_t
send_wait_report(mach_port_t notify, proc_pid_t pid, int32_t status,
                 const proc_rusage_t *usage)
{
    proc_wait_msg_t msg;
    kern_return_t kr;

    memset(&msg, 0, sizeof(msg));
    msg.head.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    msg.head.msgh_size        = sizeof(msg) - sizeof(mach_msg_trailer_t);
    msg.head.msgh_remote_port = notify;
    msg.head.msgh_local_port  = MACH_PORT_NULL;
    msg.head.msgh_id          = PROC_WAIT_MSGID;
    msg.pid                   = pid;
    msg.status                = status;
    msg.usage                 = *usage;

    kr = mach_msg(&msg.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                  msg.head.msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
    if (kr != MACH_MSG_SUCCESS)
        (void)mach_port_deallocate(mach_task_self(), notify);
    return kr;
}

/*
 * Child `pid' has something new: offer it to its parent's waiters, one
 * after the other, until one has it.  A waiter whose right is dead -- its
 * thread gave up, or its process ended -- is let go, and the child stays
 * for the next one, or for a later wait.  A WNOWAIT report leaves the child
 * as it was, so the waiters after may have it too.
 */
static void
wait_poke(proc_pid_t pid)
{
    for (;;) {
        struct pid_entry *e, *p;
        struct waiter *w = NULL;
        enum wait_report r = REPORT_NONE;
        proc_pid_t parent, pgrp = 0;
        proc_rusage_t usage;
        mach_port_t notify, old_notify;
        int32_t status;
        int options, i;

        pthread_mutex_lock(&pid_lock);
        e = find_by_pid_locked(pid);
        if (e == NULL) {
            pthread_mutex_unlock(&pid_lock);
            return;
        }
        parent = e->ppid;
        p = find_by_pid_locked(parent);
        if (p != NULL)
            pgrp = p->pgrp_id;
        for (i = 0; i < PROC_WAITERS_MAX && w == NULL; i++) {
            if (!waiters[i].in_use || waiters[i].parent != parent)
                continue;
            if (!wait_matches_locked(e, parent, waiters[i].which, pgrp))
                continue;
            r = wait_report_locked(e, waiters[i].options);
            if (r != REPORT_NONE)
                w = &waiters[i];
        }
        if (w == NULL) {
            pthread_mutex_unlock(&pid_lock);
            return;
        }
        notify = w->notify;
        options = w->options;
        memset(w, 0, sizeof(*w));
        status = wait_status_locked(e, r);
        usage = e->last_rusage;
        pthread_mutex_unlock(&pid_lock);

        if (send_wait_report(notify, pid, status, &usage) != KERN_SUCCESS)
            continue;                   /* that waiter had gone */

        pthread_mutex_lock(&pid_lock);
        e = find_by_pid_locked(pid);
        old_notify = MACH_PORT_NULL;
        if (e != NULL)
            wait_consume_locked(e, r, options, &old_notify);
        pthread_mutex_unlock(&pid_lock);
        if (old_notify != MACH_PORT_NULL)
            (void)mach_port_deallocate(mach_task_self(), old_notify);
        if (!(options & PROC_WAIT_NOWAIT))
            return;
    }
}

/* A process that has ended waits for nothing more: its waiters go. */
static void
wait_drop_parent(proc_pid_t parent)
{
    mach_port_t gone[PROC_WAITERS_MAX];
    int n = 0, i;

    pthread_mutex_lock(&pid_lock);
    for (i = 0; i < PROC_WAITERS_MAX; i++)
        if (waiters[i].in_use && waiters[i].parent == parent) {
            gone[n++] = waiters[i].notify;
            memset(&waiters[i], 0, sizeof(waiters[i]));
        }
    pthread_mutex_unlock(&pid_lock);
    for (i = 0; i < n; i++)
        (void)mach_port_deallocate(mach_task_self(), gone[i]);
}

/*
 * Stop `pid' for `signo' as a stop signal's default action does, once: a
 * task already stopped is left as it is, as a second task_suspend() would
 * take a second SIGCONT to undo.  The stop is then unreported, for its
 * parent's WUNTRACED.  Returns PROC_OK or a PROC_ERR_*.
 */
static int
stop_task(proc_pid_t pid, int signo)
{
    struct pid_entry *e;
    mach_port_t task;
    kern_return_t kr;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e == NULL || e->state == PROC_STATE_ZOMBIE) {
        pthread_mutex_unlock(&pid_lock);
        return PROC_ERR_NOT_FOUND;
    }
    if (e->stopped) {
        pthread_mutex_unlock(&pid_lock);
        return PROC_OK;
    }
    task = e->task_port;
    pthread_mutex_unlock(&pid_lock);

    kr = task_suspend(task);
    if (kr != KERN_SUCCESS)
        return PROC_ERR_KERNEL;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e != NULL && e->task_port == task) {
        e->stopped = 1;
        e->sig_pending &= ~PROC_SIGBIT(PROC_SIGCONT);
        e->stop_signal = (uint8_t)signo;
        e->stop_unreported = 1;
        e->cont_unreported = 0;
    }
    pthread_mutex_unlock(&pid_lock);
    wait_poke(pid);
    return PROC_OK;
}

/* The stop signals that a process may catch or block. */
#define SIGS_STOP   (PROC_SIGBIT(PROC_SIGTSTP) | PROC_SIGBIT(PROC_SIGTTIN) | \
                     PROC_SIGBIT(PROC_SIGTTOU))

/* `e' is being resumed by SIGCONT: no longer stopped, and if it was, its
 * continue is unreported, for its parent's WCONTINUED.  Returns whether it
 * was stopped.  A stop signal that waits for it goes: the process would stop
 * again on one sent before its continue.  Caller holds pid_lock, and resumes
 * the task and calls wait_poke() with it dropped. */
static int
mark_continued_locked(struct pid_entry *e)
{
    if (!e->stopped)
        return 0;
    e->sig_pending &= ~SIGS_STOP;
    e->stopped = 0;
    e->stop_unreported = 0;
    e->cont_unreported = 1;
    return 1;
}

/* ------------------------------------------------------------------ */
/*  proc.defs MIG handlers                                              */
/* ------------------------------------------------------------------ */

/*
 * #927: this server holds no task port.  A process is registered by its
 * reduced port (<mach/task_rights.h>, URMACH_TASK_RIGHTS_PROCESS), which can
 * end, stop and resume it, read its counters and see it die, and nothing
 * else; a task port is its memory, its threads and its port rights as well.
 * So a full task port is refused, whatever a caller sends, and given back.
 *
 * The kernel is asked through the host, never through the port: sig_test
 * registers plain ports as processes, and a request sent to one of those
 * would wait for a reply that never comes.  A port that is no task port at
 * all is not refused here; only the full one is.
 */
static int
is_a_full_task_port(mach_port_t port)
{
    mach_port_t   host = mach_host_self();
    natural_t     rights = 0;
    kern_return_t kr;

    kr = urmach_task_port_rights(host, port, &rights);
    (void)mach_port_deallocate(mach_task_self(), host);
    return kr == KERN_SUCCESS && rights == URMACH_TASK_RIGHTS_FULL;
}

static void process_ended(proc_pid_t ended);
static void settle_signals(proc_pid_t pid);

/*
 * Ask the kernel to say when `task', the process `pid's, dies.  One that died
 * already ends its process at once: the pid is its parent's to wait for, as any
 * child's that was killed.  With no sync a task dead by now had the request
 * refused, and its pid stayed in the table as alive for good (#1199).  One that
 * died while the call waited to be served comes here as no name at all, and
 * there is nothing to ask of the kernel then.
 */
static void
watch_task(proc_pid_t pid, mach_port_t task)
{
    mach_port_t prev = MACH_PORT_NULL;
    kern_return_t kr;

    if (task == MACH_PORT_DEAD) {
        process_ended(pid);
        return;
    }
    kr = mach_port_request_notification(mach_task_self(), task,
                                        MACH_NOTIFY_DEAD_NAME, TRUE,
                                        notify_port,
                                        MACH_MSG_TYPE_MAKE_SEND_ONCE,
                                        &prev);
    if (prev != MACH_PORT_NULL)
        (void)mach_port_deallocate(mach_task_self(), prev);
    if (kr != KERN_SUCCESS) {
        printf("proc: dead-name request kr=%d (pid=%u)\n", kr, pid);
        /* Not fatal — pid stays alive in the table, just no automatic
         * zombie marking: the kernel had no memory for the request. */
    }
}

kern_return_t
proc_S_register(
    mach_port_t                 server_port,
    proc_pid_t                  parent_pid,
    mach_port_t                 task_port,
    proc_cmdline_t              cmdline,
    proc_sigset_t               held,
    proc_sigset_t               ignored,
    proc_pid_t                  *new_pid,
    int                         *result)
{
    int i;
    struct pid_entry *e = NULL;
    proc_pid_t pid;

    (void)server_port;

    if (task_port == MACH_PORT_NULL) {      /* no task's: nobody's pid */
        *new_pid = 0;
        *result  = PROC_ERR_INVAL;
        return KERN_SUCCESS;
    }
    if (is_a_full_task_port(task_port)) {
        (void)mach_port_deallocate(mach_task_self(), task_port);
        *new_pid = 0;
        *result  = PROC_ERR_FULL_TASK;
        return KERN_SUCCESS;
    }

    pthread_mutex_lock(&pid_lock);

    /* #287: idempotent registration by task port.  execve on Uros is
     * "spawn + suicide": the exec path already registered the new task
     * (inheriting the parent's pgrp + session) before the fresh image
     * runs.  When that image's libposix init then self-registers with
     * its own task port, return the identity the exec path already
     * minted instead of allocating a new self-leader pid — otherwise the
     * exec'd child lands in a brand-new session (sid = its own pid) and
     * loses the controlling tty / job-control context (its /dev/tty
     * lookup fails and stdout silently falls back to the mach_print
     * console, racing the shell's own output).  Mach coalesces send
     * rights to the same port, so the self-register's task_port name
     * matches the stored one.  What waits for it is its maker's word too, or
     * the exec's (#1201): the image knows of no signal yet. */
    for (i = 0; i < PROC_MAX_TASKS; i++) {
        if (pid_table[i].in_use && pid_table[i].task_port == task_port) {
            proc_pid_t existing = pid_table[i].pid;
            pthread_mutex_unlock(&pid_lock);
            /* Drop the extra uref MIG just handed us; the existing entry
             * already holds its own reference to the same port. */
            (void)mach_port_deallocate(mach_task_self(), task_port);
            *new_pid = existing;
            *result  = PROC_OK;
            return KERN_SUCCESS;
        }
    }

    for (i = 0; i < PROC_MAX_TASKS; i++) {
        if (!pid_table[i].in_use) {
            e = &pid_table[i];
            break;
        }
    }
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        *new_pid = 0;
        *result  = PROC_ERR_NO_SLOT;
        return KERN_SUCCESS;
    }

    pid = next_pid++;
    e->in_use     = 1;
    e->pid        = pid;
    /* POSIX fork inherits pgrp + session from parent (v0.3.0).  If
     * the parent isn't tracked (parent_pid == 0 or unknown), the new
     * pid is a self-leader: pgrp = sid = pid. */
    {
        struct pid_entry *parent_entry = (parent_pid != PROC_PID_NONE)
            ? find_by_pid_locked(parent_pid) : NULL;
        if (parent_entry) {
            e->pgrp_id = parent_entry->pgrp_id;
            e->sid     = parent_entry->sid;
        } else {
            e->pgrp_id = pid;
            e->sid     = pid;
        }
        /* #1171: killed as it asked for this, a parent can have ended by now,
         * and it had its children adopted then. */
        if (parent_pid != PROC_PID_NONE &&
            (parent_entry == NULL ||
             parent_entry->state == PROC_STATE_ZOMBIE))
            parent_pid = PROC_PID_INIT;
    }
    e->ppid       = parent_pid;
    /* Tasks that have died all have the one name here, MACH_PORT_DEAD, which
     * is none of theirs: kept, it gave the next of them this pid (#1199). */
    e->task_port  = MACH_PORT_VALID(task_port) ? task_port : MACH_PORT_NULL;
    e->state      = PROC_STATE_RUNNING;
    e->exit_code  = 0;
    e->exit_declared = 0;
    e->exit_notify = MACH_PORT_NULL;
    e->sig_pending = 0;
    e->sig_held    = held;
    e->sig_ignored = ignored;
    e->sig_served  = 0;
    e->sig_bell    = MACH_PORT_NULL;
    memset(&e->last_rusage, 0, sizeof(e->last_rusage));
    e->stat_handle_in_use = 0;
    (void)strncpy(e->cmdline, cmdline, sizeof(e->cmdline) - 1);
    e->cmdline[sizeof(e->cmdline) - 1] = '\0';
    pthread_mutex_unlock(&pid_lock);

    /* Told when the task is destroyed, which marks the pid a zombie and
     * fires its notifications. */
    watch_task(pid, task_port);

    /*
     * #1058: a registration is not said.  A line for each was 292 of the
     * some 5500 lines of the kernel's log in a boot of entry 14, and that
     * log's ring overran (#1048).  Who is registered is asked of
     * proc_list() or /proc/N/stat; a failure, as the dead-name request's
     * above, is still said.  The line also read e->cmdline with pid_lock
     * dropped.
     */

    *new_pid = pid;
    *result  = PROC_OK;
    return KERN_SUCCESS;
}

/*
 * #287: reassign an existing pid to a freshly-spawned task so execve
 * preserves the caller's pid (POSIX in-place-exec semantics emulated on
 * the "spawn + suicide" model).  Swap the entry's task_port to new_task,
 * re-arm the dead-name watch on it, refresh the cmdline, and keep
 * pid/ppid/pgrp/sid.  The caller's old task then suicides; its dead-name
 * no longer matches any entry (we dropped our ref) and is ignored.
 */
kern_return_t
proc_S_exec_handoff(
    mach_port_t                 server_port,
    proc_pid_t                  old_pid,
    mach_port_t                 new_task,
    proc_cmdline_t              cmdline,
    proc_sigset_t               held,
    proc_sigset_t               ignored,
    int                         *result)
{
    struct pid_entry *e;
    mach_port_t old_port = MACH_PORT_NULL;
    mach_port_t old_bell = MACH_PORT_NULL;
    int stopped;

    (void)server_port;

    if (new_task == MACH_PORT_NULL) {       /* as proc_S_register() */
        *result = PROC_ERR_INVAL;
        return KERN_SUCCESS;
    }
    if (is_a_full_task_port(new_task)) {          /* #927 */
        (void)mach_port_deallocate(mach_task_self(), new_task);
        *result = PROC_ERR_FULL_TASK;
        return KERN_SUCCESS;
    }

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(old_pid);
    /*
     * #1200: the process may have ended since its execve asked, or been told
     * to: the kill was here first.  Nobody is left to start the new image,
     * which would have the pid as a process that never runs and never ends,
     * its parent waiting, when kill() has said that it is done.  It ends with
     * its process.  A program that has no pid asks for one too, and goes on
     * without.
     */
    if (e == NULL || e->state == PROC_STATE_ZOMBIE || e->exit_declared) {
        pthread_mutex_unlock(&pid_lock);
        if (old_pid != PROC_PID_NONE)
            (void)task_terminate(new_task);
        (void)mach_port_deallocate(mach_task_self(), new_task);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    stopped       = e->stopped;
    old_port      = e->task_port;
    e->task_port  = MACH_PORT_VALID(new_task) ? new_task : MACH_PORT_NULL;
    e->state      = PROC_STATE_RUNNING;
    /*
     * POSIX: execve resets every caught signal to its default disposition,
     * because the handlers live in the image being replaced, and keeps the
     * ones ignored, the calling thread's mask and the signals pending.  The
     * old image, whose port the bell rings on, takes no more of them (#398):
     * each that it did not act on is here still, and waits for the new one if
     * that starts with it blocked (#1200).  Any other is acted on below, as
     * the new image, which has yet to run, would act on it.
     */
    old_bell       = e->sig_bell;
    e->sig_bell    = MACH_PORT_NULL;
    e->sig_served  = 0;
    e->sig_held    = held;
    e->sig_ignored = ignored;
    (void)strncpy(e->cmdline, cmdline, sizeof(e->cmdline) - 1);
    e->cmdline[sizeof(e->cmdline) - 1] = '\0';
    pthread_mutex_unlock(&pid_lock);

    if (old_bell != MACH_PORT_NULL)
        (void)mach_port_deallocate(mach_task_self(), old_bell);

    /*
     * #1051: the waits standing for this pid are the old image's, for the
     * new one has not run yet -- posix_exec.c resumes it once this answers,
     * and has stopped the old image's other threads before asking.  Their
     * rights are alive until the old task dies: a child's report sent to
     * one of them was queued, the child reaped, and the report went with
     * the old task, so the new image's wait never found the child --
     * musl_test's [40], about once in a merge test.  They go now, as a
     * process's waits go when it ends.
     */
    wait_drop_parent(old_pid);

    /* Watch the new task for death so waitpid still reaps old_pid. */
    watch_task(old_pid, new_task);

    /*
     * #1200: a stop that was here first has the old task suspended, and it is
     * the pid that is stopped: its continue resumes the task that the pid
     * names by then, the new one.  So that takes the stop over, before the old
     * one, which is to start it, goes on.
     */
    if (stopped) {
        (void)task_suspend(new_task);
        (void)task_resume(old_port);
    }

    /* Drop our ref to the old (about-to-suicide) task port.  Its pending
     * dead-name notification, when it fires, won't match any entry. */
    if (old_port != MACH_PORT_NULL && old_port != new_task)
        (void)mach_port_deallocate(mach_task_self(), old_port);

    settle_signals(old_pid);

    /*
     * #1058: nor a hand-off.  proc_list() says the pid's new cmdline; the
     * line read it here with pid_lock dropped.
     */

    *result = PROC_OK;
    return KERN_SUCCESS;
}

kern_return_t
proc_S_subscribe_exit(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    mach_port_t                 notify,
    int                         *result)
{
    struct pid_entry *e;
    int fire_now = 0;
    int32_t code = 0;

    (void)server_port;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        if (notify != MACH_PORT_NULL)
            (void)mach_port_deallocate(mach_task_self(), notify);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    if (e->state == PROC_STATE_ZOMBIE) {
        fire_now = 1;
        code = e->exit_code;
        /*
         * #378: the caller is reaping this zombie now, so release its
         * pid-table slot — otherwise the fixed-size table (PROC_MAX_TASKS)
         * leaks one entry per process ever run.  The rights it held went as
         * the process ended (process_ended()).  memset clears in_use so the
         * allocator reuses it.
         */
        memset(e, 0, sizeof(*e));
    } else {
        /* Replace any previous waiter (v0.1.0 single-slot). */
        if (e->exit_notify != MACH_PORT_NULL) {
            mach_port_t old = e->exit_notify;
            e->exit_notify = MACH_PORT_NULL;
            pthread_mutex_unlock(&pid_lock);
            (void)mach_port_deallocate(mach_task_self(), old);
            pthread_mutex_lock(&pid_lock);
            e = find_by_pid_locked(pid);
            if (!e) {
                pthread_mutex_unlock(&pid_lock);
                if (notify != MACH_PORT_NULL)
                    (void)mach_port_deallocate(mach_task_self(),
                                               notify);
                *result = PROC_ERR_NOT_FOUND;
                return KERN_SUCCESS;
            }
        }
        e->exit_notify = notify;
    }
    pthread_mutex_unlock(&pid_lock);

    if (fire_now)
        fire_exit_notify(notify, pid, code);

    *result = PROC_OK;
    return KERN_SUCCESS;
}

/*
 * proc_reap_zombie(parent_pid) — non-blocking any-child reap (#389).
 *
 * Backs POSIX waitpid(-1, st, WNOHANG): find one zombie child of
 * parent_pid, release its slot (the same #378 reap subscribe_exit does
 * on an already-zombie pid) and hand back its pid + exit code.  Without
 * this a shell can never sweep its background jobs, and every "cmd &"
 * ever spawned holds a pid-table slot forever (the 256 wall the kill x
 * fork storm hit at iteration ~254).
 */
kern_return_t
proc_S_reap_zombie(
    mach_port_t   server_port,
    proc_pid_t    parent_pid,
    proc_pid_t   *pid_out,
    int          *exit_code_out,
    int          *result)
{
    int i, children = 0;

    (void)server_port;

    *pid_out       = 0;
    *exit_code_out = 0;

    pthread_mutex_lock(&pid_lock);
    for (i = 0; i < PROC_MAX_TASKS; i++) {
        struct pid_entry *e = &pid_table[i];
        mach_port_t reaped_notify;

        if (!e->in_use || e->ppid != parent_pid)
            continue;
        children++;
        if (e->state != PROC_STATE_ZOMBIE)
            continue;

        *pid_out       = e->pid;
        *exit_code_out = e->exit_code;
        /* #378-style reap: its rights went as the process ended, all but a
         * stale exit_notify, defensively — freed below the lock. */
        reaped_notify  = e->exit_notify;
        memset(e, 0, sizeof(*e));
        pthread_mutex_unlock(&pid_lock);

        if (reaped_notify != MACH_PORT_NULL)
            (void)mach_port_deallocate(mach_task_self(), reaped_notify);
        *result = PROC_OK;
        return KERN_SUCCESS;
    }
    pthread_mutex_unlock(&pid_lock);

    *result = children ? PROC_ERR_NOT_FOUND : PROC_ERR_NO_CHILD;
    return KERN_SUCCESS;
}

/*
 * proc_wait() (#934): every form of POSIX's wait, see proc.defs.  A child
 * that has something to report is reported in the reply; with nothing and
 * no WNOHANG, `notify' is kept in a waiter slot, and wait_poke() sends the
 * first matching report to it.
 */
kern_return_t
proc_S_wait(
    mach_port_t   server_port,
    proc_pid_t    parent_pid,
    int           which,
    int           options,
    mach_port_t   notify,
    proc_pid_t   *pid_out,
    int          *status_out,
    proc_rusage_t *usage_out,
    int          *result)
{
    const int known = PROC_WAIT_NOHANG | PROC_WAIT_UNTRACED |
                      PROC_WAIT_EXITED | PROC_WAIT_CONTINUED |
                      PROC_WAIT_NOWAIT;
    const int asks = PROC_WAIT_EXITED | PROC_WAIT_UNTRACED |
                     PROC_WAIT_CONTINUED;
    struct pid_entry *p, *e, *found = NULL;
    enum wait_report r = REPORT_NONE;
    mach_port_t old_notify = MACH_PORT_NULL;
    proc_pid_t pgrp = 0;
    int children = 0, i;

    (void)server_port;
    *pid_out = 0;
    *status_out = 0;
    memset(usage_out, 0, sizeof(*usage_out));

    if ((options & ~known) != 0 || (options & asks) == 0) {
        *result = PROC_ERR_INVAL;
    } else {
        pthread_mutex_lock(&pid_lock);
        p = find_by_pid_locked(parent_pid);
        if (p != NULL)
            pgrp = p->pgrp_id;
        for (i = 0; i < PROC_MAX_TASKS && found == NULL; i++) {
            e = &pid_table[i];
            if (!wait_matches_locked(e, parent_pid, which, pgrp))
                continue;
            children++;
            r = wait_report_locked(e, options);
            if (r != REPORT_NONE)
                found = e;
        }
        if (found != NULL) {
            *pid_out = found->pid;
            *status_out = wait_status_locked(found, r);
            *usage_out = found->last_rusage;
            wait_consume_locked(found, r, options, &old_notify);
            *result = PROC_OK;
        } else if (children == 0) {
            *result = PROC_ERR_NO_CHILD;
        } else if (options & PROC_WAIT_NOHANG) {
            *result = PROC_ERR_NOT_FOUND;
        } else if (notify == MACH_PORT_NULL) {
            *result = PROC_ERR_INVAL;   /* would wait, and nowhere to say */
        } else {
            *result = PROC_ERR_NO_SLOT;
            for (i = 0; i < PROC_WAITERS_MAX; i++) {
                if (waiters[i].in_use)
                    continue;
                waiters[i].in_use = 1;
                waiters[i].parent = parent_pid;
                waiters[i].which = which;
                waiters[i].options = options;
                waiters[i].notify = notify;
                notify = MACH_PORT_NULL;        /* kept */
                *result = PROC_WAIT_QUEUED;
                break;
            }
        }
        pthread_mutex_unlock(&pid_lock);
    }

    if (notify != MACH_PORT_NULL)
        (void)mach_port_deallocate(mach_task_self(), notify);
    if (old_notify != MACH_PORT_NULL)
        (void)mach_port_deallocate(mach_task_self(), old_notify);
    return KERN_SUCCESS;
}

/*
 * proc_stop() (#934): a stop signal's default action, asked by the
 * stopping program's own signal thread, which knows what it has left at
 * SIG_DFL.  SIGSTOP is accepted as well, the same stop.
 */
kern_return_t
proc_S_stop(
    mach_port_t   server_port,
    proc_pid_t    pid,
    int           signo,
    int          *result)
{
    (void)server_port;
    if (signo != PROC_SIGSTOP && signo != PROC_SIGTSTP &&
        signo != PROC_SIGTTIN && signo != PROC_SIGTTOU) {
        *result = PROC_ERR_BAD_SIGNO;
        return KERN_SUCCESS;
    }
    *result = stop_task(pid, signo);
    return KERN_SUCCESS;
}

kern_return_t
proc_S_list(
    mach_port_t                 server_port,
    pointer_t                   *entries,
    mach_msg_type_number_t      *entriesCnt,
    unsigned                    *count,
    int                         *result)
{
    proc_entry_t *out;
    vm_size_t alloc_sz;
    unsigned n = 0;
    int i;
    kern_return_t kr;
    vm_address_t buf = 0;

    (void)server_port;

    /* Worst case: all slots populated. */
    alloc_sz = sizeof(proc_entry_t) * PROC_MAX_TASKS;
    kr = vm_allocate(mach_task_self(), &buf, alloc_sz, TRUE);
    if (kr != KERN_SUCCESS) {
        *entries    = (pointer_t)0;
        *entriesCnt = 0;
        *count      = 0;
        *result     = PROC_ERR_KERNEL;
        return KERN_SUCCESS;
    }
    out = (proc_entry_t *)buf;

    pthread_mutex_lock(&pid_lock);
    for (i = 0; i < PROC_MAX_TASKS && n < PROC_MAX_TASKS; i++) {
        if (!pid_table[i].in_use)
            continue;
        out[n].pid       = pid_table[i].pid;
        out[n].ppid      = pid_table[i].ppid;
        out[n].state     = pid_table[i].state;
        out[n].exit_code = pid_table[i].exit_code;
        memset(out[n]._pad, 0, sizeof(out[n]._pad));
        (void)strncpy(out[n].cmdline, pid_table[i].cmdline,
                      sizeof(out[n].cmdline) - 1);
        out[n].cmdline[sizeof(out[n].cmdline) - 1] = '\0';
        n++;
    }
    pthread_mutex_unlock(&pid_lock);

    *entries    = (pointer_t)buf;
    *entriesCnt = (mach_msg_type_number_t)(sizeof(proc_entry_t) * n);
    *count      = n;
    *result     = PROC_OK;
    return KERN_SUCCESS;
}

/* ------------------------------------------------------------------ */
/*  Signal delivery (v0.2.0 / #238)                                     */
/* ------------------------------------------------------------------ */

/*
 * Tell a program, by the send-once right that it gave, that a signal waits for
 * it.  A message to such a right is queued whatever its port holds, so this
 * never waits (#1172).  A signal was a message of its own on the port, by a
 * send right: once the port was full this server's one thread waited for room
 * on it, and every fork, kill and wait in the system with it, for a process
 * that was stopped and could take nothing.
 */
static kern_return_t
send_bell(mach_port_t bell)
{
    proc_signal_msg_t msg;

    memset(&msg, 0, sizeof(msg));
    msg.head.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    msg.head.msgh_size        = sizeof(msg) - sizeof(mach_msg_trailer_t);
    msg.head.msgh_remote_port = bell;
    msg.head.msgh_local_port  = MACH_PORT_NULL;
    msg.head.msgh_id          = PROC_SIGNAL_MSGID;

    return mach_msg(&msg.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                    msg.head.msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

static int
signo_valid(int signo)
{
    return signo > 0 && signo < PROC_NSIG;
}

/* Signal `signo' ends the process of `e': the first end recorded stands.
 * Caller holds pid_lock. */
static void
record_signal_end_locked(struct pid_entry *e, int signo)
{
    if (e->exit_declared)
        return;
    e->exit_code = 128 + signo;
    e->end_signal = (uint8_t)signo;         /* #934: a death, not an exit */
    e->exit_declared = 1;
}

/*
 * Terminate `task' because signal `signo' ended it, and say so where waitpid
 * will read it (#580).
 *
 * 🔴 THE ONLY PLACE proc_server ENDS A TASK FOR A SIGNAL.  An exit_code of
 * 128 + N is libposix's "killed by signal N" (encode_status, posix_wait.c).
 * For SIGKILL, and for a default action carried out here because the program
 * takes no signals of its own, the task writes nothing -- it is being
 * terminated, not exiting -- and every caller of task_terminate() below used
 * to leave the code at 0.  waitpid then said "exited normally with 0" about a
 * process that was killed.  A program that takes its own ends its own task,
 * and the signal is recorded as it takes it (proc_S_take_signal(), #1172).
 *
 * ⚠️ The first terminal event wins, as on Linux: a process that already
 * declared its code is exiting, and a kill that lands during its exit does
 * not rewrite how it ended.
 */
static kern_return_t
terminate_for_signal(proc_pid_t pid, int signo, mach_port_t task)
{
    struct pid_entry *e;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e != NULL && e->task_port == task)
        record_signal_end_locked(e, signo);
    pthread_mutex_unlock(&pid_lock);
    /* #934: its usage while it can still be asked, for wait4()'s rusage. */
    refresh_rusage_for_pid(pid);
    return task_terminate(task);
}

/*
 * Carry out a signal's default disposition on the target's task port, for
 * a pid whose program takes no signals of its own, or not yet.  POSIX
 * still has the default action take effect, and proc_server takes it here,
 * as it does for the uncatchable SIGKILL and SIGSTOP (#398), which never come
 * here.  Returns the PROC_* result code.
 *
 * #953: the default is proc_sig_default()'s, libposix-uros's answer for a
 * program that has a signal thread too.  The list that was here ended the
 * process for SIGURG and SIGWINCH, whose default is to ignore them.
 */
static int
apply_default_disposition(proc_pid_t pid, int signo, mach_port_t task)
{
    kern_return_t kr;

    if (task == MACH_PORT_NULL)
        return PROC_ERR_KERNEL;

    switch (proc_sig_default(signo)) {
    case PROC_SIG_DFL_TERM:
        kr = terminate_for_signal(pid, signo, task);
        return (kr == KERN_SUCCESS) ? PROC_OK : PROC_ERR_KERNEL;
    case PROC_SIG_DFL_STOP:
        /* Once, marked, and reported to the parent's WUNTRACED (#934). */
        return stop_task(pid, signo);
    case PROC_SIG_DFL_IGN:
    default:
        return PROC_OK;                 /* delivered to a process that ignores it */
    }
}

/*
 * The signals pending for a process whose program takes none, or not yet, that
 * do not wait for it: each is dropped or has its default action, the lowest
 * number first, until one ends the process (#1200).
 */
static void
settle_signals(proc_pid_t pid)
{
    for (;;) {
        struct pid_entry *e;
        proc_sigset_t due = 0;
        mach_port_t task = MACH_PORT_NULL;
        int signo = 0, ignored = 0;

        pthread_mutex_lock(&pid_lock);
        e = find_by_pid_locked(pid);
        if (e != NULL && e->state != PROC_STATE_ZOMBIE && !e->sig_served &&
            !e->exit_declared)
            due = e->sig_pending & ~e->sig_held;
        if (due != 0) {
            signo = __builtin_ctz(due) + 1;
            e->sig_pending &= ~PROC_SIGBIT(signo);
            ignored = (e->sig_ignored & PROC_SIGBIT(signo)) != 0;
            task = e->task_port;
        }
        pthread_mutex_unlock(&pid_lock);
        if (signo == 0)
            return;
        if (!ignored)
            (void)apply_default_disposition(pid, signo, task);
    }
}

/*
 * Tell `pid's program, which `task' runs, of a signal by `bell', which left
 * its entry.  A program whose port is gone takes no signals any more, and
 * proc_server acts on them from here on (#398).  A bell that the kernel had no
 * memory to ring now is good for the next signal, which will find this one
 * waiting too.  An image that has taken the pid since has a bell of its own.
 */
static void
ring_for(proc_pid_t pid, mach_port_t task, mach_port_t bell)
{
    kern_return_t kr = send_bell(bell);
    struct pid_entry *e;
    int gone = 0;

    if (kr == MACH_MSG_SUCCESS)
        return;
    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e != NULL && e->task_port != task)
        e = NULL;
    if (e != NULL && kr == MACH_SEND_INVALID_DEST) {
        e->sig_served = 0;
        e->sig_held = 0;
        gone = 1;
    } else if (e != NULL && e->sig_bell == MACH_PORT_NULL) {
        e->sig_bell = bell;
        bell = MACH_PORT_NULL;
    }
    pthread_mutex_unlock(&pid_lock);
    if (bell != MACH_PORT_NULL)
        (void)mach_port_deallocate(mach_task_self(), bell);
    if (gone)
        settle_signals(pid);
}

/*
 * Signal `signo', one that a process may catch, is sent to `pid'; for a
 * SIGCHLD, `child' is the one that ended.  It waits for the process's program
 * if that takes its own signals, or if it is one that waits until it does
 * (sig_held); if not, it is dropped, or has its default action here.  Returns
 * PROC_OK or a PROC_ERR_*.
 */
static int
signal_process(proc_pid_t pid, int signo, proc_pid_t child)
{
    const proc_sigset_t bit = PROC_SIGBIT(signo);
    mach_port_t task, bell = MACH_PORT_NULL;
    struct pid_entry *e;
    int ignored;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e == NULL || e->state == PROC_STATE_ZOMBIE) {
        pthread_mutex_unlock(&pid_lock);
        return PROC_ERR_NOT_FOUND;
    }
    task = e->task_port;
    /* POSIX: a stop signal and a SIGCONT each discard the other. */
    if (bit & SIGS_STOP)
        e->sig_pending &= ~PROC_SIGBIT(PROC_SIGCONT);
    else if (signo == PROC_SIGCONT)
        e->sig_pending &= ~SIGS_STOP;
    if (!e->sig_served && !(e->sig_held & bit)) {
        ignored = (e->sig_ignored & bit) != 0;
        pthread_mutex_unlock(&pid_lock);
        return ignored ? PROC_OK : apply_default_disposition(pid, signo, task);
    }
    if (!(e->sig_pending & bit)) {
        e->sig_pending |= bit;
        if (signo == PROC_SIGCHLD)
            e->sig_child = child;
        bell = e->sig_bell;
        e->sig_bell = MACH_PORT_NULL;
    }
    pthread_mutex_unlock(&pid_lock);
    if (bell != MACH_PORT_NULL)
        ring_for(pid, task, bell);
    return PROC_OK;
}

/* proc.defs: from here on the program takes its own signals, or none. */
kern_return_t
proc_S_set_signal_port(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    mach_port_t                 signal_port,
    int                         *result)
{
    struct pid_entry *e;
    mach_port_t task, old = MACH_PORT_NULL;
    int served = MACH_PORT_VALID(signal_port);

    (void)server_port;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e == NULL || e->state == PROC_STATE_ZOMBIE) {
        pthread_mutex_unlock(&pid_lock);
        if (served)
            (void)mach_port_deallocate(mach_task_self(), signal_port);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    task = e->task_port;
    old = e->sig_bell;
    e->sig_bell = MACH_PORT_NULL;
    e->sig_served = served;
    if (!served)
        e->sig_held = 0;
    if (served && e->sig_pending == 0) {
        e->sig_bell = signal_port;
        signal_port = MACH_PORT_NULL;
    }
    pthread_mutex_unlock(&pid_lock);

    if (old != MACH_PORT_NULL)
        (void)mach_port_deallocate(mach_task_self(), old);
    if (!served)
        settle_signals(pid);
    else if (signal_port != MACH_PORT_NULL)
        ring_for(pid, task, signal_port);

    *result = PROC_OK;
    return KERN_SUCCESS;
}

/*
 * proc.defs: the next signal pending for `pid' that some thread of its program
 * has unblocked.  One that is not caught is acted on here, and the next one
 * looked for, until one is the program's to run a handler for, or stops the
 * process, or ends it.
 */
kern_return_t
proc_S_take_signal(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    proc_sigset_t               ready,
    proc_sigset_t               caught,
    proc_sigset_t               ignored,
    mach_port_t                 bell,
    int                         *signo,
    proc_pid_t                  *child,
    proc_sigset_t               *pending,
    int                         *result)
{
    struct pid_entry *e;
    mach_port_t old = MACH_PORT_NULL;
    proc_sigset_t now;
    int stop = 0;

    (void)server_port;
    *signo   = 0;
    *child   = PROC_PID_NONE;
    *pending = 0;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e == NULL || e->state == PROC_STATE_ZOMBIE) {
        pthread_mutex_unlock(&pid_lock);
        if (MACH_PORT_VALID(bell))
            (void)mach_port_deallocate(mach_task_self(), bell);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    if (MACH_PORT_VALID(bell)) {
        old = e->sig_bell;
        e->sig_bell = bell;
    }
    *result = PROC_OK;
    while (*signo == 0 && stop == 0 && *result == PROC_OK &&
           (now = e->sig_pending & ready) != 0) {
        int s = __builtin_ctz(now) + 1;

        e->sig_pending &= ~PROC_SIGBIT(s);
        if (caught & PROC_SIGBIT(s)) {
            *signo = s;
            if (s == PROC_SIGCHLD)
                *child = e->sig_child;
        } else if (!(ignored & PROC_SIGBIT(s))) {
            switch (proc_sig_default(s)) {
            case PROC_SIG_DFL_TERM:
                record_signal_end_locked(e, s);
                *result = PROC_SIGNAL_ENDS;
                break;
            case PROC_SIG_DFL_STOP:
                stop = s;
                break;
            default:        /* PROC_SIG_DFL_IGN */
                break;
            }
        }
    }
    *pending = e->sig_pending;
    pthread_mutex_unlock(&pid_lock);

    if (old != MACH_PORT_NULL)
        (void)mach_port_deallocate(mach_task_self(), old);
    if (*result == PROC_SIGNAL_ENDS)    /* #934: while it can be asked */
        refresh_rusage_for_pid(pid);
    /* The caller's thread stops with its task, and has this answer when the
     * task is continued. */
    if (stop != 0)
        (void)stop_task(pid, stop);
    return KERN_SUCCESS;
}

kern_return_t
proc_S_kill(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    int                         signo,
    int                         *result)
{
    struct pid_entry *e;
    mach_port_t task = MACH_PORT_NULL;
    kern_return_t kr;

    (void)server_port;

    if (signo != 0 && !signo_valid(signo)) {
        *result = PROC_ERR_BAD_SIGNO;
        return KERN_SUCCESS;
    }

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    /*
     * The null signal sends nothing and asks whether the process is there,
     * and one that has ended and not been waited for still is: its pid is
     * not free yet, and kill() in POSIX says so (#496).
     */
    if (e && signo == 0) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_OK;
        return KERN_SUCCESS;
    }
    if (!e || e->state == PROC_STATE_ZOMBIE) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    /*
     * SIGCONT is special: durably continue the whole stopped process
     * group (#247), not just wake the one target.  Snapshot the tasks
     * proc_server itself suspended (stopped flag) under the lock, clear
     * the flag, then task_resume outside the lock.  And the target, which
     * goes on whatever it does with the signal, has it as any other: a
     * handler of its own runs, and it is ignored by default.
     */
    if (signo == PROC_SIGCONT) {
        mach_port_t cont_tasks[PROC_MAX_TASKS];
        proc_pid_t  cont_pids[PROC_MAX_TASKS];
        unsigned n_cont = 0, j;
        proc_pid_t grp = e->pgrp_id;
        int k;

        for (k = 0; k < PROC_MAX_TASKS; k++) {
            if (pid_table[k].in_use &&
                pid_table[k].state != PROC_STATE_ZOMBIE &&
                pid_table[k].pgrp_id == grp &&
                mark_continued_locked(&pid_table[k])) {
                cont_tasks[n_cont] = pid_table[k].task_port;
                cont_pids[n_cont++] = pid_table[k].pid;
            }
        }
        pthread_mutex_unlock(&pid_lock);

        for (j = 0; j < n_cont; j++) {
            (void)task_resume(cont_tasks[j]);
            wait_poke(cont_pids[j]);    /* #934: for a WCONTINUED */
        }
        *result = signal_process(pid, signo, PROC_PID_NONE);
        return KERN_SUCCESS;
    }

    task = e->task_port;
    pthread_mutex_unlock(&pid_lock);

    switch (signo) {
    case PROC_SIGKILL:
        kr = terminate_for_signal(pid, signo, task);
        *result = (kr == KERN_SUCCESS) ? PROC_OK : PROC_ERR_KERNEL;
        return KERN_SUCCESS;
    case PROC_SIGSTOP:
        /* Once, marked, and reported to the parent's WUNTRACED (#934). */
        *result = stop_task(pid, signo);
        return KERN_SUCCESS;
    default:
        *result = signal_process(pid, signo, PROC_PID_NONE);
        return KERN_SUCCESS;
    }
}

/* ------------------------------------------------------------------ */
/*  POSIX session + process group (v0.3.0 / #239)                      */
/* ------------------------------------------------------------------ */

/*
 * setsid: caller's pid becomes leader of a new session and a new
 * process group, both numerically equal to the pid.  POSIX forbids
 * this if the caller is already a pgrp leader (would create a
 * collision with the existing pgrp_id == pid).
 */
kern_return_t
proc_S_setsid(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    proc_pid_t                  *new_sid,
    int                         *result)
{
    struct pid_entry *e;
    int i, is_leader = 0;

    (void)server_port;
    *new_sid = 0;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    /* POSIX: setsid() fails with EPERM if the calling pid is already
     * a pgrp leader, i.e. some entry (including itself) already has
     * pgrp_id == pid. */
    for (i = 0; i < PROC_MAX_TASKS; i++) {
        if (pid_table[i].in_use && pid_table[i].pgrp_id == pid) {
            is_leader = 1;
            break;
        }
    }
    if (is_leader) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_PERM;
        return KERN_SUCCESS;
    }
    e->sid     = pid;
    e->pgrp_id = pid;
    /* A new session starts with no controlling terminal (#247): this is
     * what makes the fork()+setsid() daemonize idiom detach from the
     * tty.  The leader claims one explicitly via proc_set_ctty. */
    e->ctty_port  = MACH_PORT_NULL;
    e->fg_pgrp_id = 0;
    pthread_mutex_unlock(&pid_lock);

    *new_sid = pid;
    *result  = PROC_OK;
    return KERN_SUCCESS;
}

/*
 * setpgid(pid, pgrp): move pid into pgrp.  pgrp == 0 means "use pid"
 * (POSIX: create a new pgrp with id == pid).  The target pgrp, if it
 * already exists, must be in the same session as pid.
 */
kern_return_t
proc_S_setpgid(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    proc_pid_t                  pgrp,
    int                         *result)
{
    struct pid_entry *e;
    int i;
    proc_pid_t target_pgrp;
    int pgrp_exists = 0;
    proc_pid_t pgrp_sid = 0;

    (void)server_port;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    target_pgrp = (pgrp == 0) ? pid : pgrp;

    /* If target_pgrp already labels another running pid, snapshot
     * that pid's session so we can enforce the same-session rule. */
    for (i = 0; i < PROC_MAX_TASKS; i++) {
        if (pid_table[i].in_use &&
            pid_table[i].pgrp_id == target_pgrp) {
            pgrp_exists = 1;
            pgrp_sid    = pid_table[i].sid;
            break;
        }
    }
    if (pgrp_exists && pgrp_sid != e->sid) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_DIFF_SESS;
        return KERN_SUCCESS;
    }
    e->pgrp_id = target_pgrp;
    pthread_mutex_unlock(&pid_lock);

    *result = PROC_OK;
    return KERN_SUCCESS;
}

kern_return_t
proc_S_getsid(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    proc_pid_t                  *sid,
    int                         *result)
{
    struct pid_entry *e;
    (void)server_port;
    *sid = 0;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e)
        *sid = e->sid;
    pthread_mutex_unlock(&pid_lock);

    *result = e ? PROC_OK : PROC_ERR_NOT_FOUND;
    return KERN_SUCCESS;
}

kern_return_t
proc_S_getpgid(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    proc_pid_t                  *pgrp,
    int                         *result)
{
    struct pid_entry *e;
    (void)server_port;
    *pgrp = 0;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e)
        *pgrp = e->pgrp_id;
    pthread_mutex_unlock(&pid_lock);

    *result = e ? PROC_OK : PROC_ERR_NOT_FOUND;
    return KERN_SUCCESS;
}

kern_return_t
proc_S_getppid(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    proc_pid_t                  *ppid,
    int                         *result)
{
    struct pid_entry *e;
    (void)server_port;
    *ppid = 0;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e)
        *ppid = e->ppid;
    pthread_mutex_unlock(&pid_lock);

    *result = e ? PROC_OK : PROC_ERR_NOT_FOUND;
    return KERN_SUCCESS;
}

/*
 * Send signo to every process of a group, as proc_kill() sends it to one: one
 * that has ended has no more to be told.  The members are listed under the
 * lock, and each is sent its signal with the lock dropped.
 */
kern_return_t
proc_S_killpg(
    mach_port_t                 server_port,
    proc_pid_t                  pgrp,
    int                         signo,
    unsigned                    *n_sent,
    int                         *result)
{
    struct {
        mach_port_t task;
        proc_pid_t  pid;
    } member[PROC_MAX_TASKS];
    unsigned n = 0, sent = 0, i;

    (void)server_port;
    *n_sent = 0;

    if (signo != 0 && !signo_valid(signo)) {
        *result = PROC_ERR_BAD_SIGNO;
        return KERN_SUCCESS;
    }
    if (signo == 0) {           /* as proc_kill: is there such a group? */
        *result = PROC_ERR_NOT_FOUND;
        pthread_mutex_lock(&pid_lock);
        for (i = 0; i < PROC_MAX_TASKS; i++)
            if (pid_table[i].in_use && pid_table[i].pgrp_id == pgrp)
                *result = PROC_OK;
        pthread_mutex_unlock(&pid_lock);
        return KERN_SUCCESS;
    }

    pthread_mutex_lock(&pid_lock);
    for (i = 0; i < PROC_MAX_TASKS; i++) {
        if (!pid_table[i].in_use) continue;
        if (pid_table[i].state == PROC_STATE_ZOMBIE) continue;
        if (pid_table[i].pgrp_id != pgrp) continue;
        member[n].task = pid_table[i].task_port;
        member[n].pid  = pid_table[i].pid;
        n++;
    }
    pthread_mutex_unlock(&pid_lock);

    for (i = 0; i < n; i++) {
        int rc;

        switch (signo) {
        case PROC_SIGKILL:
            rc = terminate_for_signal(member[i].pid, signo, member[i].task)
                 == KERN_SUCCESS ? PROC_OK : PROC_ERR_KERNEL;
            break;
        /*
         * #934: as proc_kill() does, which a group's members took no part
         * in: a stop marked, once, and reported, and a continue only for
         * what is marked stopped.  It suspended and resumed bare, so a
         * kill(pid, SIGCONT), which resumes what is marked, left a group
         * stopped here as it was.
         */
        case PROC_SIGSTOP:
            rc = stop_task(member[i].pid, signo);
            break;
        case PROC_SIGCONT: {
            struct pid_entry *e;
            int was;

            pthread_mutex_lock(&pid_lock);
            e = find_by_pid_locked(member[i].pid);
            was = e != NULL && e->task_port == member[i].task &&
                  mark_continued_locked(e);
            pthread_mutex_unlock(&pid_lock);
            if (was) {
                (void)task_resume(member[i].task);
                wait_poke(member[i].pid);
            }
            rc = signal_process(member[i].pid, signo, PROC_PID_NONE);
            break;
        }
        default:
            rc = signal_process(member[i].pid, signo, PROC_PID_NONE);
            break;
        }
        if (rc == PROC_OK)
            sent++;
    }

    *n_sent = sent;
    *result = (sent > 0) ? PROC_OK : PROC_ERR_NOT_FOUND;
    return KERN_SUCCESS;
}

/* ------------------------------------------------------------------ */
/*  Controlling terminal / job control (v0.4.0 / #247)                  */
/* ------------------------------------------------------------------ */

/*
 * proc_set_ctty(sid, tty_port): the session leader claims tty_port as
 * the session's controlling terminal.  POSIX allows this only when the
 * session has no controlling tty yet; the foreground process group is
 * initialised to the leader's own pgrp.  Consumes the passed send right.
 */
kern_return_t
proc_S_set_ctty(
    mach_port_t                 server_port,
    proc_pid_t                  sid,
    mach_port_t                 tty_port,
    int                         *result)
{
    struct pid_entry *e;

    (void)server_port;

    pthread_mutex_lock(&pid_lock);
    e = find_session_leader_locked(sid);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        if (tty_port != MACH_PORT_NULL)
            (void)mach_port_deallocate(mach_task_self(), tty_port);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    if (e->ctty_port != MACH_PORT_NULL) {
        pthread_mutex_unlock(&pid_lock);
        if (tty_port != MACH_PORT_NULL)
            (void)mach_port_deallocate(mach_task_self(), tty_port);
        *result = PROC_ERR_PERM;        /* session already has a ctty */
        return KERN_SUCCESS;
    }
    e->ctty_port  = tty_port;
    e->fg_pgrp_id = e->pgrp_id;         /* leader's pgrp is foreground */
    pthread_mutex_unlock(&pid_lock);

    *result = PROC_OK;
    return KERN_SUCCESS;
}

/*
 * Tell the tty owner (char_server) that a session's controlling terminal
 * has been released, so it can drop the stale binding and free the VT for
 * a fresh shell (#365).  proc_server holds the send right to the tty port
 * (handed over at tty_acquire_ctty), so it is the one that knows the exact
 * moment the ctty goes away — on explicit clear or on leader death.
 * One-way, best-effort: a dead port just means char_server is gone too.
 */
static void
notify_ctty_release(mach_port_t ctty, proc_pid_t sid)
{
    char_ctty_release_msg_t m;

    if (ctty == MACH_PORT_NULL)
        return;
    memset(&m, 0, sizeof m);
    m.head.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    m.head.msgh_size        = sizeof m;
    m.head.msgh_remote_port = ctty;
    m.head.msgh_local_port  = MACH_PORT_NULL;
    m.head.msgh_id          = CHAR_CTTY_RELEASE_MSGH_ID;
    m.sid                   = (int32_t)sid;
    (void)mach_msg(&m.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m,
                   0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

/*
 * proc_clear_ctty(sid): release the session's controlling terminal.
 * Idempotent — clearing a session that has none simply succeeds.
 */
kern_return_t
proc_S_clear_ctty(
    mach_port_t                 server_port,
    proc_pid_t                  sid,
    int                         *result)
{
    struct pid_entry *e;
    mach_port_t old = MACH_PORT_NULL;

    (void)server_port;

    pthread_mutex_lock(&pid_lock);
    e = find_session_leader_locked(sid);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    old           = e->ctty_port;
    e->ctty_port  = MACH_PORT_NULL;
    e->fg_pgrp_id = 0;
    pthread_mutex_unlock(&pid_lock);

    if (old != MACH_PORT_NULL) {
        notify_ctty_release(old, sid);
        (void)mach_port_deallocate(mach_task_self(), old);
    }

    *result = PROC_OK;
    return KERN_SUCCESS;
}

/*
 * proc_tcsetpgrp(sid, pgrp): set the foreground process group of the
 * session's controlling tty.  PROC_ERR_NO_CTTY if the session has none.
 */
kern_return_t
proc_S_tcsetpgrp(
    mach_port_t                 server_port,
    proc_pid_t                  sid,
    proc_pid_t                  pgrp,
    int                         *result)
{
    struct pid_entry *e;

    (void)server_port;

    pthread_mutex_lock(&pid_lock);
    e = find_session_leader_locked(sid);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    if (e->ctty_port == MACH_PORT_NULL) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_NO_CTTY;
        return KERN_SUCCESS;
    }
    e->fg_pgrp_id = pgrp;
    pthread_mutex_unlock(&pid_lock);

    *result = PROC_OK;
    return KERN_SUCCESS;
}

/*
 * proc_tcgetpgrp(sid): read the foreground process group.
 * PROC_ERR_NO_CTTY if the session has no controlling tty.
 */
kern_return_t
proc_S_tcgetpgrp(
    mach_port_t                 server_port,
    proc_pid_t                  sid,
    proc_pid_t                  *pgrp,
    int                         *result)
{
    struct pid_entry *e;

    (void)server_port;
    *pgrp = 0;

    pthread_mutex_lock(&pid_lock);
    e = find_session_leader_locked(sid);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_NOT_FOUND;
        return KERN_SUCCESS;
    }
    if (e->ctty_port == MACH_PORT_NULL) {
        pthread_mutex_unlock(&pid_lock);
        *result = PROC_ERR_NO_CTTY;
        return KERN_SUCCESS;
    }
    *pgrp = e->fg_pgrp_id;
    pthread_mutex_unlock(&pid_lock);

    *result = PROC_OK;
    return KERN_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* proc_S_shutdown — bring the system down via host_reboot (#281).    */
/* ------------------------------------------------------------------ */

/* SIGTERM grace window before we escalate to task_terminate (#284). */
#define PROC_DRAIN_GRACE_US     800000      /* 0.8 s */

/*
 * #284 phase 1 — SIGTERM sweep.  Send PROC_SIGTERM to every userland
 * app, give them a short grace window to flush and exit, then SIGKILL
 * (task_terminate) anything still alive.  We target only pids that take
 * their own signals: those are the userland apps (ush and its children).
 * The core servers — ext_server, name_server, block_device, char — set
 * no signal port, so the sweep never touches them, which is exactly what
 * we want: ext_server must stay alive for the fs sync in phase 2.
 */
static void
proc_drain_sigterm_sweep(void)
{
    proc_pid_t term[PROC_MAX_TASKS];
    unsigned n_term = 0, n_kill = 0, i;
    int k;

    pthread_mutex_lock(&pid_lock);
    for (k = 0; k < PROC_MAX_TASKS; k++) {
        struct pid_entry *e = &pid_table[k];
        if (e->in_use && e->state != PROC_STATE_ZOMBIE && e->sig_served)
            term[n_term++] = e->pid;
    }
    pthread_mutex_unlock(&pid_lock);

    if (n_term == 0)
        return;

    printf("proc: shutdown — SIGTERM to %u task(s)\n", n_term);
    for (i = 0; i < n_term; i++)
        (void)signal_process(term[i], PROC_SIGTERM, PROC_PID_NONE);

    usleep(PROC_DRAIN_GRACE_US);

    /*
     * #379: count whoever ignored SIGTERM, but do NOT task_terminate()
     * them here.  On SMP, terminating a task whose thread is still active
     * on another CPU can hang task_terminate() intermittently, wedging the
     * whole shutdown before the fs sync + host_reboot below (the log then
     * stops dead at this line).  We don't need to force-kill them: the
     * host_reboot in phase 3 resets the machine and wipes them, and the fs
     * sync (phase 2) needs only the fs servers — which own no signal port
     * and are never in this sweep.  A survivor that ignored SIGTERM loses
     * its unflushed buffers whether we kill it or reset it, so integrity is
     * unchanged.  Leaving them alone keeps shutdown bounded — the original
     * intent of the force-kill, minus the hang.
     */
    pthread_mutex_lock(&pid_lock);
    for (i = 0; i < n_term; i++) {
        struct pid_entry *e = find_by_pid_locked(term[i]);
        if (e && e->state != PROC_STATE_ZOMBIE)
            n_kill++;
    }
    pthread_mutex_unlock(&pid_lock);

    if (n_kill)
        printf("proc: shutdown — %u task(s) unresponsive to SIGTERM; "
               "leaving them for host_reboot (#379)\n", n_kill);
}

/*
 * #284 phase 2 — flush every mounted filesystem.  Walk the mount
 * registry (netname_list_mounts), then fs_sync each mount's fs_port.
 * fs_sync is fs-wide ("flush all dirty cached state to the device") and
 * a no-op on read-only servers, so this is safe for every mount.  We
 * skip our own /proc mount — it is virtual and an RPC to ourselves from
 * this server thread would deadlock.  Failures are logged, never fatal.
 */
static void
proc_drain_fs_sync(void)
{
    netname_path_t prefixes;
    int count = 0;
    kern_return_t kr;
    char *line;

    kr = netname_list_mounts(name_server_port, prefixes, &count);
    if (kr != NETNAME_SUCCESS) {
        printf("proc: shutdown — list_mounts failed kr=%d (skip sync)\n", kr);
        return;
    }
    printf("proc: shutdown — syncing %d mount(s)\n", count);

    /* prefixes is a newline-separated list; walk it in place. */
    line = prefixes;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';

        if (*line && strcmp(line, PROC_MOUNT_PATH) != 0) {
            mach_port_t fs_port = MACH_PORT_NULL;
            netname_name_t matched;

            kr = netname_look_up_mount(name_server_port, line,
                                       &fs_port, matched);
            if (kr == NETNAME_SUCCESS && fs_port != MACH_PORT_NULL) {
                kern_return_t sk = fs_unmount(fs_port);
                printf("proc: shutdown — unmount %s %s\n", line,
                       (sk == KERN_SUCCESS) ? "ok" : "FAILED");
                (void)mach_port_deallocate(mach_task_self(), fs_port);
            }
        }

        line = nl ? nl + 1 : NULL;
    }
}

/*
 * Graceful drain (#284) then host_reboot.  The drain SIGTERMs userland
 * apps (grace + SIGKILL fallback) and fs_syncs every mount so no dirty
 * page is lost across the reset.  On success host_reboot does not return:
 * it halts/resets the machine before the reply marshalls, so any reply
 * the caller sees is a failure.
 */
kern_return_t
proc_S_shutdown(
    mach_port_t                 server_port,
    int                         mode,
    int                         *result)
{
    int options;
    kern_return_t kr;

    (void)server_port;

    switch (mode) {
    case PROC_SHUTDOWN_HALT:
        options = HOST_REBOOT_HALT;
        printf("proc: shutdown — halt (draining first)\n");
        break;
    case PROC_SHUTDOWN_REBOOT:
        options = 0;
        printf("proc: shutdown — reboot (draining first)\n");
        break;
    default:
        *result = PROC_ERR_INVAL;
        return KERN_SUCCESS;
    }

    proc_drain_sigterm_sweep();
    proc_drain_fs_sync();

    printf("proc: shutdown — host_reboot(0x%x)\n", options);
    kr = host_reboot(host_port, options);
    /* host_reboot does not return on success.  Report failure if it
     * somehow does. */
    *result = (kr == KERN_SUCCESS) ? PROC_OK : PROC_ERR_KERNEL;
    return KERN_SUCCESS;
}

/* ------------------------------------------------------------------ */
/*  Resource accounting (v0.4.0 / #240)                                */
/* ------------------------------------------------------------------ */

/*
 * Query the kernel for the rusage of `task_port` and fill `out`.
 * Combines TASK_BASIC_INFO (times + sizes + suspend count) with
 * TASK_EVENTS_INFO (faults + Mach msg counters).  BASIC carries the
 * load-bearing fields; EVENTS is best-effort (the kernel can return
 * KERN_FAILURE for it without breaking the snapshot), so we only
 * propagate failure when BASIC itself fails.
 */
static kern_return_t
query_kernel_rusage(mach_port_t task_port, proc_rusage_t *out)
{
    task_basic_info_data_t  basic;
    task_events_info_data_t events;
    mach_msg_type_number_t  cnt;
    kern_return_t           kr_basic, kr_events;

    memset(out, 0, sizeof(*out));

    cnt = TASK_BASIC_INFO_COUNT;
    kr_basic = task_info(task_port, TASK_BASIC_INFO,
                         (task_info_t)&basic, &cnt);
    if (kr_basic != KERN_SUCCESS)
        return kr_basic;

    /*
     * #934: TASK_BASIC_INFO's times are those of the task's threads that
     * have ended, task->total_*_time; the threads still running are in
     * TASK_THREAD_TIMES_INFO.  Read alone, a running process with one thread
     * spent no time, and neither did one read as it exits, with its thread
     * still there: wait4()'s rusage and getrusage() both want the sum.
     */
    {
        task_thread_times_info_data_t live;
        mach_msg_type_number_t lcnt = TASK_THREAD_TIMES_INFO_COUNT;

        if (task_info(task_port, TASK_THREAD_TIMES_INFO,
                      (task_info_t)&live, &lcnt) == KERN_SUCCESS) {
            time_value_add(&basic.user_time, &live.user_time);
            time_value_add(&basic.system_time, &live.system_time);
        }
    }
    out->utime_sec   = (uint32_t)basic.user_time.seconds;
    out->utime_usec  = (uint32_t)basic.user_time.microseconds;
    out->stime_sec   = (uint32_t)basic.system_time.seconds;
    out->stime_usec  = (uint32_t)basic.system_time.microseconds;
    out->virtual_kb  = (uint32_t)(basic.virtual_size  / 1024);
    out->maxrss_kb   = (uint32_t)(basic.resident_size / 1024);

    cnt = TASK_EVENTS_INFO_COUNT;
    kr_events = task_info(task_port, TASK_EVENTS_INFO,
                          (task_info_t)&events, &cnt);
    if (kr_events == KERN_SUCCESS) {
        /* Linux ru_minflt = zero_fill + COW (no I/O); ru_majflt = pageins. */
        out->minflt = (uint32_t)(events.zero_fills + events.cow_faults);
        out->majflt = (uint32_t)events.pageins;
        out->msgsnd = (uint32_t)events.messages_sent;
        out->msgrcv = (uint32_t)events.messages_received;
    }
    /* EVENTS failure leaves those fields at zero — still a valid
     * snapshot of times + memory sizes from BASIC. */
    return KERN_SUCCESS;
}

/*
 * Refresh the cached rusage for `pid` from the kernel.  Zombies
 * skip the refresh (the kernel task is gone) but the cached
 * snapshot remains valid.  Returns KERN_SUCCESS even when we
 * couldn't refresh — callers fall back to whatever's in the cache.
 */
static void
refresh_rusage_for_pid(proc_pid_t pid)
{
    struct pid_entry *e;
    mach_port_t task = MACH_PORT_NULL;
    int is_zombie = 0;
    proc_rusage_t fresh;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e) {
        task = e->task_port;
        is_zombie = (e->state == PROC_STATE_ZOMBIE);
    }
    pthread_mutex_unlock(&pid_lock);

    if (!e || is_zombie || task == MACH_PORT_NULL)
        return;

    if (query_kernel_rusage(task, &fresh) != KERN_SUCCESS)
        return;

    pthread_mutex_lock(&pid_lock);
    /* Re-find: the slot is never recycled in v0.x.0, so the pointer
     * stays valid, but the state may have flipped to ZOMBIE while we
     * were unlocked.  In that case the kernel rusage we just got is
     * still the most recent snapshot, so commit it anyway. */
    e = find_by_pid_locked(pid);
    if (e)
        e->last_rusage = fresh;
    pthread_mutex_unlock(&pid_lock);
}

kern_return_t
proc_S_getrusage(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    proc_rusage_t               *usage,
    int                         *result)
{
    struct pid_entry *e;

    (void)server_port;
    memset(usage, 0, sizeof(*usage));

    /* Best-effort refresh from the kernel before snapshotting the
     * cache — keeps the returned values as close to "now" as a
     * single RPC can manage. */
    refresh_rusage_for_pid(pid);

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e)
        *usage = e->last_rusage;
    pthread_mutex_unlock(&pid_lock);

    *result = e ? PROC_OK : PROC_ERR_NOT_FOUND;
    return KERN_SUCCESS;
}

/*
 * proc_set_exit_code(pid, code) — Phase 5b (#255) hook for the
 * libposix-uros SYS_exit handler.  Stash the value so the impending
 * dead-name notification's proc_exit_msg_t carries the real exit code
 * instead of the default 0.  Last writer wins; safe if the pid is
 * already gone (no-op + PROC_ERR_NOT_FOUND).
 */
kern_return_t
proc_S_set_exit_code(
    mach_port_t                 server_port,
    proc_pid_t                  pid,
    int                         code,
    int                         *result)
{
    struct pid_entry *e;

    (void)server_port;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (e) {
        /* #934: PROC_EXIT_SIGNALED marks a death by signal, which the
         * process declares on its way out; exit_code keeps 128 + N for an
         * image whose waitpid reads it the old way. */
        if (code & PROC_EXIT_SIGNALED) {
            e->end_signal = (uint8_t)(code & 0x7f);
            e->exit_code = 128 + (code & 0x7f);
        } else {
            e->end_signal = 0;
            e->exit_code = code;
        }
        e->exit_declared = 1;
    }
    pthread_mutex_unlock(&pid_lock);

    /* #934: the process is about to end; its usage, while it can be read. */
    if (e)
        refresh_rusage_for_pid(pid);

    *result = e ? PROC_OK : PROC_ERR_NOT_FOUND;
    return KERN_SUCCESS;
}

/* ------------------------------------------------------------------ */
/*  vfs.defs adapter for /proc/N/stat                                   */
/* ------------------------------------------------------------------ */

/*
 * Parse a path of the form "/proc/<pid>/stat" or "/<pid>/stat" (the
 * latter when libvfs has stripped the matched mount prefix).  Sets
 * *out_pid and returns the trailing component (e.g. "stat") or NULL
 * if the path is malformed.
 */
static const char *
parse_proc_path(const char *path, proc_pid_t *out_pid)
{
    const char *p = path;
    proc_pid_t pid = 0;

    if (!p)
        return NULL;
    if (*p == '/')
        p++;
    /* Skip optional leading "proc/" — depending on whether libvfs
     * strips the mount prefix.  Both forms are accepted. */
    if (strncmp(p, "proc/", 5) == 0)
        p += 5;
    if (*p < '0' || *p > '9')
        return NULL;
    while (*p >= '0' && *p <= '9') {
        pid = pid * 10 + (proc_pid_t)(*p - '0');
        p++;
    }
    if (*p == '\0') {
        *out_pid = pid;
        return "";
    }
    if (*p != '/')
        return NULL;
    p++;
    *out_pid = pid;
    return p;
}

kern_return_t
vfs_open(
    mach_port_t fs_port,
    mach_port_t client_token,
    vfs_path_t path,
    int flags,
    int mode,
    vfs_u64_t *handle_out,
    vfs_u32_t *type_out)
{
    proc_pid_t pid = 0;
    const char *tail;
    struct pid_entry *e;

    (void)fs_port; (void)flags; (void)mode;

    /*
     * #385: /proc handles are virtual (no fs_server fid pool), so the right
     * the client sends to say when it dies is of no use here -- and it is
     * let go on the success path only (#911).  A routine that fails has its
     * request destroyed by mach_msg_server(), the right with it; this let it
     * go first as well, so a failed open released it twice.  Before #911 the
     * right was the client's task port, and when the client was a process
     * registered here the second release took the reference proc_server
     * keeps for it.
     */
    *handle_out = 0;
    *type_out   = VFS_FT_UNKNOWN;

    tail = parse_proc_path(path, &pid);
    if (!tail || strcmp(tail, "stat") != 0)
        return KERN_FAILURE;     /* v0.1.0: only /proc/<pid>/stat */

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (!e || e->stat_handle_in_use) {
        pthread_mutex_unlock(&pid_lock);
        return KERN_FAILURE;
    }
    e->stat_handle_in_use = 1;
    e->stat_handle_id     = next_stat_handle++;
    e->stat_offset        = 0;
    *handle_out = e->stat_handle_id;
    *type_out   = VFS_FT_REG;
    pthread_mutex_unlock(&pid_lock);
    (void)mach_port_deallocate(mach_task_self(), client_token);
    return KERN_SUCCESS;
}

static struct pid_entry *
find_by_handle_locked(vfs_u64_t handle)
{
    int i;
    for (i = 0; i < PROC_MAX_TASKS; i++)
        if (pid_table[i].in_use && pid_table[i].stat_handle_in_use
            && pid_table[i].stat_handle_id == handle)
            return &pid_table[i];
    return NULL;
}

kern_return_t
vfs_close(mach_port_t fs_port, vfs_u64_t handle)
{
    struct pid_entry *e;
    (void)fs_port;

    pthread_mutex_lock(&pid_lock);
    e = find_by_handle_locked(handle);
    if (e) {
        e->stat_handle_in_use = 0;
        e->stat_handle_id     = 0;
    }
    pthread_mutex_unlock(&pid_lock);
    return e ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
}

/*
 * Format /proc/N/stat line — Linux-compatible field ordering.
 * Fields filled:
 *   1 pid       2 (cmdline)    3 state     4 ppid
 *   5 pgrp      6 session      7 tty_nr    8 tpgid
 *   9 flags    10 minflt      11 cminflt  12 majflt
 *  13 cmajflt  14 utime       15 stime    16 cutime
 *  17 cstime   ... (priority/nice/threads not tracked yet)
 *  22 starttime  23 vsize     24 rss
 *
 * utime/stime are expressed in clock ticks; we report seconds * 100
 * (i.e. assume HZ == 100) since the kernel hands us time_value_t and
 * Linux convention for /proc is "USER_HZ ticks".  rss is reported in
 * pages (PAGE_SIZE bytes), so we divide bytes by 4096.  tty_nr stays
 * 0 until #247 wires controlling-tty.
 */
static int
format_stat(const struct pid_entry *e, char *buf, int max)
{
    int n;
    char ch[2] = { (char)e->state, '\0' };
    const proc_rusage_t *r = &e->last_rusage;
    uint32_t utime_ticks = r->utime_sec * 100u + r->utime_usec / 10000u;
    uint32_t stime_ticks = r->stime_sec * 100u + r->stime_usec / 10000u;
    /* virtual_kb / maxrss_kb are KiB; Linux vsize is bytes, rss is pages. */
    uint32_t vsize_bytes = r->virtual_kb * 1024u;
    uint32_t rss_pages   = r->maxrss_kb / 4u;  /* KiB / 4 == pages (PAGE_SIZE=4096) */
    uint32_t minflt = r->minflt;
    uint32_t majflt = r->majflt;

    n = snprintf(buf, max,
                 "%u (%s) %s %u %u %u 0 -1 0 %u 0 %u 0 %u %u 0 0 0 0 0 0 0 %u %u 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                 (unsigned)e->pid, e->cmdline, ch,
                 (unsigned)e->ppid,
                 (unsigned)e->pgrp_id,
                 (unsigned)e->sid,
                 (unsigned)minflt,
                 (unsigned)majflt,
                 (unsigned)utime_ticks,
                 (unsigned)stime_ticks,
                 (unsigned)vsize_bytes,
                 (unsigned)rss_pages);
    if (n < 0)
        n = 0;
    if (n >= max)
        n = max - 1;
    return n;
}

kern_return_t
vfs_read(
    mach_port_t                fs_port,
    vfs_u64_t                  handle,
    vfs_u64_t                  offset,
    vfs_u32_t                  count,
    pointer_t                  *data_out,
    mach_msg_type_number_t     *data_count_out)
{
    struct pid_entry *e;
    char tmp[512];
    int len;
    vm_address_t buf = 0;
    kern_return_t kr;
    vm_size_t to_copy;

    (void)fs_port;

    *data_out       = (pointer_t)0;
    *data_count_out = 0;

    /* Snapshot pid under lock, refresh rusage outside lock, then
     * format from the (potentially-updated) cache. */
    {
        proc_pid_t target_pid = 0;
        pthread_mutex_lock(&pid_lock);
        e = find_by_handle_locked(handle);
        if (e) target_pid = e->pid;
        pthread_mutex_unlock(&pid_lock);
        if (target_pid != 0)
            refresh_rusage_for_pid(target_pid);
    }

    pthread_mutex_lock(&pid_lock);
    e = find_by_handle_locked(handle);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        return KERN_INVALID_ARGUMENT;
    }
    len = format_stat(e, tmp, sizeof(tmp));
    pthread_mutex_unlock(&pid_lock);

    if (offset >= (vfs_u64_t)len)
        return KERN_SUCCESS;     /* EOF, return 0 bytes */

    to_copy = (vm_size_t)len - (vm_size_t)offset;
    if (to_copy > count)
        to_copy = count;

    kr = vm_allocate(mach_task_self(), &buf, to_copy, TRUE);
    if (kr != KERN_SUCCESS)
        return kr;
    memcpy((void *)buf, tmp + offset, to_copy);
    *data_out       = (pointer_t)buf;
    *data_count_out = (mach_msg_type_number_t)to_copy;
    return KERN_SUCCESS;
}

kern_return_t
vfs_fstat(mach_port_t fs_port, vfs_u64_t handle, vfs_stat_t *st)
{
    struct pid_entry *e;
    char tmp[512];
    int len;
    proc_pid_t target_pid = 0;
    (void)fs_port;

    pthread_mutex_lock(&pid_lock);
    e = find_by_handle_locked(handle);
    if (e) target_pid = e->pid;
    pthread_mutex_unlock(&pid_lock);
    if (target_pid != 0)
        refresh_rusage_for_pid(target_pid);

    pthread_mutex_lock(&pid_lock);
    e = find_by_handle_locked(handle);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        return KERN_INVALID_ARGUMENT;
    }
    len = format_stat(e, tmp, sizeof(tmp));
    pthread_mutex_unlock(&pid_lock);

    memset(st, 0, sizeof(*st));
    st->st_size    = (vfs_u64_t)len;
    st->st_blksize = 4096;
    st->st_nlink   = 1;
    st->st_mode    = 0444;
    st->st_type    = VFS_FT_REG;
    return KERN_SUCCESS;
}

kern_return_t
vfs_stat(mach_port_t fs_port, vfs_path_t path, vfs_stat_t *st)
{
    proc_pid_t pid = 0;
    const char *tail;
    struct pid_entry *e;
    char tmp[512];
    int len;
    (void)fs_port;

    tail = parse_proc_path(path, &pid);
    if (!tail || strcmp(tail, "stat") != 0)
        return KERN_FAILURE;
    refresh_rusage_for_pid(pid);
    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(pid);
    if (!e) {
        pthread_mutex_unlock(&pid_lock);
        return KERN_FAILURE;
    }
    len = format_stat(e, tmp, sizeof(tmp));
    pthread_mutex_unlock(&pid_lock);

    memset(st, 0, sizeof(*st));
    st->st_size    = (vfs_u64_t)len;
    st->st_blksize = 4096;
    st->st_nlink   = 1;
    st->st_mode    = 0444;
    st->st_type    = VFS_FT_REG;
    return KERN_SUCCESS;
}

/* Stub the rest of vfs.defs — proc_server is a read-only synthetic. */

kern_return_t vfs_write(mach_port_t fp, vfs_u64_t h, vfs_u64_t o,
                        pointer_t d, mach_msg_type_number_t dc,
                        vfs_u32_t *w)
{ (void)fp;(void)h;(void)o;(void)d;(void)dc; *w=0; return KERN_FAILURE; }

kern_return_t vfs_truncate(mach_port_t fp, vfs_u64_t h, vfs_u64_t l)
{ (void)fp;(void)h;(void)l; return KERN_FAILURE; }

kern_return_t vfs_readdir(mach_port_t fp, vfs_u64_t h, vfs_u64_t c,
                          pointer_t *e, mach_msg_type_number_t *ec,
                          vfs_u64_t *nc)
{ (void)fp;(void)h;(void)c; *e=(pointer_t)0; *ec=0; *nc=0;
  return KERN_FAILURE; }

kern_return_t vfs_unlink(mach_port_t fp, vfs_path_t p) { (void)fp;(void)p;
  return KERN_FAILURE; }
kern_return_t vfs_mkdir(mach_port_t fp, vfs_path_t p, int m){ (void)fp;(void)p;
  (void)m; return KERN_FAILURE; }
kern_return_t vfs_rmdir(mach_port_t fp, vfs_path_t p) { (void)fp;(void)p;
  return KERN_FAILURE; }
kern_return_t vfs_rename(mach_port_t fp, vfs_path_t o, vfs_path_t n)
{ (void)fp;(void)o;(void)n; return KERN_FAILURE; }
kern_return_t vfs_sync(mach_port_t fp) { (void)fp; return KERN_SUCCESS; }
kern_return_t vfs_unmount(mach_port_t fp) { (void)fp; return KERN_SUCCESS; }

/* /proc files are synthetic — no mmap path.  Stub introduced when
 * fs_mmap landed in vfs.defs via #276; proc_server otherwise fails to
 * link.  Returns KERN_FAILURE → libposix-uros maps to EINVAL. */
kern_return_t vfs_mmap(mach_port_t fp, vfs_u64_t h, vfs_u32_t prot,
                       vfs_u32_t flags, mach_port_t *mem_obj)
{ (void)fp;(void)h;(void)prot;(void)flags;
  *mem_obj = MACH_PORT_NULL; return KERN_FAILURE; }

/* /proc is a synthetic fs with no bulk data path — no FLIPC fast-path
 * (#232).  Report unavailable so libvfs stays on the Mach data path. */
kern_return_t
vfs_flipc_endpoint(mach_port_t fp, mach_port_t *endpoint, int *result)
{
	(void)fp;
	*endpoint = MACH_PORT_NULL;		/* #715: a port, where it was a name */
	*result = -1;
	return KERN_SUCCESS;
}

/* ------------------------------------------------------------------ */
/*  notify.defs handler — DEAD_NAME on a registered task               */
/* ------------------------------------------------------------------ */

/*
 * #1171: `gone' has ended, and nobody but it could wait for its children.  From
 * here on PROC_PID_INIT has them, which is this server: it frees one that has
 * ended already, and each other as it ends.  They kept the pid of their parent,
 * and an entry each for good once they had ended: the table filled with those,
 * and fork() was refused to everybody.  Caller holds pid_lock.
 */
static void
adopt_children_locked(proc_pid_t gone)
{
    int i;

    for (i = 0; i < PROC_MAX_TASKS; i++) {
        struct pid_entry *e = &pid_table[i];

        if (!e->in_use || e->ppid != gone)
            continue;
        if (e->state == PROC_STATE_ZOMBIE)
            memset(e, 0, sizeof(*e));   /* its rights went as it ended */
        else
            e->ppid = PROC_PID_INIT;
    }
}

/*
 * The task of the process `ended' has ended: the pid is a zombie from here on,
 * or free if somebody waited for it, and whoever is to know is told.  Called
 * when the kernel says the task died, and by watch_task() for one that had
 * died before it could be asked about (#1199).
 */
static void
process_ended(proc_pid_t ended)
{
    struct pid_entry *e;
    mach_port_t subscriber = MACH_PORT_NULL;
    mach_port_t ctty = MACH_PORT_NULL;
    mach_port_t bell = MACH_PORT_NULL;
    mach_port_t task = MACH_PORT_NULL;
    proc_pid_t pid = 0;
    proc_pid_t ppid = 0;
    int32_t code = 0;

    pthread_mutex_lock(&pid_lock);
    e = find_by_pid_locked(ended);
    if (e) {
        e->state      = PROC_STATE_ZOMBIE;
        /* #1199: the pid's own reference to the port, a dead name now.  The
         * notice brings one more, and only that was given back: a name was
         * left here for each process that ever ran. */
        task          = e->task_port;
        e->task_port  = MACH_PORT_NULL;
        /* exit_code was set by proc_S_set_exit_code (#255 / Phase 5b)
         * just before the dying task issued task_terminate; leave it
         * alone here — overwriting with 0 throws away the value
         * waitpid is about to read.
         *
         * A task that went without saying how did not exit.  It was
         * ended from outside, by a fault with nothing to catch it or by
         * a task_terminate of somebody's, and left at the 0 it was born
         * with that read "exited normally" (#496, the class of #580). */
        if (!e->exit_declared) {
            e->exit_code = 128 + PROC_SIGKILL;
            e->end_signal = PROC_SIGKILL;   /* #934 */
            e->exit_declared = 1;
        }
        subscriber    = e->exit_notify;
        e->exit_notify = MACH_PORT_NULL;
        pid           = e->pid;
        ppid          = e->ppid;
        code          = e->exit_code;
        /* It takes no more signals: its bell, a dead name now, goes. */
        bell          = e->sig_bell;
        e->sig_bell   = MACH_PORT_NULL;
        e->sig_served = 0;
        e->sig_pending = 0;
        /* If a session leader dies, release its controlling tty so the
         * send right isn't leaked (#247). */
        if (e->ctty_port != MACH_PORT_NULL) {
            ctty          = e->ctty_port;
            e->ctty_port  = MACH_PORT_NULL;
            e->fg_pgrp_id = 0;
        }
        /* #1058: nor an end, which was said here with pid_lock held, every
         * request for the table waiting on the console.  proc_list() and
         * /proc/N/stat say a zombie, and waitpid() its code. */
        adopt_children_locked(pid);
        /*
         * #378: a waiter already blocked on this pid reaps it the moment
         * we fire_exit_notify below, so release its pid-table slot now —
         * otherwise the fixed-size table leaks one entry per process.  With
         * no waiter we keep the zombie for a later waitpid, which reaps and
         * frees it through proc_S_subscribe_exit's already-zombie path.
         * One that no process waits for is not kept (#1171).  Everything it
         * held is already snapshotted or cleared.
         */
        if (subscriber != MACH_PORT_NULL || ppid == PROC_PID_INIT)
            memset(e, 0, sizeof(*e));
    }
    pthread_mutex_unlock(&pid_lock);

    if (MACH_PORT_VALID(task))
        (void)mach_port_deallocate(mach_task_self(), task);
    if (bell != MACH_PORT_NULL)
        (void)mach_port_deallocate(mach_task_self(), bell);

    /* Release a dead session leader's controlling-tty send right, and tell
     * the tty owner first so it frees the VT (leader → sid == pid). */
    if (ctty != MACH_PORT_NULL) {
        notify_ctty_release(ctty, pid);
        (void)mach_port_deallocate(mach_task_self(), ctty);
    }

    if (subscriber != MACH_PORT_NULL)
        fire_exit_notify(subscriber, pid, code);
    /* #934: no old-style subscriber reaped it: a waiting parent's proc_wait
     * has it, reaped once its report is queued, or it waits for the next. */
    else if (pid != 0)
        wait_poke(pid);
    /* And what the dead process was waiting for goes with it. */
    if (pid != 0)
        wait_drop_parent(pid);

    /* Its parent's SIGCHLD, as any signal: one that blocks it has it
     * pending, in its execve() too, when it has no port (#1201). */
    if (ppid != PROC_PID_NONE && ppid != PROC_PID_INIT)
        (void)signal_process(ppid, PROC_SIGCHLD, pid);
}

kern_return_t
do_mach_notify_dead_name(mach_port_t notify, mach_port_t name)
{
    struct pid_entry *e;
    proc_pid_t pid = PROC_PID_NONE;

    (void)notify;

    pthread_mutex_lock(&pid_lock);
    e = find_by_task_locked(name);
    if (e)
        pid = e->pid;
    pthread_mutex_unlock(&pid_lock);
    if (pid != PROC_PID_NONE)
        process_ended(pid);

    /* Drop the dead-name reference the kernel handed us. */
    (void)mach_port_deallocate(mach_task_self(), name);
    return KERN_SUCCESS;
}

kern_return_t do_mach_notify_no_senders(mach_port_t n, mach_port_mscount_t c)
{ (void)n; (void)c; return KERN_SUCCESS; }
kern_return_t do_mach_notify_port_destroyed(mach_port_t n, mach_port_t p)
{ (void)n; (void)p; return KERN_SUCCESS; }
kern_return_t do_mach_notify_port_deleted(mach_port_t n, mach_port_t p)
{ (void)n; (void)p; return KERN_SUCCESS; }
kern_return_t do_mach_notify_send_once(mach_port_t n)
{ (void)n; return KERN_SUCCESS; }

/* ------------------------------------------------------------------ */
/*  Multi-subsystem demux                                              */
/* ------------------------------------------------------------------ */

static boolean_t
proc_demux(mach_msg_header_t *in, mach_msg_header_t *out)
{
    if (proc_server(in, out))
        return TRUE;
    if (vfs_server(in, out))
        return TRUE;
    if (notify_server(in, out))
        return TRUE;
    return FALSE;
}

/* ------------------------------------------------------------------ */
/*  Bring-up                                                           */
/* ------------------------------------------------------------------ */

static int
proc_bringup_fatal(kern_return_t kr)
{
    printf("proc: bring-up failed kr=%d\n", kr);
    return 1;
}

int
main(int argc, char **argv)
{
    kern_return_t kr;
    mach_port_t sig = MACH_PORT_NULL;
    (void)argc; (void)argv;

    kr = bootstrap_ports(bootstrap_port,
                         &host_port, &device_port,
                         &root_ledger_wired, &root_ledger_paged,
                         &security_port);
    if (kr != KERN_SUCCESS)
        return 1;

    printf_init(device_port);
    /*
     * 🔴 AND GIVEN BACK (#511).  That port is bus authority -- configuration
     * space, MMIO, DMA, interrupts -- and this task wanted it to open a
     * console.  See the note above printf_init() in libmach/printf.c.
     */
    (void) mach_port_deallocate(mach_task_self(), device_port);
    panic_init(host_port);

    printf("\n=== proc_server " PROC_SERVER_VERSION_STRING " ===\n");

    /* Three receive ports + one shared port set. */
    kr = mach_port_allocate(mach_task_self(),
                            MACH_PORT_RIGHT_RECEIVE, &proc_port);
    if (kr)
        return proc_bringup_fatal(kr);
    kr = mach_port_allocate(mach_task_self(),
                            MACH_PORT_RIGHT_RECEIVE, &mount_port);
    if (kr)
        return proc_bringup_fatal(kr);
    kr = mach_port_allocate(mach_task_self(),
                            MACH_PORT_RIGHT_RECEIVE, &notify_port);
    if (kr)
        return proc_bringup_fatal(kr);
    kr = mach_port_allocate(mach_task_self(),
                            MACH_PORT_RIGHT_PORT_SET, &port_set);
    if (kr)
        return proc_bringup_fatal(kr);

    (void)mach_port_move_member(mach_task_self(), proc_port,   port_set);
    (void)mach_port_move_member(mach_task_self(), mount_port,  port_set);
    (void)mach_port_move_member(mach_task_self(), notify_port, port_set);

    /* Send rights for proc_port and mount_port (need to register
     * with name_server). */
    (void)mach_port_insert_right(mach_task_self(), proc_port, proc_port,
                                 MACH_MSG_TYPE_MAKE_SEND);
    (void)mach_port_insert_right(mach_task_self(), mount_port, mount_port,
                                 MACH_MSG_TYPE_MAKE_SEND);

    /* #744: signed with a port only this task holds, not MACH_PORT_NULL. */
    kr = urmach_netname_signature(&sig);
    if (kr == KERN_SUCCESS)
        kr = netname_check_in(name_server_port, (char *)"proc_server",
                              sig, proc_port);
    if (kr != NETNAME_SUCCESS) {
        printf("proc: netname_check_in failed kr=%d\n", kr);
        return proc_bringup_fatal(kr);
    }

    /* Register /proc as a vfs mount point — libvfs in any task will
     * route open("/proc/...") to mount_port.  Signed with the name's
     * port (#716): under MACH_PORT_NULL any task could check it out. */
    /* #716: and with a capability for the prefix, which the name server
     * asks for; proc_server.manifest grants /proc and nothing else. */
    {
        struct uros_cap mtok;
        char mtok_blob[CAP_TOKEN_MAX];

        kr = cap_request(RESOURCE_MOUNT_POINT, cap_name_hash(PROC_MOUNT_PATH),
                         CAP_OP_MOUNT_REGISTER, 0 /* no expiry */, &mtok);
        if (kr != KERN_SUCCESS)
            printf("proc: cap_request(mount %s) failed (%d)\n",
                   PROC_MOUNT_PATH, kr);
        else {
            memcpy(mtok_blob, &mtok, sizeof(mtok));
            kr = netname_check_in_mount(name_server_port,
                                        (char *)PROC_MOUNT_PATH,
                                        sig, mount_port, mtok_blob,
                                        (mach_msg_type_number_t)sizeof(mtok));
        }
    }
    if (kr != NETNAME_SUCCESS) {
        printf("proc: netname_check_in_mount(/proc) failed kr=%d\n",
               kr);
        /* Not fatal — proc.defs RPCs still work, /proc just won't
         * be reachable through libvfs. */
    } else {
        printf("proc: mount registered at \"%s\"\n", PROC_MOUNT_PATH);
    }

    bootstrap_completed(bootstrap_port, mach_task_self());
    printf("proc: ready, entering message loop\n");

    mach_msg_server(proc_demux, 8192, port_set, MACH_MSG_OPTION_NONE);

    printf("proc: mach_msg_server exited unexpectedly\n");
    return 1;
}
