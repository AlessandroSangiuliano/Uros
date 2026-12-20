/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * ush — Uros shell, v0.1.0 (#275.5).
 *
 * Minimal POSIX shell that demonstrates the controlling-tty + job-
 * control pipeline built in #275.1 .. #275.4-bis.  Boot sequence:
 *
 *   1. setsid()                                                # new session, leader
 *   2. netname_look_up("char") + query_devices                 # find a TTY device
 *   3. char_tty_acquire_ctty(dev_id, sid)                      # bind it as ctty
 *   4. open("/dev/tty", O_RDWR)                                # routed to char_server
 *   5. read line, parse "cmd args [| cmd args ...] [&]",       # job-control loop
 *      posix_spawn each command of the pipeline (#1165)
 *      - foreground: its group the first's, the first's tcsetpgrp
 *                    action, tcsetpgrp(fd,first), waitpid(each),
 *                    tcsetpgrp(fd, getpid())
 *      - background: its group the first's, no tcsetpgrp
 *
 * v0.1.0 scope: absolute-path commands only ("/hello_exec"), single
 * "exit" builtin, no quoting, no globbing, no redirections.  Pipelines
 * (#904): "a | b", the bar a word of its own.  Everything else is a future
 * iteration once a real terminfo / line-editing layer arrives.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <mach.h>
#include <mach_init.h>
#include <mach/mach_port.h>
#include <servers/netname.h>

/* mach_print is libmach_core's direct serial write — bypasses musl stdio
 * buffering, useful for bring-up tracing where printf may not flush. */
#include <mach/mach_traps.h>	/* the traps, declared once (#426) */

#define USHLOG(s) mach_print("ush: " s "\n")

#include "char_server.h"        /* MIG: char_* user stubs */
#include <char/char_types.h>    /* struct char_device_info + CHAR_CLASS_* */
#include "proc.h"               /* MIG: proc_shutdown */
#include "proc_types.h"         /* PROC_SHUTDOWN_HALT / _REBOOT */
extern mach_port_t __uros_proc_port;

/* From libposix-uros — we want the canonical pid. */
extern unsigned int __uros_my_pid;

/*
 * The em-dash is fine again: #364 gave the gpu text renderer a
 * UTF-8 -> CP437 fold, so multibyte characters land as one legible glyph
 * instead of the garbage bytes that forced the ASCII workaround in #363.
 */
#define USH_BANNER     "\r\nush v0.1.0 — Uros shell (#275.5)\r\n"
#define USH_PROMPT     "ush$ "
#define USH_LINE_MAX   256

static mach_port_t char_port = MACH_PORT_NULL;
static int         tty_fd    = -1;
static pid_t       my_sid    = 0;

/* ------------------------------------------------------------------ */
/*  Setup                                                              */
/* ------------------------------------------------------------------ */

static int
lookup_char_server(void)
{
    char host[80] = "";
    char serv[80] = "char";
    kern_return_t kr;
    int spins;

    if (name_server_port == MACH_PORT_NULL) {
        printf("ush: name_server_port is NULL\n");
        return -1;
    }

    for (spins = 0; spins < 200; spins++) {
        kr = netname_look_up(name_server_port, host, serv, &char_port);
        if (kr == NETNAME_SUCCESS)
            return 0;
        usleep(50000);
    }
    printf("ush: netname_look_up(\"char\") timed out (kr=%d)\n", (int)kr);
    return -1;
}

/*
 * Collect candidate TTY dev_ids to try, best first: the on-screen
 * consoles (#363/#365 — one per VT) ahead of the UART fallback (serial /
 * headless / bench, when console.so is absent).  ush then claims the
 * first candidate it can acquire; since #365 gives every VT its own
 * console, a second ush skips the one already taken and lands on the
 * next VT.  Returns how many ids were written.
 */
static int
find_tty_devices(uint32_t *ids, unsigned int max)
{
    struct char_device_info *devs;
    vm_offset_t buf      = 0;
    mach_msg_type_number_t bcnt = 0;
    uint32_t n           = 0;
    kern_return_t kr;
    unsigned int i, cnt = 0;

    kr = char_query_devices(char_port, &buf, &bcnt, &n);
    if (kr != KERN_SUCCESS || n == 0)
        return 0;
    devs = (void *)buf;

    for (i = 0; i < n && cnt < max; i++)		/* consoles first */
        if (devs[i].class == CHAR_CLASS_TTY &&
            strcmp(devs[i].module_name, "console") == 0)
            ids[cnt++] = devs[i].id;
    for (i = 0; i < n && cnt < max; i++)		/* then UART etc. */
        if (devs[i].class == CHAR_CLASS_TTY &&
            strcmp(devs[i].module_name, "console") != 0)
            ids[cnt++] = devs[i].id;

    (void)vm_deallocate(mach_task_self(), buf, bcnt);
    return (int)cnt;
}

/*
 * ush_setup — become a session leader and bind a controlling tty.
 *
 * target_vt selects which VT console to claim (#365 phase 3): a positive
 * value N asks for the N-th on-screen console (surface N), so the
 * virtual_terminal_server can place a shell on a *specific* virtual
 * terminal — e.g. the one the user just switched to — instead of letting
 * every shell drift onto the next free VT.  target_vt == 0 keeps the
 * first-free walk used when ush is launched standalone (or headless, where
 * only the UART tty exists).
 */
static int
ush_setup(int target_vt)
{
    pid_t s;
    uint32_t dev_id = 0;
    char cap[256]   = { 0 };
    int rc          = 0;
    kern_return_t kr;

    s = setsid();
    if (s < 0) {
        /*
         * Bootstrap launches ush via exec_load, and proc_register makes
         * a fresh task its own pgrp leader; POSIX setsid then EPERMs.
         * Treat "already session leader of pid==sid" as success — the
         * preconditions for ctty_acquire are met either way.
         */
        if (errno == EPERM) {
            s = (pid_t)getsid(0);
            if (s == (pid_t)__uros_my_pid) {
                printf("ush: already session leader (sid=%d)\n", (int)s);
            } else {
                printf("ush: setsid failed errno=EPERM and sid=%d != pid=%u\n",
                       (int)s, __uros_my_pid);
                return -1;
            }
        } else {
            printf("ush: setsid failed errno=%d\n", errno);
            return -1;
        }
    } else {
        printf("ush: setsid -> sid=%d pid=%u\n", (int)s, __uros_my_pid);
    }
    my_sid = s;

    USHLOG("looking up char_server...");
    if (lookup_char_server() < 0)
        return -1;
    USHLOG("char_server resolved");

    /*
     * Bind a controlling tty.  A free console (or the UART) binds without
     * a cap (#275.5); a console already owned by another session fails the
     * acquire cap-check.
     *
     * find_tty_devices lists the consoles first, in surface order (the
     * console module hands out surfaces 1..N in that order, #365 phase 1),
     * so candidate index N-1 is the console for surface N.  A targeted
     * request therefore claims exactly cand[target_vt-1]; a standalone ush
     * (target_vt == 0) walks the list and takes the first it can get.
     */
    {
        uint32_t cand[8];
        int      ncand = find_tty_devices(cand, 8);
        int      c, bound = 0;

        if (ncand <= 0) {
            printf("ush: no TTY device found, falling back to dev_id=2\n");
            cand[0] = 2;
            ncand   = 1;
        }

        if (target_vt > 0 && target_vt <= ncand) {
            /* Targeted: claim exactly this VT, do not drift on failure. */
            c  = target_vt - 1;
            rc = 0;
            kr = char_tty_acquire_ctty(char_port, cap, 0,
                                       cand[c], (int)s, &rc);
            if (kr == KERN_SUCCESS && rc == 0) {
                dev_id = cand[c];
                bound  = 1;
            } else {
                printf("ush: VT %d (dev_id=%u) busy (kr=%d rc=%d)\n",
                       target_vt, cand[c], (int)kr, rc);
                return -1;
            }
        } else {
            /* First-free walk (standalone / headless UART). */
            for (c = 0; c < ncand; c++) {
                rc = 0;
                kr = char_tty_acquire_ctty(char_port, cap, 0,
                                           cand[c], (int)s, &rc);
                if (kr == KERN_SUCCESS && rc == 0) {
                    dev_id = cand[c];
                    bound  = 1;
                    break;
                }
            }
        }
        if (!bound) {
            printf("ush: could not acquire any tty (last kr=%d rc=%d)\n",
                   (int)kr, rc);
            return -1;
        }
    }
    printf("ush: bound ctty dev_id=%u to sid=%d\n", dev_id, (int)s);

    tty_fd = open("/dev/tty", O_RDWR);
    if (tty_fd < 0) {
        printf("ush: open(/dev/tty) failed errno=%d\n", errno);
        return -1;
    }
    printf("ush: opened /dev/tty -> fd=%d\n", tty_fd);

    /*
     * The tty line discipline sends the terminal signals to the whole
     * foreground process group (#397), and while no job is running that
     * group is the shell's own.  A shell must therefore not take the
     * default action for them: ^C at the prompt has to abandon the input
     * line, not kill the session.  Ignore them here: each command's
     * posix_spawn() sets them back to SIG_DFL in the child
     * (POSIX_SPAWN_SETSIGDEF, run_pipeline()), so foreground jobs stay
     * interruptible.
     */
    (void)signal(SIGINT,  SIG_IGN);
    (void)signal(SIGQUIT, SIG_IGN);
    (void)signal(SIGTSTP, SIG_IGN);
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Terminal output                                                    */
/* ------------------------------------------------------------------ */

/*
 * tty_msg — user-facing status straight to the controlling tty.
 * The banner and prompt go through write(tty_fd); job-control
 * notifications must too, otherwise they sit in musl's full-buffered
 * stdout (fd 1 is not the tty) and never reach the user.
 */
static void
tty_msg(const char *fmt, ...)
{
    char    buf[128];
    va_list ap;
    int     n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0)
        (void)write(tty_fd, buf, (size_t)n < sizeof buf ? (size_t)n
                                                        : sizeof buf - 1);
}

/* ------------------------------------------------------------------ */
/*  Tiny line reader                                                   */
/* ------------------------------------------------------------------ */

static ssize_t
read_line(char *buf, size_t cap_)
{
    size_t i = 0;
    char ch;
    ssize_t n;

    while (i + 1 < cap_) {
        n = read(tty_fd, &ch, 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return 0;
        if (ch == '\r' || ch == '\n') {
            (void)write(tty_fd, "\r\n", 2);
            break;
        }
        if (ch == 0x7f || ch == 0x08) {     /* DEL / BS — quick win */
            if (i > 0) {
                i--;
                (void)write(tty_fd, "\b \b", 3);
            }
            continue;
        }
        buf[i++] = ch;
        (void)write(tty_fd, &ch, 1);   /* local echo */
    }
    buf[i] = '\0';
    return (ssize_t)i;
}

/* ------------------------------------------------------------------ */
/*  Command parsing                                                    */
/* ------------------------------------------------------------------ */

#define USH_MAX_ARGS 16

static int
parse_line(char *line, char *argv[USH_MAX_ARGS + 1], int *bg)
{
    int argc = 0;
    char *p  = line;
    size_t len = strlen(line);

    *bg = 0;
    /* Trim trailing space + detect '&'. */
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t'))
        line[--len] = '\0';
    if (len > 0 && line[len - 1] == '&') {
        *bg = 1;
        line[--len] = '\0';
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t'))
            line[--len] = '\0';
    }

    while (*p && argc < USH_MAX_ARGS) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if (*p) *p++ = '\0';
    }
    argv[argc] = NULL;
    return argc;
}

/* ------------------------------------------------------------------ */
/*  Job-control spawn                                                  */
/* ------------------------------------------------------------------ */

#define USH_MAX_STAGES 8

/*
 * #904: cut argv at each "|" into the commands of a pipeline, each ending
 * with the NULL that takes its bar's place.  Returns how many, or -1 for an
 * empty one ("| b", "a |", "a | | b") or more than USH_MAX_STAGES.
 */
static int
split_pipeline(char *argv[], char **stage[USH_MAX_STAGES])
{
    int n = 0, i;

    stage[n++] = argv;
    for (i = 0; argv[i] != NULL; i++) {
        if (strcmp(argv[i], "|") != 0)
            continue;
        argv[i] = NULL;
        if (n == USH_MAX_STAGES)
            return -1;
        stage[n++] = &argv[i + 1];
    }
    for (i = 0; i < n; i++)
        if (stage[i][0] == NULL)
            return -1;
    return n;
}

/*
 * Run the commands of a pipeline, a task each, started with posix_spawn()
 * (#1165), in one process group, the first command's: the stdin of each but
 * the first on the read end of the pipe before it, the stdout of each but the
 * last on the write end of the pipe after it, and the group the terminal's
 * foreground while it runs.  A command alone is a pipeline of one.
 *
 * A fork child did all that in itself before its execve(), and a command was
 * two tasks: the copy of the shell, then its image.  A spawn is one, and
 * each of those steps is the spawn's: the group an attribute, set before the
 * child runs; SIGINT, SIGQUIT and SIGTSTP, which the shell ignores (#397),
 * set back to their default by another; the pipe ends file actions; and, for
 * a foreground job's first command, the terminal given to its group by the
 * child's tcsetpgrp action before its main().  The shell gives it the
 * terminal once more after starting the job, as it always did, and the
 * action is what keeps the first command from reading it before then, from
 * the background, where SIGTTIN would stop it.
 *
 * #904: the shell closes its copy of each pipe end as soon as the children
 * that use it have theirs.  A write end left open here is a writer that the
 * reader waits for, at end of file, for ever; a read end left open is a
 * reader that keeps the writer from EPIPE once the last command has gone.
 */
static void
run_pipeline(char **stage[], int n, int bg)
{
    pid_t pid[USH_MAX_STAGES];
    pid_t pgid      = 0;
    pid_t pgid_self = getpid();
    int   in        = -1;          /* the read end of the pipe before stage i */
    int   fds[2], i, k, r, status;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t          attr;
    sigset_t                   dfl;

    (void)sigemptyset(&dfl);
    (void)sigaddset(&dfl, SIGINT);
    (void)sigaddset(&dfl, SIGQUIT);
    (void)sigaddset(&dfl, SIGTSTP);

    for (i = 0; i < n; i++) {
        fds[0] = fds[1] = -1;
        if (i < n - 1 && pipe(fds) != 0) {
            printf("ush: pipe failed errno=%d\n", errno);
            break;
        }
        (void)posix_spawn_file_actions_init(&fa);
        (void)posix_spawnattr_init(&attr);
        /* First, while tty_fd is still the shell's own descriptor. */
        if (!bg && i == 0)
            (void)posix_spawn_file_actions_addtcsetpgrp_np(&fa, tty_fd);
        if (in >= 0) {
            (void)posix_spawn_file_actions_adddup2(&fa, in, 0);
            (void)posix_spawn_file_actions_addclose(&fa, in);
        }
        if (fds[1] >= 0) {
            (void)posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
            (void)posix_spawn_file_actions_addclose(&fa, fds[1]);
            (void)posix_spawn_file_actions_addclose(&fa, fds[0]);
        }
        (void)posix_spawnattr_setpgroup(&attr, pgid);
        (void)posix_spawnattr_setsigdefault(&attr, &dfl);
        (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP |
                                              POSIX_SPAWN_SETSIGDEF);
        r = posix_spawn(&pid[i], stage[i][0], &fa, &attr, stage[i],
                        (char *const[]){ NULL });
        (void)posix_spawn_file_actions_destroy(&fa);
        (void)posix_spawnattr_destroy(&attr);
        if (r != 0) {
            printf("ush: posix_spawn(%s) failed errno=%d\n", stage[i][0], r);
            if (fds[0] >= 0) {
                (void)close(fds[0]);
                (void)close(fds[1]);
            }
            break;
        }

        /* The group is the first command's; the shell's copies go. */
        if (i == 0)
            pgid = pid[0];
        if (in >= 0)
            (void)close(in);
        if (fds[1] >= 0)
            (void)close(fds[1]);
        in = fds[0];
    }
    if (in >= 0)                   /* the stage after it was never started */
        (void)close(in);
    if (i == 0)
        return;
    if (bg) {
        tty_msg("[bg] pid=%d\r\n", (int)pgid);
        return;
    }
    (void)tcsetpgrp(tty_fd, pgid);
    for (k = 0; k < i; k++) {
        status = 0;
        (void)waitpid(pid[k], &status, 0);
        tty_msg("ush: pid=%d exit=0x%x\r\n", (int)pid[k], status);
    }
    (void)tcsetpgrp(tty_fd, pgid_self);
}

/* ------------------------------------------------------------------ */
/*  Main loop                                                          */
/* ------------------------------------------------------------------ */

int
main(int argc, char **argv)
{
    char  line[USH_LINE_MAX];
    char *parts[USH_MAX_ARGS + 1];
    int   n, bg;
    int   rstatus;
    int   target_vt = 0;

    /* argv[1], when present, is the VT surface to bind (#365 phase 3):
     * the virtual_terminal_server passes it so this shell lands on a
     * specific virtual terminal. */
    if (argc > 1 && argv[1] != NULL)
        target_vt = atoi(argv[1]);

    if (ush_setup(target_vt) < 0) {
        printf("ush: setup failed, exiting\n");
        return 1;
    }
    (void)write(tty_fd, USH_BANNER, strlen(USH_BANNER));

    for (;;) {
        /* Reap finished background jobs before prompting: without this
         * every "&" child that exited or was killed stays a zombie
         * holding its proc pid slot, and a long session walls the whole
         * system at PROC_MAX_TASKS spawns (the kill x fork storm hit
         * the 256 wall at iteration ~254 every run). */
        while (waitpid(-1, &rstatus, WNOHANG) > 0)
            ;

        (void)write(tty_fd, USH_PROMPT, strlen(USH_PROMPT));
        ssize_t r = read_line(line, sizeof line);
        if (r < 0)  { printf("ush: read error\n"); break; }
        if (r == 0) continue;

        n = parse_line(line, parts, &bg);
        if (n == 0) continue;

        if (strcmp(parts[0], "exit") == 0 || strcmp(parts[0], "quit") == 0)
            break;

        if (strcmp(parts[0], "shutdown") == 0 ||
            strcmp(parts[0], "halt")     == 0 ||
            strcmp(parts[0], "poweroff") == 0 ||
            strcmp(parts[0], "reboot")   == 0 ||
            strcmp(parts[0], "restart")  == 0) {
            int reboot = (strcmp(parts[0], "reboot") == 0 ||
                          strcmp(parts[0], "restart") == 0);
            int rc = 0;
            kern_return_t kr;

            printf("ush: requesting %s...\n", reboot ? "reboot" : "shutdown");
            if (__uros_proc_port == MACH_PORT_NULL) {
                printf("ush: proc_server unavailable\n");
                continue;
            }
            kr = proc_shutdown(__uros_proc_port,
                               reboot ? PROC_SHUTDOWN_REBOOT
                                      : PROC_SHUTDOWN_HALT,
                               &rc);
            /* On success host_reboot does not return; reaching here is
             * itself the error path. */
            printf("ush: proc_shutdown returned kr=%d rc=%d\n",
                   (int)kr, rc);
            continue;
        }

        /* "kill [-SIG] pid..." — send a signal by pid.  Default SIGTERM;
         * "kill -9 <pid>" is the direct trigger for proc's SIGKILL ->
         * task_terminate() path (used to exercise the #380 cross-CPU
         * stop of a task busy-spinning on another CPU). */
        if (strcmp(parts[0], "kill") == 0) {
            int sig = SIGTERM;
            int ai  = 1;

            if (n >= 2 && parts[1][0] == '-') {
                sig = atoi(parts[1] + 1);
                ai  = 2;
            }
            if (ai >= n) {
                printf("usage: kill [-SIG] pid...\n");
                continue;
            }
            for (; ai < n; ai++) {
                int pid = atoi(parts[ai]);
                if (kill(pid, sig) != 0)
                    printf("ush: kill %d (sig %d) failed errno=%d\n",
                           pid, sig, errno);
                else
                    printf("ush: sent sig %d to pid %d\n", sig, pid);
            }
            continue;
        }

        char **stage[USH_MAX_STAGES];
        int    nstages = split_pipeline(parts, stage);
        int    s;

        if (nstages < 0) {
            printf("ush: an empty command, or more than %d, in a pipeline\n",
                   USH_MAX_STAGES);
            continue;
        }
        for (s = 0; s < nstages; s++)
            if (stage[s][0][0] != '/')
                break;
        if (s < nstages) {
            printf("ush: only absolute paths supported (got \"%s\")\n",
                   stage[s][0]);
            continue;
        }
        run_pipeline(stage, nstages, bg);
    }

    printf("ush: bye\n");
    return 0;
}
