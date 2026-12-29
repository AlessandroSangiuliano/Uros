/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

#ifndef _PROC_TYPES_H_
#define _PROC_TYPES_H_

/*
 * proc_types.h — wire-stable types for the proc MIG subsystem
 * (#237 / proc_server v0.1.0; signals added in v0.2.0 / #238;
 *  process groups + sessions in v0.3.0 / #239;
 *  resource accounting in v0.4.0 / #240).
 */

#include <stdint.h>
#include <mach/vm_types.h>
#include <mach/message.h>

/* ------------------------------------------------------------------ */
/*  Server version (BSD-style major.minor.patch)                       */
/* ------------------------------------------------------------------ */

#define PROC_SERVER_VERSION_MAJOR    0
#define PROC_SERVER_VERSION_MINOR    5
#define PROC_SERVER_VERSION_PATCH    0
#define PROC_SERVER_VERSION_STRING   "0.5.0"

/* ------------------------------------------------------------------ */
/*  Constants                                                          */
/* ------------------------------------------------------------------ */

#define PROC_PID_NONE        0       /* no parent, and no process */
#define PROC_PID_INIT        1       /* proc_server, as the parent of those that
                                        no process waits for (#1171) */
#define PROC_MAX_TASKS      256      /* v0.1.0 fixed table size */
#define PROC_CMDLINE_MAX    128      /* truncated command name */

/* Process state — single ASCII char, mirrored in /proc/N/stat. */
#define PROC_STATE_RUNNING   'R'
#define PROC_STATE_ZOMBIE    'Z'

/* Mount path proc_server registers in name_server (libvfs routes
 * everything starting with this prefix to us). */
#define PROC_MOUNT_PATH      "/proc"

/* ------------------------------------------------------------------ */
/*  Wire types                                                          */
/* ------------------------------------------------------------------ */

typedef uint32_t            proc_pid_t;
typedef char                proc_cmdline_t[PROC_CMDLINE_MAX];
typedef pointer_t           proc_entry_array;

/*
 * proc_entry_t — one row in the proc_list reply.  Sent inline as
 * a fixed-size struct so the array marshalling stays simple.
 *
 *   pid       — server-assigned PID
 *   ppid      — parent PID, PROC_PID_INIT if that has ended, 0 if none
 *   state     — 'R' (running) or 'Z' (zombie)
 *   exit_code — meaningful only when state == 'Z'
 *   cmdline   — NUL-terminated command name
 *
 * sizeof(proc_entry_t) == 144 == 36 * uint32_t (matches proc.defs).
 */
typedef struct proc_entry {
    proc_pid_t  pid;                          /*   4 */
    proc_pid_t  ppid;                         /*   8 */
    uint8_t     state;                        /*   9 */
    uint8_t     _pad[3];                      /*  12 */
    int32_t     exit_code;                    /*  16 */
    char        cmdline[PROC_CMDLINE_MAX];    /* 144 */
} proc_entry_t;

/* ------------------------------------------------------------------ */
/*  Notification message — sent to subscribers when a pid exits        */
/* ------------------------------------------------------------------ */

#define PROC_EXIT_MSGID      3299

typedef struct proc_exit_msg {
    mach_msg_header_t   head;
    int32_t             exit_code;
    proc_pid_t          pid;
    mach_msg_trailer_t  trailer;
} proc_exit_msg_t;

/* ------------------------------------------------------------------ */
/*  Result codes                                                       */
/* ------------------------------------------------------------------ */

#define PROC_OK               0
#define PROC_ERR_INVAL       -1   /* bad arg */
#define PROC_ERR_NO_SLOT     -2   /* table full */
#define PROC_ERR_NOT_FOUND   -3   /* pid does not exist */
#define PROC_ERR_KERNEL      -4   /* underlying Mach call failed */
#define PROC_ERR_TOO_MANY    -5   /* list bigger than caller buffer */
#define PROC_ERR_NO_SIGPORT  -6   /* target has no signal_port registered */
#define PROC_ERR_BAD_SIGNO   -7   /* signo out of range / unknown */
#define PROC_ERR_PERM        -8   /* setsid on pgrp leader, etc. (POSIX EPERM) */
#define PROC_ERR_DIFF_SESS   -9   /* setpgid target pgrp in different session */
#define PROC_ERR_NO_CTTY    -10   /* session has no controlling tty (POSIX ENOTTY) */
#define PROC_ERR_NO_CHILD   -11   /* caller has no children at all (POSIX ECHILD) */
#define PROC_ERR_FULL_TASK  -12   /* a full task port, where the process's reduced
                                     port is wanted (#927, <mach/task_rights.h>) */

/* ------------------------------------------------------------------ */
/*  System shutdown / reboot (v0.5.0 / #281)                           */
/* ------------------------------------------------------------------ */

#define PROC_SHUTDOWN_HALT       0   /* power off (host_reboot HOST_REBOOT_HALT) */
#define PROC_SHUTDOWN_REBOOT     1   /* restart  (host_reboot options=0)        */

/* ------------------------------------------------------------------ */
/*  Signals (v0.2.0 / #238)                                            */
/* ------------------------------------------------------------------ */

/*
 * Signal numbers — Linux/i386 layout for ease of porting libc later; musl
 * uses the same numbers on i386 and x86-64.  proc_server carries out
 * SIGKILL, SIGSTOP and the continue of SIGCONT itself, and the default action
 * of any other, from proc_sig_default() below: when it comes, for a task that
 * registered no signal port, and when the program asks for it, for one that
 * did (proc_take_signal(), #1172).
 */
#define PROC_SIGHUP           1
#define PROC_SIGINT           2
#define PROC_SIGQUIT          3
#define PROC_SIGILL           4
#define PROC_SIGTRAP          5
#define PROC_SIGABRT          6
#define PROC_SIGBUS           7
#define PROC_SIGFPE           8
#define PROC_SIGKILL          9   /* cannot be caught/blocked */
#define PROC_SIGUSR1         10
#define PROC_SIGSEGV         11
#define PROC_SIGUSR2         12
#define PROC_SIGPIPE         13
#define PROC_SIGALRM         14
#define PROC_SIGTERM         15
#define PROC_SIGSTKFLT       16
#define PROC_SIGCHLD         17
#define PROC_SIGCONT         18
#define PROC_SIGSTOP         19   /* cannot be caught/blocked */
#define PROC_SIGTSTP         20
#define PROC_SIGTTIN         21   /* bg pgrp read from ctty (#275.2) */
#define PROC_SIGTTOU         22   /* bg pgrp write to ctty w/ TOSTOP (#275.3) */
#define PROC_SIGURG          23
#define PROC_SIGXCPU         24
#define PROC_SIGXFSZ         25
#define PROC_SIGVTALRM       26
#define PROC_SIGPROF         27
#define PROC_SIGWINCH        28
#define PROC_SIGIO           29   /* SIGPOLL */
#define PROC_SIGPWR          30
#define PROC_SIGSYS          31
#define PROC_NSIG            32

/*
 * What SIG_DFL does with a signal: it ends the process, it is ignored, or
 * it stops the process.  One answer for the two that carry it out (#953):
 * libposix-uros's signal thread, in a program that registered a signal
 * port, and proc_server, on the task port of one that did not.  Each had a
 * list of its own, and they disagreed: the thread dropped the eight signals
 * its list left out, whose default ends the process, and proc_server ended
 * the process for SIGURG and SIGWINCH, whose default is to ignore them.
 *
 * POSIX ends the process abnormally, with a core, for SIGQUIT, SIGILL,
 * SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGSEGV, SIGXCPU, SIGXFSZ and SIGSYS.
 * There is no core file yet (#901), so those end it as the others do.
 */
#define PROC_SIG_DFL_TERM    'T'
#define PROC_SIG_DFL_IGN     'I'
#define PROC_SIG_DFL_STOP    'S'

static inline int
proc_sig_default(int signo)
{
    switch (signo) {
    case PROC_SIGCHLD:
    case PROC_SIGCONT:          /* the continue itself is proc_server's */
    case PROC_SIGURG:
    case PROC_SIGWINCH:
        return PROC_SIG_DFL_IGN;
    case PROC_SIGSTOP:
    case PROC_SIGTSTP:
    case PROC_SIGTTIN:
    case PROC_SIGTTOU:
        return PROC_SIG_DFL_STOP;
    default:
        return PROC_SIG_DFL_TERM;
    }
}

/*
 * A set of signals, bit n - 1 for signal n (#1172): the ones pending for a
 * process, which proc_server keeps, and the ones that its program blocks,
 * catches or ignores, which the program says.
 */
typedef uint32_t             proc_sigset_t;
#define PROC_SIGBIT(signo)   ((proc_sigset_t)1 << ((signo) - 1))

#define PROC_SIGNAL_MSGID    3298

/*
 * What proc_server sends on the send-once right that a program gave it with
 * proc_set_signal_port() or proc_take_signal(): a signal waits.  It does not
 * say which: the program asks, and is told of every one that has come by then
 * (#1172).
 */
typedef struct proc_signal_msg {
    mach_msg_header_t   head;
    mach_msg_trailer_t  trailer;
} proc_signal_msg_t;

/* ------------------------------------------------------------------ */
/*  Resource accounting (v0.4.0 / #240)                                */
/* ------------------------------------------------------------------ */

/*
 * proc_rusage_t — POSIX-ish per-pid resource snapshot, sourced from
 * the kernel via task_info(TASK_BASIC_INFO + TASK_EVENTS_INFO).
 *
 * All fields are 32-bit (`uint32_t`) to keep the wire format MIG-
 * marshallable as a fixed `struct[N] of unsigned32`, matching the
 * pattern already used by proc_entry_t.  Times are split into
 * seconds + microseconds (kernel format) instead of a single 64-bit
 * counter — easier to read in /proc/N/stat and matches
 * `time_value_t` directly.
 *
 *   utime_*   — user-mode CPU time accumulated by the task
 *   stime_*   — system-mode CPU time
 *   maxrss_kb — peak resident set in KiB (snapshot of resident_size)
 *   virtual_kb — current virtual size in KiB
 *   minflt    — page faults serviced without I/O (zero-fill + COW)
 *   majflt    — actual page-ins
 *   msgsnd    — Mach messages sent (TASK_EVENTS_INFO)
 *   msgrcv    — Mach messages received
 *
 * sizeof(proc_rusage_t) == 40 bytes (10 * uint32_t).
 */
typedef struct proc_rusage {
    uint32_t  utime_sec;
    uint32_t  utime_usec;
    uint32_t  stime_sec;
    uint32_t  stime_usec;
    uint32_t  maxrss_kb;
    uint32_t  virtual_kb;
    uint32_t  minflt;
    uint32_t  majflt;
    uint32_t  msgsnd;
    uint32_t  msgrcv;
} proc_rusage_t;

/* ------------------------------------------------------------------ */
/*  Waiting for children (#934)                                         */
/* ------------------------------------------------------------------ */

/*
 * proc_wait()'s options: the values of musl's <sys/wait.h>, which
 * libposix-uros passes on as they are.  wait4() always asks
 * PROC_WAIT_EXITED; waitid() asks what its caller asked.
 */
#define PROC_WAIT_NOHANG      0x1        /* WNOHANG                      */
#define PROC_WAIT_UNTRACED    0x2        /* WUNTRACED, waitid's WSTOPPED */
#define PROC_WAIT_EXITED      0x4        /* WEXITED                      */
#define PROC_WAIT_CONTINUED   0x8        /* WCONTINUED                   */
#define PROC_WAIT_NOWAIT      0x1000000  /* WNOWAIT: report, do not reap */

/* proc_wait() kept the notify right: the report comes on it later, as a
 * proc_wait_msg_t.  The other results are PROC_OK (reported now),
 * PROC_ERR_NOT_FOUND (WNOHANG, nothing yet) and PROC_ERR_NO_CHILD. */
#define PROC_WAIT_QUEUED      1

/* proc_take_signal() recorded the process as ended by a signal, whose default
 * action that is: its task is its own to end (#1172). */
#define PROC_SIGNAL_ENDS      2

/* The report proc_wait() sends to a kept notify right.  status is the wait
 * status in Linux's encoding, which musl's W* macros read.  Below the
 * signal and exit messages' ids, and below the subsystem's reply ids
 * (3300 up). */
#define PROC_WAIT_MSGID      3297

typedef struct proc_wait_msg {
    mach_msg_header_t   head;
    proc_pid_t          pid;
    int32_t             status;
    proc_rusage_t       usage;
    mach_msg_trailer_t  trailer;
} proc_wait_msg_t;

/*
 * proc_set_exit_code() with this bit set declares a death by signal
 * (code & 0x7f) rather than an exit, so that exit(130) and a death by
 * SIGINT are told apart (#934); without it the code is an exit status.
 */
#define PROC_EXIT_SIGNALED    0x100

#endif /* _PROC_TYPES_H_ */
