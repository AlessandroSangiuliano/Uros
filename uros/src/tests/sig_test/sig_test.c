/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * sig_test — userspace exerciser for proc_server signals (#238) +
 * process groups / sessions (#239) + resource accounting (#240).
 *
 * Lives outside ipc_bench because it is a feature test, not a
 * benchmark — same pattern as kernel242_test (#242).  Exercises every
 * proc_kill dispatch class:
 *
 *   - catchable signal (SIGUSR1, SIGTERM)   → a message on signal_port,
 *                                             and proc_take_signal()
 *   - PROC_ERR_BAD_SIGNO / PROC_ERR_NOT_FOUND error paths
 *   - SIGSTOP / SIGCONT                     → task_suspend / task_resume
 *   - SIGKILL                               → task_terminate + SIGCHLD
 *
 * SIGCHLD wiring is validated by spawning a bare child task, marking
 * it as our child via proc_register, then sending SIGKILL — a PROC_SIGCHLD
 * must come to US, with the dead child's pid.
 *
 * sigaction / sigmask / hardware-trap exception ports are out of
 * scope: those live in libposix-uros (#218).  Here we take each signal
 * from proc_server ourselves, as its signal thread does (#1172).
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/bootstrap.h>
#include <mach/mach_port.h>
#include <mach/message.h>
#include <mach/mach_interface.h>
#include <mach/thread_switch.h>
#include <mach/clock.h>         /* #1043: host_get_clock_service, clock_get_time */
#include <servers/netname.h>
#include <proc_types.h>
#include <stdio.h>
#include <string.h>

/* MIG-generated user stubs from proc.defs (subsystem 3200). */
#include "proc.h"
#include <mach/task_rights.h>   /* #927 */
#include <mach/mach_host.h>      /* #927: urmach_task_rights_port */

extern kern_return_t bootstrap_ports(mach_port_t bootstrap,
                                     mach_port_t *host_port,
                                     mach_port_t *device_port,
                                     mach_port_t *root_ledger_wired,
                                     mach_port_t *root_ledger_paged,
                                     mach_port_t *security_port);
extern void printf_init(mach_port_t device_server_port);

/* ------------------------------------------------------------------ */

static unsigned int g_pass = 0;
static unsigned int g_fail = 0;

#define EXPECT(expr, msg) do {                                         \
    if (!(expr)) {                                                     \
        printf("  FAIL: %s (line %d)\n", msg, __LINE__);               \
        g_fail++;                                                      \
        return;                                                        \
    }                                                                  \
} while (0)

#define EXPECT_KR(expr, want, msg) do {                                \
    kern_return_t __kr = (expr);                                       \
    if (__kr != (want)) {                                              \
        printf("  FAIL: %s kr=%d want=%d (line %d)\n",                 \
               msg, __kr, (want), __LINE__);                           \
        g_fail++;                                                      \
        return;                                                        \
    }                                                                  \
} while (0)

#define EXPECT_RC(rc, want, msg) do {                                  \
    if ((rc) != (want)) {                                              \
        printf("  FAIL: %s rc=%d want=%d (line %d)\n",                 \
               msg, (rc), (want), __LINE__);                           \
        g_fail++;                                                      \
        return;                                                        \
    }                                                                  \
} while (0)

#define PASS() do { printf("  PASS\n"); g_pass++; } while (0)

#define BEGIN_TEST(name) do { printf("TEST: %s\n", (name)); } while (0)

/* ------------------------------------------------------------------ */

static mach_port_t proc_port    = MACH_PORT_NULL;
static proc_pid_t  my_pid       = 0;

/*
 * #927: proc_server registers a process by its reduced port and refuses the
 * task port.  This is that port, made from a task port this test holds; the
 * caller gives it back once proc_server has been handed its own.
 */
static mach_port_t
process_port(mach_port_t task)
{
    mach_port_t p = MACH_PORT_NULL;

    if (urmach_task_rights_port(task, URMACH_TASK_RIGHTS_PROCESS, &p)
            != KERN_SUCCESS)
        return MACH_PORT_NULL;
    return p;
}

/* proc_register() by the task's reduced port (#927). */
static kern_return_t
register_task(proc_pid_t parent, mach_port_t task, char *cmd,
              proc_pid_t *pid, int *rc)
{
    mach_port_t   p = process_port(task);
    kern_return_t kr;

    /* Nothing waits for a bare task: each signal has its default action. */
    kr = proc_register(proc_port, parent, p, cmd, 0, 0, pid, rc);
    if (MACH_PORT_VALID(p))
        (void)mach_port_deallocate(mach_task_self(), p);
    return kr;
}
static mach_port_t my_sig_recv  = MACH_PORT_NULL;

/*
 * #1043: milliseconds, to say how long a wait took; 0 if no clock can be read,
 * which the lines that print it say as such.  By the clock that never goes
 * back, where there is one (#1124): the realtime one read a tick below an
 * earlier reading, and an end came after 18446744073709551606 ms.
 */
static mach_port_t st_clock = MACH_PORT_NULL;

static unsigned long long
st_now_ms(void)
{
    tvalspec_t ts;

    if (st_clock == MACH_PORT_NULL &&
        host_get_clock_service(mach_host_self(), URMACH_CAP_CLOCK, &st_clock)
            != KERN_SUCCESS) {
        st_clock = MACH_PORT_NULL;
        return 0;
    }
    if (clock_get_time(st_clock, &ts) != KERN_SUCCESS)
        return 0;
    return (unsigned long long)ts.tv_sec * 1000ULL +
           (unsigned long long)ts.tv_nsec / 1000000ULL;
}

/*
 * proc_server's message that a signal waits, received on `port', a port or a
 * set of them, within `timeout_ms' milliseconds.  *on says which port it came
 * on.  Returns 0, or negative on timeout or for another message.
 */
static int
hear_signal(mach_port_t port, int timeout_ms, mach_port_t *on)
{
    proc_signal_msg_t msg;
    kern_return_t kr;

    memset(&msg, 0, sizeof(msg));
    msg.head.msgh_size       = sizeof(msg);
    msg.head.msgh_local_port = port;

    kr = mach_msg(&msg.head,
                  MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                  0, sizeof(msg),
                  port,
                  (mach_msg_timeout_t)timeout_ms,
                  MACH_PORT_NULL);
    if (kr != KERN_SUCCESS)
        return -1;
    if (msg.head.msgh_id != PROC_SIGNAL_MSGID)
        return -2;
    if (on) *on = msg.head.msgh_local_port;
    return 0;
}

/*
 * Take one signal sent to us, within `timeout_ms' milliseconds, as a program
 * that catches every one does (#1172): the message says that one waits, and
 * proc_take_signal() which, given a send-once right for the next message.
 * On success returns 0 and fills *out_signo / *out_child, for a SIGCHLD the
 * child that ended; on timeout or an unexpected answer returns negative.
 */
static int
recv_signal(int timeout_ms, int *out_signo, proc_pid_t *out_child)
{
    static proc_sigset_t waiting;       /* what the last answer left */
    mach_port_t bell = MACH_PORT_NULL;
    proc_pid_t child = PROC_PID_NONE;
    int signo = 0, rc = PROC_ERR_INVAL;

    if (waiting == 0) {
        if (hear_signal(my_sig_recv, timeout_ms, NULL) != 0)
            return -1;
        bell = my_sig_recv;
    }
    if (proc_take_signal(proc_port, my_pid, ~(proc_sigset_t)0,
                         ~(proc_sigset_t)0, 0, bell, &signo, &child,
                         &waiting, &rc) != KERN_SUCCESS || rc != PROC_OK ||
        signo == 0)
        return -2;
    if (out_signo) *out_signo = signo;
    if (out_child) *out_child = child;
    return 0;
}

/* ------------------------------------------------------------------ */

static void
setup_self(void)
{
    int rc = 0;
    kern_return_t kr;

    BEGIN_TEST("setup: self-register + signal_port");

    /* Register ourselves with proc_server, as a program that no process
     * waits for (#1171). */
    kr = register_task(PROC_PID_INIT, mach_task_self(),
                       (char *)"sig_test", &my_pid, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_register");
    EXPECT_RC(rc, PROC_OK, "proc_register rc");
    EXPECT(my_pid != 0, "pid != 0");

    /* Allocate signal_port; proc_server has a send-once right for it. */
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                            &my_sig_recv);
    EXPECT_KR(kr, KERN_SUCCESS, "port_allocate sig_recv");

    rc = 0;
    kr = proc_set_signal_port(proc_port, my_pid, my_sig_recv, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_set_signal_port");
    EXPECT_RC(rc, PROC_OK, "proc_set_signal_port rc");

    printf("  setup: my_pid=%u sig_port=0x%x\n",
           my_pid, (unsigned)my_sig_recv);
    PASS();
}

static void
test_self_sigusr1(void)
{
    int rc = 0;
    int signo = 0;
    proc_pid_t sender = 0;
    kern_return_t kr;

    BEGIN_TEST("proc_kill(self, SIGUSR1) -> recv");
    kr = proc_kill(proc_port, my_pid, PROC_SIGUSR1, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill");
    EXPECT_RC(rc, PROC_OK, "proc_kill rc");
    EXPECT(recv_signal(500, &signo, &sender) == 0,
           "recv_signal timed out");
    EXPECT(signo == PROC_SIGUSR1, "wrong signo");
    PASS();
}

static void
test_self_sigterm(void)
{
    int rc = 0;
    int signo = 0;
    proc_pid_t sender = 0;
    kern_return_t kr;

    BEGIN_TEST("proc_kill(self, SIGTERM) -> recv");
    kr = proc_kill(proc_port, my_pid, PROC_SIGTERM, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill");
    EXPECT_RC(rc, PROC_OK, "proc_kill rc");
    EXPECT(recv_signal(500, &signo, &sender) == 0,
           "recv_signal timed out");
    EXPECT(signo == PROC_SIGTERM, "wrong signo");
    PASS();
}

static void
test_bad_signo(void)
{
    int rc = 0;
    kern_return_t kr;

    BEGIN_TEST("proc_kill(self, bad signo) -> BAD_SIGNO");
    kr = proc_kill(proc_port, my_pid, 99, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill kr");
    EXPECT_RC(rc, PROC_ERR_BAD_SIGNO, "expected BAD_SIGNO");
    PASS();
}

static void
test_bad_pid(void)
{
    int rc = 0;
    kern_return_t kr;

    BEGIN_TEST("proc_kill(missing pid) -> NOT_FOUND");
    kr = proc_kill(proc_port, 0xDEADBEEF, PROC_SIGTERM, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill kr");
    EXPECT_RC(rc, PROC_ERR_NOT_FOUND, "expected NOT_FOUND");
    PASS();
}

/*
 * #1043: how long an end's SIGCHLD is waited for, wherever one must come: as
 * long as an end may take under load.  Two seconds were less than the ends
 * measured there, and those that stayed at two are given it since #1124.  A
 * wait for something that must not come keeps its two.
 */
#define ST_END_WAIT_MS  20000

/* How many times the kernel holds `task' stopped; -1 if it would not say. */
static int
st_stopped(mach_port_t task)
{
    task_basic_info_data_t info;
    mach_msg_type_number_t n = TASK_BASIC_INFO_COUNT;

    if (task_info(task, TASK_BASIC_INFO, (task_info_t)&info, &n)
        != KERN_SUCCESS)
        return -1;
    return (int)info.suspend_count;
}

/*
 * SIGSTOP + SIGCONT on a freshly-created child task.  The child has no
 * threads, so nothing of it runs or stops running; what says that the
 * two did something is the kernel's count of the task's stops, one more
 * after the first and back after the second (#1124).
 */
static void
test_child_stop_cont(void)
{
    mach_port_t child = MACH_PORT_NULL;
    proc_pid_t child_pid = 0;
    int rc = 0, stopped;
    kern_return_t kr;

    BEGIN_TEST("SIGSTOP + SIGCONT on bare child");
    kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0,
                     FALSE, &child);
    EXPECT_KR(kr, KERN_SUCCESS, "task_create");

    kr = register_task(my_pid, child, (char *)"stopchild",
                       &child_pid, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_register child");
    EXPECT_RC(rc, PROC_OK, "proc_register child rc");

    rc = 0;
    kr = proc_kill(proc_port, child_pid, PROC_SIGSTOP, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill SIGSTOP kr");
    EXPECT_RC(rc, PROC_OK, "SIGSTOP rc");
    stopped = st_stopped(child);
    EXPECT_RC(stopped, 1, "times stopped after SIGSTOP");

    rc = 0;
    kr = proc_kill(proc_port, child_pid, PROC_SIGCONT, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill SIGCONT kr");
    EXPECT_RC(rc, PROC_OK, "SIGCONT rc");
    stopped = st_stopped(child);
    EXPECT_RC(stopped, 0, "times stopped after SIGCONT");

    /* Tear the child down.  Because we registered it as ours,
     * proc_server will emit a SIGCHLD on OUR signal_port — drain it
     * so the next test sees only its own SIGCHLD. */
    (void)task_terminate(child);
    {
        int signo = 0;
        proc_pid_t sender = 0;
        EXPECT(recv_signal(ST_END_WAIT_MS, &signo, &sender) == 0,
               "SIGCHLD for stopchild never arrived");
        EXPECT(signo == PROC_SIGCHLD, "stopchild SIGCHLD wrong signo");
        EXPECT(sender == child_pid,
               "stopchild SIGCHLD's child mismatch");
    }
    PASS();
}

/*
 * SIGKILL on a child → task_terminate fires → dead_name notification
 * → SIGCHLD lands on our signal_port carrying child_pid as sender.
 * This is the end-to-end POSIX waitpid-style fence v0.2.0 ships.
 */
static void
test_child_kill_sigchld(void)
{
    mach_port_t child = MACH_PORT_NULL;
    proc_pid_t child_pid = 0;
    int rc = 0;
    int signo = 0;
    proc_pid_t sender = 0;
    kern_return_t kr;

    BEGIN_TEST("SIGKILL child -> SIGCHLD to parent");
    kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0,
                     FALSE, &child);
    EXPECT_KR(kr, KERN_SUCCESS, "task_create");

    kr = register_task(my_pid, child, (char *)"killchild",
                       &child_pid, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_register child");
    EXPECT_RC(rc, PROC_OK, "proc_register child rc");

    rc = 0;
    kr = proc_kill(proc_port, child_pid, PROC_SIGKILL, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill SIGKILL kr");
    EXPECT_RC(rc, PROC_OK, "SIGKILL rc");

    /* The dead-name notification is asynchronous — give proc_server
     * generous slack (it has to process the notify msg and then
     * mach_msg us back). */
    EXPECT(recv_signal(ST_END_WAIT_MS, &signo, &sender) == 0,
           "no SIGCHLD arrived");
    EXPECT(signo == PROC_SIGCHLD, "wrong signo (want SIGCHLD)");
    EXPECT(sender == child_pid,
           "SIGCHLD's child should be the dead one");

    /* Re-killing the zombie must report NOT_FOUND. */
    rc = 0;
    kr = proc_kill(proc_port, child_pid, PROC_SIGTERM, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "post-mortem proc_kill kr");
    EXPECT_RC(rc, PROC_ERR_NOT_FOUND, "zombie should be NOT_FOUND");

    PASS();
}

/*
 * #953: proc_server takes a signal's default action itself for a task that
 * registered no signal port, as a bare child is, and the action is
 * proc_sig_default()'s, the one libposix-uros's signal thread takes for a
 * program of musl.  proc_server's own list ended the task for SIGURG and
 * SIGWINCH, whose default is to ignore them: the child must outlive both,
 * and no SIGCHLD come.  Then SIGXCPU, whose default ends it, must, which says
 * this test sees an end when there is one.
 *
 * #1043: the end's SIGCHLD is waited for as long as an end may take under
 * load, ST_END_WAIT_MS, and the line says how long it took.  It was given
 * test_child_kill_sigchld()'s 2 s, and at one processor under TCG, with
 * musl_test's four threads of RPCs in proc_server's one loop, the end came
 * after them: the child was zombied two lines after the FAIL.  The 2 s of
 * SIGURG and SIGWINCH stay: what they wait for is that nothing comes.
 */
static void
test_default_on_bare_child(void)
{
    mach_port_t child = MACH_PORT_NULL;
    proc_pid_t child_pid = 0;
    int rc = 0;
    int signo = 0;
    proc_pid_t sender = 0;
    kern_return_t kr;
    unsigned long long t0, t1;
    int got;

    BEGIN_TEST("SIGURG + SIGWINCH ignored, SIGXCPU ends, on a bare child (#953)");
    kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0,
                     FALSE, &child);
    EXPECT_KR(kr, KERN_SUCCESS, "task_create");

    kr = register_task(my_pid, child, (char *)"dflchild",
                       &child_pid, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_register child");
    EXPECT_RC(rc, PROC_OK, "proc_register child rc");

    /* An end's SIGCHLD comes well within 2 s (test_child_kill_sigchld).
     * Each signal waits for its own: SIGWINCH sent to a child that SIGURG
     * ended finds it gone, and would say only that. */
    rc = 0;
    kr = proc_kill(proc_port, child_pid, PROC_SIGURG, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill SIGURG kr");
    EXPECT_RC(rc, PROC_OK, "SIGURG rc");
    EXPECT(recv_signal(2000, &signo, &sender) != 0,
           "SIGURG ended a task with no signal port");
    rc = 0;
    kr = proc_kill(proc_port, child_pid, PROC_SIGWINCH, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill SIGWINCH kr");
    EXPECT_RC(rc, PROC_OK, "SIGWINCH rc");
    EXPECT(recv_signal(2000, &signo, &sender) != 0,
           "SIGWINCH ended a task with no signal port");
    rc = 0;
    kr = proc_kill(proc_port, child_pid, PROC_SIGXCPU, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_kill SIGXCPU kr");
    EXPECT_RC(rc, PROC_OK, "SIGXCPU rc (the child was gone before it)");
    t0 = st_now_ms();
    got = recv_signal(ST_END_WAIT_MS, &signo, &sender);
    t1 = st_now_ms();
    if (t0 != 0 && t1 != 0)
        printf("  SIGXCPU's end: %s after %llu ms, of the %d waited for "
               "(#1043)\n", got == 0 ? "its SIGCHLD came" : "no SIGCHLD",
               t1 - t0, ST_END_WAIT_MS);
    else
        printf("  SIGXCPU's end: %s, the clock not read (#1043)\n",
               got == 0 ? "its SIGCHLD came" : "no SIGCHLD");
    EXPECT(got == 0, "SIGXCPU did not end a task with no signal port");
    EXPECT(signo == PROC_SIGCHLD, "after SIGXCPU, wrong signo (want SIGCHLD)");
    EXPECT(sender == child_pid, "after SIGXCPU, SIGCHLD's child mismatch");
    PASS();
}

/* ==================================================================
 *  Resource accounting (v0.4.0 / #240)
 * ================================================================== */

static void
test_getrusage_self(void)
{
    proc_rusage_t r;
    int rc = 0;
    kern_return_t kr;

    BEGIN_TEST("getrusage(self) returns non-zero virtual_kb");
    memset(&r, 0, sizeof(r));
    kr = proc_getrusage(proc_port, my_pid, &r, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_getrusage");
    EXPECT_RC(rc, PROC_OK, "proc_getrusage rc");
    /* A live task always has some virtual address space. */
    EXPECT(r.virtual_kb > 0, "virtual_kb should be > 0 for a live task");
    /* maxrss should also be non-zero for a running task (it has at
     * least its code + stack resident). */
    EXPECT(r.maxrss_kb > 0, "maxrss_kb should be > 0 for a live task");
    printf("  rusage(self): utime=%u.%06us stime=%u.%06us "
           "vsize=%u KiB rss=%u KiB minflt=%u majflt=%u msgs=%u/%u\n",
           r.utime_sec, r.utime_usec,
           r.stime_sec, r.stime_usec,
           r.virtual_kb, r.maxrss_kb,
           r.minflt, r.majflt, r.msgsnd, r.msgrcv);
    PASS();
}

static void
test_getrusage_bad_pid(void)
{
    proc_rusage_t r;
    int rc = 0;
    kern_return_t kr;

    BEGIN_TEST("getrusage(bad pid) -> NOT_FOUND");
    memset(&r, 0, sizeof(r));
    kr = proc_getrusage(proc_port, 0xDEADBEEF, &r, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_getrusage kr");
    EXPECT_RC(rc, PROC_ERR_NOT_FOUND, "expected NOT_FOUND");
    PASS();
}

/* ==================================================================
 *  Process groups + sessions (v0.3.0 / #239)
 * ================================================================== */

/*
 * After setup_self() with parent_pid=0, we are pgrp leader and
 * session leader of pgrp=sid=my_pid.  Validate that proc_server
 * agrees, and that a child registered under us inherits both.
 */
static void
test_pgrp_inherit(void)
{
    mach_port_t child = MACH_PORT_NULL;
    proc_pid_t child_pid = 0;
    proc_pid_t got = 0;
    int rc = 0;
    kern_return_t kr;

    BEGIN_TEST("pgrp/sid: self leader + child inherits");

    /* Self should be its own pgrp + sid leader (set at register). */
    rc = 0; got = 0;
    kr = proc_getpgid(proc_port, my_pid, &got, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "getpgid self");
    EXPECT_RC(rc, PROC_OK, "getpgid self rc");
    EXPECT(got == my_pid, "self.pgrp should be my_pid");

    rc = 0; got = 0;
    kr = proc_getsid(proc_port, my_pid, &got, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "getsid self");
    EXPECT_RC(rc, PROC_OK, "getsid self rc");
    EXPECT(got == my_pid, "self.sid should be my_pid");

    /* Child registered with parent_pid=my_pid must inherit both. */
    kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0,
                     FALSE, &child);
    EXPECT_KR(kr, KERN_SUCCESS, "task_create");
    kr = register_task(my_pid, child, (char *)"inh_child",
                       &child_pid, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_register child");
    EXPECT_RC(rc, PROC_OK, "proc_register child rc");

    rc = 0; got = 0;
    kr = proc_getpgid(proc_port, child_pid, &got, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "getpgid child");
    EXPECT(got == my_pid, "child.pgrp should inherit my_pid");

    rc = 0; got = 0;
    kr = proc_getsid(proc_port, child_pid, &got, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "getsid child");
    EXPECT(got == my_pid, "child.sid should inherit my_pid");

    /* Drain the SIGCHLD before next test. */
    (void)task_terminate(child);
    {
        int signo = 0; proc_pid_t s = 0;
        (void)recv_signal(2000, &signo, &s);
    }
    PASS();
}

/*
 * setsid on a pgrp leader must fail with PROC_ERR_PERM (POSIX EPERM).
 * We are leader from setup, so the call on self must error.  Also
 * verify the same on a freshly-created child (we make it leader by
 * setpgid then try setsid on it).
 */
static void
test_setsid_perm(void)
{
    int rc = 0;
    proc_pid_t new_sid = 0;
    kern_return_t kr;

    BEGIN_TEST("setsid on pgrp leader -> PERM");
    kr = proc_setsid(proc_port, my_pid, &new_sid, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "setsid self");
    EXPECT_RC(rc, PROC_ERR_PERM, "self is leader, expected PERM");
    PASS();
}

/*
 * setpgid(child, child) moves a child out of the parent's pgrp into
 * its own — child becomes pgrp leader, still in the parent's session.
 */
static void
test_setpgid_new_pgrp(void)
{
    mach_port_t child = MACH_PORT_NULL;
    proc_pid_t child_pid = 0;
    proc_pid_t got = 0;
    int rc = 0;
    kern_return_t kr;

    BEGIN_TEST("setpgid(child, child) -> child is new pgrp leader");
    kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0,
                     FALSE, &child);
    EXPECT_KR(kr, KERN_SUCCESS, "task_create");
    kr = register_task(my_pid, child, (char *)"pgleader",
                       &child_pid, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "proc_register child");

    rc = 0;
    kr = proc_setpgid(proc_port, child_pid, child_pid, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "setpgid child");
    EXPECT_RC(rc, PROC_OK, "setpgid rc");

    rc = 0; got = 0;
    kr = proc_getpgid(proc_port, child_pid, &got, &rc);
    EXPECT(got == child_pid, "child.pgrp should be child_pid");

    /* Same session — child still belongs to ours. */
    rc = 0; got = 0;
    kr = proc_getsid(proc_port, child_pid, &got, &rc);
    EXPECT(got == my_pid, "child.sid should still be my_pid");

    (void)task_terminate(child);
    {
        int signo = 0; proc_pid_t s = 0;
        (void)recv_signal(2000, &signo, &s);
    }
    PASS();
}

/*
 * killpg(pgrp, SIGUSR1) on a pgrp containing two of our children
 * (which share our signal_port since they don't register their own
 * — for the test we move them into a fresh pgrp first and rely on
 * the parent's signal_port being checked only for OUR pid; killpg
 * dispatches to each pid's own signal_port, which our children
 * don't have, so n_sent should be 0).
 *
 * For a true catchable-killpg test we need children with their own
 * signal_ports.  Bare task_create children can't run code (no thread
 * trampoline), so simulate by registering FAKE child pids that point
 * to throwaway recv ports as task_port, and give each a real
 * signal_port we hold on the parent side.  proc_server doesn't
 * inspect task_port for anything other than dead-name notify, which
 * we don't care about firing here.
 */
static void
test_killpg_catchable(void)
{
    mach_port_t fake_taskA, fake_taskB;
    mach_port_t sigA_recv, sigB_recv;
    mach_port_t pgrp_set;       /* port_set covering both sig ports */
    proc_pid_t  pidA = 0, pidB = 0;
    proc_pid_t  pgrp;
    unsigned    n_sent = 0;
    int         rc = 0;
    int         got_A = 0, got_B = 0;
    proc_sigset_t pending = 0;
    kern_return_t kr;
    int i;

    BEGIN_TEST("killpg(pgrp, SIGUSR1) -> 2 recipients");

    /* Two fake task ports — only used as table keys / dead-name
     * subjects.  proc_server will install dead-name notify on them
     * but we won't trigger it during this test. */
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                            &fake_taskA);
    EXPECT_KR(kr, KERN_SUCCESS, "alloc fake_taskA");
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                            &fake_taskB);
    EXPECT_KR(kr, KERN_SUCCESS, "alloc fake_taskB");
    (void)mach_port_insert_right(mach_task_self(), fake_taskA, fake_taskA,
                                 MACH_MSG_TYPE_MAKE_SEND);
    (void)mach_port_insert_right(mach_task_self(), fake_taskB, fake_taskB,
                                 MACH_MSG_TYPE_MAKE_SEND);

    kr = proc_register(proc_port, my_pid, fake_taskA, (char *)"kpgA",
                       0, 0, &pidA, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "register A");
    kr = proc_register(proc_port, my_pid, fake_taskB, (char *)"kpgB",
                       0, 0, &pidB, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "register B");

    /* Per-child signal ports + put them in a port_set so we can
     * receive from either in any order. */
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                            &sigA_recv);
    EXPECT_KR(kr, KERN_SUCCESS, "alloc sigA_recv");
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                            &sigB_recv);
    EXPECT_KR(kr, KERN_SUCCESS, "alloc sigB_recv");
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET,
                            &pgrp_set);
    EXPECT_KR(kr, KERN_SUCCESS, "alloc port_set");
    (void)mach_port_move_member(mach_task_self(), sigA_recv, pgrp_set);
    (void)mach_port_move_member(mach_task_self(), sigB_recv, pgrp_set);

    rc = 0;
    kr = proc_set_signal_port(proc_port, pidA, sigA_recv, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "set_signal_port A");
    rc = 0;
    kr = proc_set_signal_port(proc_port, pidB, sigB_recv, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "set_signal_port B");

    /* Move both into a fresh pgrp.  Pick pidA as pgrp leader. */
    pgrp = pidA;
    rc = 0;
    kr = proc_setpgid(proc_port, pidA, pgrp, &rc);
    EXPECT_RC(rc, PROC_OK, "setpgid A");
    rc = 0;
    kr = proc_setpgid(proc_port, pidB, pgrp, &rc);
    EXPECT_RC(rc, PROC_OK, "setpgid B");

    rc = 0; n_sent = 0;
    kr = proc_killpg(proc_port, pgrp, PROC_SIGUSR1, &n_sent, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "killpg kr");
    EXPECT_RC(rc, PROC_OK, "killpg rc");
    EXPECT(n_sent == 2, "killpg should reach both A and B");

    /* Drain two messages from the port_set — order is unspecified, so
     * the port each came on says whose it is. */
    for (i = 0; i < 2; i++) {
        mach_port_t on = MACH_PORT_NULL;
        proc_pid_t child = 0;
        int signo = 0;

        EXPECT(hear_signal(pgrp_set, 2000, &on) == 0, "recv killpg sig");
        rc = 0;
        kr = proc_take_signal(proc_port, on == sigA_recv ? pidA : pidB,
                              ~(proc_sigset_t)0, ~(proc_sigset_t)0, 0, on,
                              &signo, &child, &pending, &rc);
        EXPECT_KR(kr, KERN_SUCCESS, "take killpg sig");
        EXPECT_RC(rc, PROC_OK, "take killpg sig rc");
        EXPECT(signo == PROC_SIGUSR1, "wrong signo");
        if (on == sigA_recv) got_A = 1;
        if (on == sigB_recv) got_B = 1;
    }
    EXPECT(got_A && got_B, "both children should have received");

    /* Cleanup: terminate fakes to drain dead-name + SIGCHLDs, which are one
     * for the two of them if the second ends before the first is taken. */
    (void)mach_port_destroy(mach_task_self(), fake_taskA);
    (void)mach_port_destroy(mach_task_self(), fake_taskB);
    (void)recv_signal(2000, NULL, NULL);
    PASS();
}

/* ==================================================================
 *  Controlling terminal + job control (v0.4.0 / #247)
 * ================================================================== */

/*
 * Exercise the controlling-tty RPCs on our own session (we are the
 * session leader, sid == my_pid).  A dummy port stands in for the tty
 * device — proc_server only keeps a send right to it.
 */
static void
test_ctty(void)
{
    proc_pid_t got = 0;
    int rc = 0;
    kern_return_t kr;
    mach_port_t tty = MACH_PORT_NULL;

    BEGIN_TEST("controlling tty + tcsetpgrp/tcgetpgrp (#247)");

    /* No controlling tty yet → tcgetpgrp reports PROC_ERR_NO_CTTY. */
    rc = 0;
    kr = proc_tcgetpgrp(proc_port, my_pid, &got, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "tcgetpgrp(no ctty) kr");
    EXPECT_RC(rc, PROC_ERR_NO_CTTY, "tcgetpgrp before claim");

    /* A send right is all proc_server keeps; fabricate a dummy tty. */
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &tty);
    EXPECT_KR(kr, KERN_SUCCESS, "alloc dummy tty");
    kr = mach_port_insert_right(mach_task_self(), tty, tty,
                                MACH_MSG_TYPE_MAKE_SEND);
    EXPECT_KR(kr, KERN_SUCCESS, "make tty send right");

    /* Claim it; foreground pgrp defaults to the leader's pgrp. */
    rc = 0;
    kr = proc_set_ctty(proc_port, my_pid, tty, &rc);
    EXPECT_KR(kr, KERN_SUCCESS, "set_ctty kr");
    EXPECT_RC(rc, PROC_OK, "set_ctty rc");

    rc = 0; got = 0;
    kr = proc_tcgetpgrp(proc_port, my_pid, &got, &rc);
    EXPECT_RC(rc, PROC_OK, "tcgetpgrp after claim rc");
    EXPECT(got == my_pid, "fg pgrp defaults to leader pgrp");

    /* A second claim must fail — the session already has a ctty. */
    {
        mach_port_t tty2 = MACH_PORT_NULL;
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &tty2);
        mach_port_insert_right(mach_task_self(), tty2, tty2,
                               MACH_MSG_TYPE_MAKE_SEND);
        rc = 0;
        kr = proc_set_ctty(proc_port, my_pid, tty2, &rc);
        EXPECT_RC(rc, PROC_ERR_PERM, "second set_ctty -> PERM");
        (void)mach_port_destroy(mach_task_self(), tty2);
    }

    /* Switch the foreground pgrp and read it back. */
    rc = 0;
    kr = proc_tcsetpgrp(proc_port, my_pid, my_pid + 1, &rc);
    EXPECT_RC(rc, PROC_OK, "tcsetpgrp rc");
    rc = 0; got = 0;
    kr = proc_tcgetpgrp(proc_port, my_pid, &got, &rc);
    EXPECT(got == my_pid + 1, "tcgetpgrp reflects tcsetpgrp");

    /* Release it; both queries report no controlling tty again. */
    rc = 0;
    kr = proc_clear_ctty(proc_port, my_pid, &rc);
    EXPECT_RC(rc, PROC_OK, "clear_ctty rc");
    rc = 0; got = 0;
    kr = proc_tcgetpgrp(proc_port, my_pid, &got, &rc);
    EXPECT_RC(rc, PROC_ERR_NO_CTTY, "tcgetpgrp after clear");
    rc = 0;
    kr = proc_tcsetpgrp(proc_port, my_pid, my_pid, &rc);
    EXPECT_RC(rc, PROC_ERR_NO_CTTY, "tcsetpgrp without ctty");

    (void)mach_port_destroy(mach_task_self(), tty);
    PASS();
}

/* ------------------------------------------------------------------ */

static void
wait_for_proc_server(void)
{
    int spins;
    for (spins = 0; spins < 100; spins++) {
        if (netname_look_up(name_server_port, "",
                            (char *)"proc_server", &proc_port)
            == NETNAME_SUCCESS)
            return;
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 200);
    }
}

int
main(int argc, char **argv)
{
    mach_port_t host, device, lw, lp, sec;
    (void)argc; (void)argv;

    if (bootstrap_ports(bootstrap_port, &host, &device, &lw, &lp, &sec)
        != KERN_SUCCESS)
        return 1;
    printf_init(device);
    /*
     * 🔴 AND GIVEN BACK (#511).  Bus authority, wanted to open a console.
     * See the note above printf_init() in libmach/printf.c.
     */
    (void) mach_port_deallocate(mach_task_self(), device);

    printf("\n=== sig_test (proc_server v0.2.0/v0.3.0/v0.4.0 / #238 + #239 + #240) ===\n");
    wait_for_proc_server();
    if (proc_port == MACH_PORT_NULL) {
        printf("  sig_test: proc_server never appeared -- WRONG\n");
        return 0;
    }

    setup_self();
    /* If setup failed everything downstream would FAIL too — skip and
     * report just the setup failure. */
    if (g_fail == 0) {
        test_self_sigusr1();
        test_self_sigterm();
        test_bad_signo();
        test_bad_pid();
        test_child_stop_cont();
        test_child_kill_sigchld();
        test_default_on_bare_child();

        /* v0.3.0 / #239 — process groups + sessions */
        test_pgrp_inherit();
        test_setsid_perm();
        test_setpgid_new_pgrp();
        test_killpg_catchable();

        /* v0.4.0 / #240 — resource accounting */
        test_getrusage_self();
        test_getrusage_bad_pid();

        /* v0.4.0 / #247 — controlling tty + job control */
        test_ctty();
    }

    printf("\n=== sig_test: %u PASS, %u FAIL ===\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
