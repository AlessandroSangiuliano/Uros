/*
 * libposix-uros — POSIX signal personality (#252 / Phase 4).
 *
 * proc_server (v0.2.0, #238) owns the bookkeeping: proc_kill carries out
 * the uncatchable signals with task_terminate / task_suspend / task_resume,
 * and keeps the catchable ones, one bit each, until their process's program
 * takes them (#1172).  Everything POSIX-visible — the sigaction table,
 * sigprocmask state, the SA_HANDLER invocation — is the client's
 * responsibility, and this is that client.
 *
 * Flow at task startup (__uros_signals_init, called from
 * __uros_libc_init):
 *
 *     1. Look up the "proc_server" port via netname (with retry —
 *        stage-1 servers race against proc_server starting up).
 *     2. proc_register(PROC_PID_INIT, mach_task_self(), name) to
 *        obtain our pid.
 *     3. Take the mask and the ignored signals that the maker of this
 *        image left it (posix_exec_fds.c), if it was exec'd or spawned.
 *     4. Allocate a Mach receive right (signal_port), and give
 *        proc_server a send-once right for it via proc_set_signal_port:
 *        from there on every signal sent to us waits for us to take it,
 *        and a proc_signal_msg_t on this port says that one has come.
 *     5. pthread_create a detached handler thread running
 *        __uros_sig_loop (so it gets a real musl TCB / valid %gs).
 *
 * Flow on every catchable signal:
 *
 *     signal handler thread loops on mach_msg(signal_port), and at that
 *     message asks proc_server for the signals, one after the other
 *     (proc_take_signal), saying which some thread has unblocked, which
 *     have a handler and which are ignored.  proc_server drops the ignored
 *     ones and carries out the default actions; for a caught one this thread
 *     calls sa_handler, and gives a send-once right for the next message.
 *     A signal every thread of the program blocks waits in proc_server
 *     until one unblocks it (#1169).
 *
 * Out of scope (Phase 4b+):
 *   - Hardware traps via Mach exception ports (SIGSEGV/SIGFPE/SIGBUS)
 *   - SA_RESTART on syscall interruption
 *   - sigsuspend / sigwait / sigtimedwait / sigqueue
 *   - The handler run on the thread the signal is for, which a handler
 *     interrupts, its mask and stack: it runs on the signal thread (#1170)
 *
 * Author: Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * License: MIT
 */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/mach_port.h>
#include <mach/message.h>
#include <mach/mach_interface.h>
#include <mach/thread_status.h>
#include <mach/thread_switch.h>
#include <mach/mach_syscalls.h>          /* syscall_thread_switch */
#include <mach_init.h>
#include <servers/netname.h>

#include "proc_types.h"
#include "proc.h"
#include "internal.h"                    /* #927: __uros_process_port */
#include <mach/task_rights.h>            /* #927 */
#include <mach/mach_host.h>               /* #927: urmach_task_rights_port */

#include "uros/libposix.h"

/* #934: below, used by the handler thread above them. */
void __uros_die_of_signal(int signo) __attribute__((noreturn));
void __uros_stop_self(int signo);
void __uros_record_signal_death(int signo);

/* ------------------------------------------------------------------ */
/* State                                                              */
/* ------------------------------------------------------------------ */

/*
 * Per-process sigaction table.  Indices are PROC_SIG* numbers (Linux
 * i386 layout — matches what musl-side sigaction passes in).
 */
static struct sigaction  __sig_actions[PROC_NSIG];
static int               __sig_initialised;

/*
 * #1169: the calling thread's signal mask, in musl's struct pthread
 * (src/internal/uros_main_thread.c): the kernel set rt_sigprocmask() hands
 * over, eight bytes, bit n - 1 for signal n.  POSIX gives each thread its
 * own, and the word this file kept for the process was every thread's: a
 * thread's pthread_sigmask() changed them all, and the application signals
 * musl's __pthread_exit() blocks in a thread that ends stayed blocked in the
 * process for good.
 */
extern unsigned long *__uros_thread_sigmask(void);

#define SIG_BIT(signo)   PROC_SIGBIT(signo)
#define SIG_SENT         (SIG_BIT(PROC_NSIG) - 1)   /* 1 to PROC_NSIG - 1 */

/*
 * #1169: for each signal, how many threads of the program have it unblocked
 * -- which the signal thread asks before it delivers a signal sent to the
 * process: POSIX keeps one pending while every thread blocks it, which
 * proc_server does (#1172), and nothing here has a copy of what it keeps.
 * Each change of a mask counts as it is made (__uros_sigprocmask()),
 * and nothing else needs to: a thread is made with every application signal
 * blocked, its maker's mask as musl's pthread_create() blocks them all
 * (pthread_create.c, Uros), and it ends with them all blocked, by musl's
 * __pthread_exit().  The first thread starts with every signal unblocked, one
 * for each here; a fork child counts its own thread alone
 * (__uros_sig_fork_child()).  The signal thread and the exceptions thread
 * block every signal, and count for none.  A count, and not a walk of the
 * threads: the walk was under musl's thread list lock, which fork() holds
 * across its RPC to proc_server, and proc_server, sending a SIGCHLD to a
 * port the waiting signal thread had let fill, waited for good in its turn.
 */
static int               __sig_unblocked_by[PROC_NSIG] =
    { [1 ... PROC_NSIG - 1] = 1 };

/* `bits', bit n - 1 for signal n, changed in one thread's mask: by +1 or -1.
 * Answers the ones that no thread had unblocked before. */
static proc_sigset_t
sig_count(proc_sigset_t bits, int by)
{
    proc_sigset_t from_none = 0;

    while (bits) {
        int s = __builtin_ctz(bits) + 1;

        bits &= bits - 1;
        if (__atomic_fetch_add(&__sig_unblocked_by[s], by,
                               __ATOMIC_SEQ_CST) == 0)
            from_none |= SIG_BIT(s);
    }
    return from_none;
}

/* Has some thread of the program `signo' unblocked? */
static int
sig_unblocked_anywhere(int signo)
{
    return __atomic_load_n(&__sig_unblocked_by[signo], __ATOMIC_SEQ_CST) > 0;
}

static void sig_wait_delivered(int look);
static void sig_block_all_here(void);

/* proc_server handle + our own pid + signal_port we own. */
mach_port_t              __uros_proc_port    = MACH_PORT_NULL;
proc_pid_t               __uros_my_pid       = 0;
static mach_port_t       __sig_port          = MACH_PORT_NULL;

/*
 * The signal that the signal thread has taken from proc_server and not finished
 * with, or 0, for a thread that has just unblocked it (sig_unblocked()) and for
 * one that execs (__uros_sig_exec_begin()).  The lock is held as proc_server is
 * asked, never as a handler runs.
 */
static pthread_mutex_t   __sig_take_lock     = PTHREAD_MUTEX_INITIALIZER;
static int               __sig_taken;

/*
 * #1044: how far the signal thread has got, by marks.  A thread that has sent
 * its own process a signal takes the next mark, __sig_mark_next, and queues
 * it on __sig_port behind the signal: a message of its own, SIG_MARK_MSGID.
 * A port's queue keeps the order messages came in, and proc_server had the
 * signal, and had sent its message if none was on its way, before it
 * answered.  The signal thread, at that message, takes every signal that
 * proc_server has, so when it passes the mark into __sig_mark_done the signal
 * has been finished with -- its handler run, its default action taken, or
 * dropped.  A thread that has unblocked a signal that waited does the same,
 * and asks with its mark that they be looked for: no message comes for that
 * one (#1172).  A higher mark passed says the same of a lower one: it was taken
 * later, and queued after the lower one's signal.  The port's own counts
 * cannot say it: a message handed to a receiver that has not yet run is
 * counted both as taken and as still on the port (urmach_port_message_taken,
 * #881), and a wait on their sum waited for one message too many, for ever.
 * __sig_thread names the signal thread, and __sig_thread_up says there is one:
 * a thread that waits for a mark needs that thread, and must not be it.  Both
 * are set by spawn_handler_thread() as soon as pthread_create() has made it,
 * before it may have run: a mark queued then waits on the port for it, behind
 * the signal.  Set by the thread alone, as it began, they said there was none
 * to a forked child that signalled itself before its new thread had run, and
 * its first kill() returned before the signal was delivered.  The thread sets
 * them as well, for a handler it runs before its maker has.
 */
#define SIG_MARK_MSGID   (PROC_SIGNAL_MSGID + 1044)

typedef struct {
    mach_msg_header_t    head;
    natural_t            mark;
    natural_t            look;      /* for signals that no message says */
} sig_mark_msg_t;

static pthread_mutex_t   __sig_done_lock     = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    __sig_done_cond     = PTHREAD_COND_INITIALIZER;
static natural_t         __sig_mark_next;
static natural_t         __sig_mark_done;
static pthread_t         __sig_thread;
static int               __sig_thread_up;

/* ------------------------------------------------------------------ */
/* netname retry — proc_server may not yet be visible on first probe. */
/* ------------------------------------------------------------------ */

static kern_return_t
lookup_proc_server(mach_port_t *out)
{
    mach_port_t name_port = name_server_port;
    kern_return_t kr = KERN_FAILURE;
    int spins;

    /* MIG name_t is a fixed-size char[80] in/out string buffer; pass
     * properly sized local arrays to satisfy the (strict) overflow
     * checks gcc emits at -Wstringop-overflow. */
    char host[80] = "";
    char serv[80] = "proc_server";

    if (name_port == MACH_PORT_NULL)
        return KERN_INVALID_ARGUMENT;

    for (spins = 0; spins < 200; spins++) {
        kr = netname_look_up(name_port, host, serv, out);
        if (kr == NETNAME_SUCCESS)
            return KERN_SUCCESS;
        (void)syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 50);
    }
    return kr;
}

/* ------------------------------------------------------------------ */
/* Handler thread bottom — invoked from sig_thread_main (pthread)     */
/* ------------------------------------------------------------------ */

/* A signal's handler, as it stands (__uros_sigaction()). */
static void (*sig_handler(int signo))(int)
{
    return __atomic_load_n(&__sig_actions[signo].sa_handler, __ATOMIC_SEQ_CST);
}

/*
 * The handler of a signal that proc_server gave this program as caught, run
 * -- or what its action is by now: another thread may have changed it since
 * proc_server was told.
 */
static void
sig_act(int signo)
{
    void (*h)(int) = sig_handler(signo);
    if (h == SIG_IGN)
        return;
    if (h == SIG_DFL) {
        /*
         * #953: proc_server's answer for the ones it acts on, too
         * (proc_types.h).  This thread had a list of its own, and
         * dropped the eight signals it left out, whose default ends the
         * process: a program of musl went on through SIGXCPU or SIGSYS.
         */
        switch (proc_sig_default(signo)) {
        case PROC_SIG_DFL_TERM:
            __uros_die_of_signal(signo);
            break;      /* unreachable */
        case PROC_SIG_DFL_STOP:
            /*
             * #934: stopped, as SIGSTOP stops it, with this signal's
             * number for the parent's WSTOPSIG.  The stop is proc_server's
             * to make: it suspends the task, this thread with it, and the
             * reply comes when a SIGCONT resumes it.  The signal was
             * dropped here, so a program of musl went on through ^Z.
             */
            __uros_stop_self(signo);
            break;
        default:        /* PROC_SIG_DFL_IGN */
            break;
        }
        return;
    }

    /* SA_SIGINFO is best-effort in Phase 4 — we don't fill siginfo_t. */
    h(signo);

    /*
     * #1169: what the handler did to this thread's mask ends with it, as
     * POSIX puts a handler's mask back as it returns: this thread blocks
     * every signal, so that it is never one that has a signal unblocked.
     */
    sig_block_all_here();
}

/* #1169: the signals that some thread of the program has unblocked. */
static proc_sigset_t
sig_ready(void)
{
    proc_sigset_t ready = 0;

    for (int s = 1; s < PROC_NSIG; s++)
        if (sig_unblocked_anywhere(s))
            ready |= SIG_BIT(s);
    return ready;
}

/* The signals that have a handler, and the ones at SIG_IGN. */
static void
sig_actions_now(proc_sigset_t *caught, proc_sigset_t *ignored)
{
    *caught = 0;
    *ignored = 0;
    for (int s = 1; s < PROC_NSIG; s++) {
        void (*h)(int) = sig_handler(s);

        if (h == SIG_IGN)
            *ignored |= SIG_BIT(s);
        else if (h != SIG_DFL)
            *caught |= SIG_BIT(s);
    }
}

/* proc_server has recorded a signal as the process's end (#1172): it ends. */
static void
sig_end_task(void)
{
    (void)task_terminate(mach_task_self());
    for (;;)
        ;
}

/*
 * #1172: the signals sent to the process, taken from proc_server one after the
 * other, until none is left that some thread has unblocked; the others stay
 * pending there (#1169).  `rung' at proc_server's message, for which it used
 * the right that it had: it is given another.  One at a time, so that a
 * handler that execs leaves the ones after it to its new image, and a second
 * of one whose handler runs is a new one.
 *
 * #1169: a thread that unblocks a signal once the counts have been looked at
 * here asks for it itself (sig_unblocked()).
 */
static void
sig_take_all(int rung)
{
    mach_port_t   bell = rung ? __sig_port : MACH_PORT_NULL;
    proc_sigset_t ready, caught, ignored, pending;
    int           signo;

    do {
        proc_pid_t child = PROC_PID_NONE;       /* for a siginfo_t (#1170) */
        int        rc = PROC_ERR_INVAL;

        signo = 0;
        pending = 0;
        pthread_mutex_lock(&__sig_take_lock);
        ready = sig_ready();
        sig_actions_now(&caught, &ignored);
        (void)proc_take_signal(__uros_proc_port, __uros_my_pid, ready, caught,
                               ignored, bell, &signo, &child, &pending, &rc);
        __sig_taken = signo;
        pthread_mutex_unlock(&__sig_take_lock);
        bell = MACH_PORT_NULL;

        if (rc == PROC_SIGNAL_ENDS)
            sig_end_task();
        if (signo != 0) {
            sig_act(signo);
            pthread_mutex_lock(&__sig_take_lock);
            __sig_taken = 0;
            pthread_mutex_unlock(&__sig_take_lock);
        }
    } while ((pending & ready) != 0);           /* a stop came first, too */
}

/* #1044: a mark has come through: every message queued before it is done. */
static void
sig_mark_passed(natural_t mark)
{
    pthread_mutex_lock(&__sig_done_lock);
    if ((int)(mark - __sig_mark_done) > 0)
        __sig_mark_done = mark;
    pthread_cond_broadcast(&__sig_done_cond);
    pthread_mutex_unlock(&__sig_done_lock);
}

void
__uros_sig_loop(void)
{
    struct {
        union {
            proc_signal_msg_t  sig;
            sig_mark_msg_t     mark;            /* #1044 */
            mach_msg_header_t  head;
        }                  m;
        char               pad[64];     /* room for full trailer */
    } buf;

    pthread_mutex_lock(&__sig_done_lock);
    __sig_thread = pthread_self();
    __sig_thread_up = 1;
    pthread_mutex_unlock(&__sig_done_lock);

    for (;;) {
        kern_return_t kr = mach_msg(&buf.m.head,
                                    MACH_RCV_MSG,
                                    0,                  /* send size */
                                    sizeof(buf),        /* recv max */
                                    __sig_port,
                                    MACH_MSG_TIMEOUT_NONE,
                                    MACH_PORT_NULL);
        if (kr != KERN_SUCCESS)
            continue;
        if (buf.m.head.msgh_id == SIG_MARK_MSGID) {
            if (buf.m.mark.look)
                sig_take_all(0);
            sig_mark_passed(buf.m.mark.mark);
        } else if (buf.m.head.msgh_id == PROC_SIGNAL_MSGID) {
            sig_take_all(1);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Thread bootstrap                                                   */
/* ------------------------------------------------------------------ */

/*
 * pthread entry trampoline (#259): __uros_sig_loop() is `void(void)`
 * and never returns.  Running the handler thread as a real pthread —
 * instead of a raw thread_create_running with a hand-set i386 state —
 * gives it a proper musl TCB: %gs resolves to its own thread pointer,
 * so the stack canary (%gs:0x14) and any libc the dispatched user
 * handler touches (errno, locale, stdio locks) work.  The old raw
 * thread ran with %gs=USER_DS, which left those reads pointing at low
 * linear addresses — fine only while page 0 happened to be mapped.
 */
static void *
sig_thread_main(void *arg)
{
    (void)arg;
    __uros_sig_loop();
    return 0;       /* unreachable */
}

/*
 * #1169: a thread of this library's own, the signal thread or the exceptions
 * thread, detached, with every signal blocked from its first instruction: no
 * thread of the program's, it must not count as one that has a signal
 * unblocked.  A new thread starts with its maker's mask (pthread_create()), so
 * the maker blocks them all while it makes it.
 */
int
__uros_internal_thread(pthread_t *th, void *(*fn)(void *))
{
    pthread_attr_t attr;
    sigset_t       all, was;
    int            rc;

    if (pthread_attr_init(&attr) != 0)
        return EAGAIN;
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    sigfillset(&all);
    (void)pthread_sigmask(SIG_BLOCK, &all, &was);
    rc = pthread_create(th, &attr, fn, NULL);
    (void)pthread_sigmask(SIG_SETMASK, &was, NULL);
    (void)pthread_attr_destroy(&attr);
    return rc;
}

static kern_return_t
spawn_handler_thread(void)
{
    pthread_t      th;

    /* Detached: the signal thread runs for the life of the task and is
     * never joined. */
    int rc = __uros_internal_thread(&th, sig_thread_main);
    if (rc != 0)
        return KERN_RESOURCE_SHORTAGE;

    /* #1044: there is a signal thread from here on, whether or not it has
     * run yet: a kill() of this process waits for its mark. */
    pthread_mutex_lock(&__sig_done_lock);
    __sig_thread = th;
    __sig_thread_up = 1;
    pthread_mutex_unlock(&__sig_done_lock);
    return KERN_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Init                                                               */
/* ------------------------------------------------------------------ */

/*
 * From here on this program takes its own signals: proc_server has a send-once
 * right for its port, and there is a thread that receives on it.  What waited
 * for it is pending from now, before its first line runs: the ones that it was
 * exec'd or spawned with blocked, or that came to a fork child as it started
 * (#1200, #1201).  Answers 0, or -1 if there is no port or no thread.
 */
static int
take_signals_here(void)
{
    int rc = PROC_ERR_INVAL;

    /* A fresh receive right.  In a forked child, the parent's __sig_port name
     * was CoW'd but refers to nothing in the child's IPC space — overwrite
     * it. */
    __sig_port = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                           &__sig_port) != KERN_SUCCESS)
        return -1;
    if (proc_set_signal_port(__uros_proc_port, __uros_my_pid, __sig_port,
                             &rc) == KERN_SUCCESS && rc == PROC_OK &&
        spawn_handler_thread() == KERN_SUCCESS)
        return 0;
    (void)mach_port_mod_refs(mach_task_self(), __sig_port,
                             MACH_PORT_RIGHT_RECEIVE, -1);
    __sig_port = MACH_PORT_NULL;
    return -1;
}

void
__uros_signals_init(void)
{
    int rc;
    kern_return_t kr;

    if (__sig_initialised)
        return;
    __sig_initialised = 1;

    /*
     * Phase 5b (#255): re-entrant entry for fork().  The child task
     * already has __uros_my_pid (set by parent via vm_write before
     * thread_create_running) and __uros_proc_port (inherited send
     * right) populated; in that case we skip the netname lookup +
     * proc_register and pick up at the signal_port allocation.
     * First-time callers come in with __uros_my_pid == 0 and run
     * the full path.
     */
    int is_post_fork = (__uros_my_pid != 0
                        && __uros_proc_port != MACH_PORT_NULL);

    if (!is_post_fork) {
        /*
         * 0. Initialise table: every signal defaults to SIG_DFL -- in a new
         * process alone (#1169).  A fork child keeps its parent's actions,
         * as POSIX has it: they are this process's memory, which the fork
         * copied as it stood, the handlers' addresses good here as there.
         * The mask is the thread's (__uros_thread_sigmask()): empty in a new
         * process's first thread, and in a fork child the forking thread's,
         * which musl's fork() has put back to the one its caller had
         * (src/process/fork.c) before it runs the child handler that brings
         * us here.  The signal thread made below starts with it as its own.
         */
        for (int i = 0; i < PROC_NSIG; i++)
            __sig_actions[i].sa_handler = SIG_DFL;

        /*
         * And the mask and the signals to ignore that an exec or a
         * posix_spawn() left this image, before it takes a signal: it took
         * them once it had its port, and one that came between found a
         * program that blocked and ignored nothing (#1201).
         */
        extern void __uros_absorb_signal_state(void);
        __uros_absorb_signal_state();

        /* 1. Resolve proc_server. */
        kr = lookup_proc_server(&__uros_proc_port);
        if (kr != KERN_SUCCESS)
            return;     /* leave SIG_DFL everywhere; signals won't fire */

        /* 2. Self-register to obtain a pid.  proc_register's cmd_t arg
         * is MIG-declared as a fixed-size char[128]; size the local
         * buffer accordingly so gcc's stringop-overflow analyser
         * doesn't complain. */
        char cmd_name[128] = "musl-task";
        mach_port_t me = MACH_PORT_NULL;
        rc = PROC_ERR_INVAL;
        /* #927: by this task's reduced port, never its task port. */
        if (__uros_process_port(mach_task_self(), &me) == KERN_SUCCESS) {
            /* Nothing waits for one that is nobody's child: it starts with
             * every signal at its default, and nobody waits for its end
             * (#1171).  One that was exec'd or spawned has a pid, and what
             * its maker said stands. */
            (void)proc_register(__uros_proc_port, PROC_PID_INIT,
                                me, cmd_name, 0, 0, &__uros_my_pid, &rc);
            (void)mach_port_deallocate(mach_task_self(), me);
        }
        if (rc != PROC_OK)
            return;

        /*
         * #292: register the post-fork reinit as a pthread_atfork CHILD
         * handler.  musl's fork() runs child handlers from __fork_handler()
         * AFTER _Fork()/__post_Fork() has reset the thread list to single-
         * threaded.  Running __uros_post_fork_init (which spawns the signal
         * handler pthread) inline in __uros_fork's child path instead ran it
         * BEFORE that reset — fine while __uros_clone was a weak -ENOSYS
         * no-op, but as soon as the real __uros_clone is linked the spawn
         * walked musl's still-CoW'd (parent) thread list and corrupted it,
         * breaking fork()+execve().  Registering here (main task only, once)
         * defers the reinit to the correct point.
         */
        extern void __uros_post_fork_init(void);
        (void)pthread_atfork(NULL, NULL, __uros_post_fork_init);
    }

    /*
     * 3 to 5.  A program that cannot take its own leaves them to proc_server:
     * each signal has its default action, and none waits for a thread that is
     * not there.
     */
    if (take_signals_here() != 0)
        (void)proc_set_signal_port(__uros_proc_port, __uros_my_pid,
                                   MACH_PORT_NULL, &rc);

    /* 6. Hardware exception path (#253 / Phase 4b). */
    extern void __uros_exceptions_init(void);
    __uros_exceptions_init();
}

/*
 * Phase 5b (#255): the child path of fork() calls this from
 * posix_fork.c after task_create + state restore have landed it back
 * in user code.  Clears __sig_initialised so the next __uros_signals_init
 * actually re-runs (otherwise the early `if (__sig_initialised)` would
 * short-circuit it), then runs the re-entrant init path above.
 */
void
__uros_post_fork_init(void)
{
    /* libmach_core caches a few port-name globals (the reply port,
     * mach_task_self_) that are valid in the parent's IPC space but
     * mean nothing in the child's freshly-created one.  Reset before
     * we attempt any MIG RPC. */
    mach_task_self_init();

    /*
     * #1044: a new port, that no mark has been queued on.  The lock may have
     * been the parent's signal thread's when the parent forked: made again.
     */
    (void)pthread_mutex_init(&__sig_done_lock, NULL);
    (void)pthread_cond_init(&__sig_done_cond, NULL);
    __sig_mark_next = 0;
    __sig_mark_done = 0;

    __sig_initialised = 0;
    __uros_signals_init();
}

/*
 * Phase 5b (#255): record an exit code with proc_server.  Called by
 * handlers.c's SYS_exit / SYS_exit_group path just before
 * task_terminate; the dead-name handler then fires
 * proc_exit_msg_t with the value waitpid's W_EXITCODE picks up.
 */
void
__uros_record_exit_code(int status)
{
    if (__uros_proc_port == MACH_PORT_NULL || __uros_my_pid == 0)
        return;
    int rc = 0;
    (void)proc_set_exit_code(__uros_proc_port,
                             __uros_my_pid, status, &rc);
}

/*
 * #934: record a death by signal `signo' as one.  It was recorded as the
 * exit code 128 + signo, which an exit(128 + signo) also records, so a
 * parent took exit(130) for a death by SIGINT.  PROC_EXIT_SIGNALED tells
 * proc_server which it is.
 */
void
__uros_record_signal_death(int signo)
{
    __uros_record_exit_code(PROC_EXIT_SIGNALED | (signo & 0x7f));
}

/* A signal's default action ended the process: say so, and end.  Not
 * through exit_group(), whose handler would record an exit over it. */
void
__uros_die_of_signal(int signo)
{
    __uros_record_signal_death(signo);
    (void)task_terminate(mach_task_self());
    for (;;)
        ;
}

/* A stop signal's default action (#934): proc_server stops this process. */
void
__uros_stop_self(int signo)
{
    int rc = 0;

    if (__uros_proc_port == MACH_PORT_NULL || __uros_my_pid == 0)
        return;
    (void)proc_stop(__uros_proc_port, __uros_my_pid, signo, &rc);
}

/* ------------------------------------------------------------------ */
/* Public POSIX surface — called by handlers.c via the syscall path   */
/* ------------------------------------------------------------------ */

/*
 * The rt_sigaction syscall carries the *kernel* sigaction ABI, which is
 * not the POSIX struct: musl passes a `struct k_sigaction` — handler,
 * flags, restorer, then a 2-word mask, 20 bytes on i386 — while the table
 * above holds `struct sigaction`, 140 bytes (its sigset_t alone is 128).
 *
 * Treating the incoming pointer as a POSIX struct therefore wrote 140
 * bytes into the caller's 20-byte buffer when `old` was requested: a
 * 120-byte stack smash over musl's own frame that destroyed the return
 * address, so the first signal()/sigaction() in a process jumped to a
 * junk address (eip=0x0).  Nothing used this path until a shell had to
 * ignore SIGINT (#397), which is why it stayed latent this long.
 *
 * Convert field by field in both directions instead.
 */
struct uros_k_sigaction {
    void        (*handler)(int);
    unsigned long flags;
    void        (*restorer)(void);
    unsigned      mask[2];
};

/*
 * #1169: a pending signal that is set to be ignored is dropped, where it is
 * kept (#1172): one that this program has yet to be told of, too.
 */
static void
sig_discard(int signo)
{
    const proc_sigset_t bit = SIG_BIT(signo);
    proc_sigset_t       pending = 0;
    proc_pid_t          child = PROC_PID_NONE;
    int                 none = 0, rc = PROC_ERR_INVAL;

    if (__uros_proc_port != MACH_PORT_NULL && __uros_my_pid != 0)
        (void)proc_take_signal(__uros_proc_port, __uros_my_pid, bit, 0, bit,
                               MACH_PORT_NULL, &none, &child, &pending, &rc);
}

int
__uros_sigaction(int signo, const void *act_, void *old_)
{
    const struct uros_k_sigaction *act = act_;
    struct uros_k_sigaction       *old = old_;
    struct sigaction              *slot;

    if (signo <= 0 || signo >= PROC_NSIG)
        return -EINVAL;
    if (signo == PROC_SIGKILL || signo == PROC_SIGSTOP)
        return -EINVAL;

    slot = &__sig_actions[signo];

    if (old) {
        old->handler  = slot->sa_handler;
        old->flags    = (unsigned long)slot->sa_flags;
        old->restorer = 0;
        memcpy(old->mask, &slot->sa_mask, sizeof old->mask);
    }
    if (act) {
        void (*h)(int) = act->handler;

        /*
         * The handler last, and in one store: the signal thread reads it at
         * any moment.  The whole slot was cleared first, and a signal that a
         * program caught before and after found it at SIG_DFL between.
         */
        slot->sa_flags = (int)act->flags;
        memcpy(&slot->sa_mask, act->mask, sizeof act->mask);
        __atomic_store_n(&slot->sa_handler, h, __ATOMIC_SEQ_CST);
        /*
         * #1169: a pending signal set to SIG_IGN, or to SIG_DFL when its
         * default is to ignore it, is dropped, blocked or not (POSIX's
         * sigaction()).
         */
        if (h == SIG_IGN || (h == SIG_DFL &&
                             proc_sig_default(signo) == PROC_SIG_DFL_IGN))
            sig_discard(signo);
    }
    return 0;
}

/*
 * rt_sigprocmask carries the *kernel* sigset: eight bytes on both targets,
 * two words on i386 and one on x86-64 -- musl passes exactly _NSIG/8 bytes
 * and hands us that size in the fourth argument.  Each thread keeps those
 * eight bytes as its mask (#1169).  The POSIX sigset_t is 128 bytes, so
 * declaring the parameters as sigset_t read and wrote 128 bytes through
 * pointers to 8-byte objects: the .rodata masks behind musl's
 * __block_all_sigs / __block_app_sigs, and a struct field on the new
 * thread's stack in pthread_create.  Nothing consulted the resulting
 * garbage (it lands above bit 31 and PROC_NSIG is 32), but it is the
 * same aliasing that made rt_sigaction smash musl's frame in #397 — and
 * the two declarations of this function disagreed across translation
 * units, so the compiler could never say so.  Convert explicitly.
 */
#define UROS_K_SIGSET_BYTES 8
#define UROS_K_SIGSET_WORDS (UROS_K_SIGSET_BYTES / sizeof(unsigned long))
#define UROS_K_WORD_BITS    (8 * sizeof(unsigned long))

/* Signal n's bit, n - 1, taken out of a kernel set. */
static void
k_sigset_del(unsigned long *words, int signo)
{
    unsigned bit = (unsigned)signo - 1;

    words[bit / UROS_K_WORD_BITS] &= ~(1UL << (bit % UROS_K_WORD_BITS));
}

/*
 * #1165: the signal state a posix_spawn() hands its child, bit n - 1 for
 * signal n: its mask, and the signals at SIG_IGN.  And the child's taking of
 * it, once __uros_signals_init() has set the defaults: the mask it was
 * handed, when it was handed one, and SIG_IGN for each signal it keeps
 * ignored.  An exec keeps a caught signal at its default and an ignored one
 * ignored; a spawn's POSIX_SPAWN_SETSIGDEF takes some out of the second set
 * first.  The mask is the calling thread's, the kernel set's eight bytes
 * that __uros_sigprocmask() below reads and changes (#1169): the spawning
 * thread's, and in the child its first thread's.  SIGKILL and SIGSTOP are
 * never taken.  An exec keeps the signals pending, too, which a spawn, a fork
 * and an exec in one, starts without (#1169): proc_server has them, and they
 * are its pid's (#1200).
 */
void
__uros_sig_snapshot(uint64_t *mask, uint64_t *ignored)
{
    uint64_t m = 0, ig = 0;

    memcpy(&m, __uros_thread_sigmask(), sizeof m);
    for (int s = 1; s < PROC_NSIG; s++)
        if (__sig_actions[s].sa_handler == SIG_IGN)
            ig |= 1ULL << (s - 1);
    *mask    = m;
    *ignored = ig;
}

/*
 * #1201: what a fork child does with a signal, for proc_server, which keeps
 * the ones sent to it until it takes its own: it catches and blocks what its
 * parent does, and ignores what that ignores.  `mask' is the one its thread
 * has as _Fork() returns there, the caller's (src/process/_Fork.c), or NULL
 * for the mask that this thread has now.
 */
void
__uros_sig_fork_sets(const void *mask, unsigned *held, unsigned *ignored)
{
    proc_sigset_t caught, ign, blocked;

    memcpy(&blocked, mask != NULL ? mask : (const void *)__uros_thread_sigmask(),
           sizeof blocked);
    sig_actions_now(&caught, &ign);
    *held    = blocked | caught;
    *ignored = ign;
}

int __uros_sigprocmask(int how, const void *set_, void *old_,
                       unsigned setsize);

void
__uros_sig_inherit(int has_mask, uint64_t mask, uint64_t ignored)
{
    const uint64_t never = (1ULL << (PROC_SIGKILL - 1)) |
                           (1ULL << (PROC_SIGSTOP - 1));

    if (has_mask) {
        /* #1169: through __uros_sigprocmask(), which counts the change */
        unsigned long words[UROS_K_SIGSET_WORDS];

        mask &= ~never;
        memcpy(words, &mask, sizeof words);
        (void)__uros_sigprocmask(SIG_SETMASK, words, NULL, UROS_K_SIGSET_BYTES);
    }
    ignored &= ~never;
    for (int s = 1; s < PROC_NSIG; s++)
        if ((ignored >> (s - 1)) & 1) {
            memset(&__sig_actions[s], 0, sizeof __sig_actions[s]);
            __sig_actions[s].sa_handler = SIG_IGN;
        }
}

/* The signals pending for this process, asked of proc_server, which has them
 * (#1172). */
static proc_sigset_t
sig_pending_now(void)
{
    proc_sigset_t pending = 0;
    proc_pid_t    child = PROC_PID_NONE;
    int           none = 0, rc = PROC_ERR_INVAL;

    if (__uros_proc_port != MACH_PORT_NULL && __uros_my_pid != 0)
        (void)proc_take_signal(__uros_proc_port, __uros_my_pid, 0, 0, 0,
                               MACH_PORT_NULL, &none, &child, &pending, &rc);
    return pending;
}

/*
 * #1169: this thread has unblocked `freed', which every thread of the program
 * blocked.  One of them that was pending is delivered before its call returns,
 * as POSIX has it: the signal thread delivers it at the mark that is queued
 * here, and passes the mark once it has.  It may have found it by itself, at
 * another signal's message, as this thread's count was up by then: it has taken
 * it, and the mark waits for it to finish.  proc_server is asked each time: a
 * copy of what was pending as the signal thread last asked said nothing of one
 * that another process had sent since, which came after the call.
 *
 * The signal thread itself, in a handler, does not wait, for itself: its own
 * mask blocks every signal but there, where it is put back at the end.
 */
static void
sig_unblocked(proc_sigset_t freed)
{
    int look, taken;

    if (!__atomic_load_n(&__sig_thread_up, __ATOMIC_SEQ_CST) ||
        pthread_equal(pthread_self(), __sig_thread))
        return;
    pthread_mutex_lock(&__sig_take_lock);
    look  = (sig_pending_now() & freed) != 0;
    taken = __sig_taken != 0 && (SIG_BIT(__sig_taken) & freed) != 0;
    pthread_mutex_unlock(&__sig_take_lock);
    if (look || taken)
        sig_wait_delivered(look);
}

int
__uros_sigprocmask(int how, const void *set_, void *old_, unsigned setsize)
{
    const unsigned long *set = set_;
    unsigned long       *old = old_;
    unsigned long       *cur = __uros_thread_sigmask();     /* #1169 */
    unsigned long        next[UROS_K_SIGSET_WORDS];
    proc_sigset_t        was, now, freed;

    if (setsize != UROS_K_SIGSET_BYTES)
        return -EINVAL;

    if (old)
        for (unsigned i = 0; i < UROS_K_SIGSET_WORDS; i++)
            old[i] = cur[i];
    if (!set)
        return 0;
    for (unsigned i = 0; i < UROS_K_SIGSET_WORDS; i++) {
        switch (how) {
        case SIG_BLOCK:     next[i] = cur[i] | set[i];      break;
        case SIG_UNBLOCK:   next[i] = cur[i] & ~set[i];     break;
        case SIG_SETMASK:   next[i] = set[i];               break;
        default:            return -EINVAL;
        }
    }
    /* SIG_KILL / SIG_STOP can never be blocked. */
    k_sigset_del(next, PROC_SIGKILL);
    k_sigset_del(next, PROC_SIGSTOP);

    /*
     * #1169: the signals sent to a process, 1 to PROC_NSIG - 1, that this
     * blocks and unblocks, counted: a block before the mask changes, an
     * unblock after it.
     */
    was = ~(unsigned)cur[0] & SIG_SENT;
    now = ~(unsigned)next[0] & SIG_SENT;
    (void)sig_count(was & ~now, -1);
    for (unsigned i = 0; i < UROS_K_SIGSET_WORDS; i++)
        cur[i] = next[i];
    freed = sig_count(now & ~was, +1);
    if (freed != 0)
        sig_unblocked(freed);
    return 0;
}

/*
 * #1169: rt_sigpending, sigpending()'s call: the signals pending for the
 * process that the calling thread blocks, as Linux answers it -- a pending
 * signal is one every thread blocks, the caller among them, but for the
 * moment between a thread's unblocking and its delivery.
 */
int
__uros_sigpending(void *set_, unsigned setsize)
{
    unsigned long       *set = set_;
    const unsigned long *cur = __uros_thread_sigmask();

    if (setsize != UROS_K_SIGSET_BYTES)
        return -EINVAL;
    for (unsigned i = 0; i < UROS_K_SIGSET_WORDS; i++)
        set[i] = 0;
    set[0] = (unsigned long)sig_pending_now() & cur[0];
    return 0;
}

/*
 * #1169: the signal thread's mask, every signal blocked -- after each handler
 * it runs, which may have changed it.
 */
static void
sig_block_all_here(void)
{
    unsigned long all[UROS_K_SIGSET_WORDS];

    for (unsigned i = 0; i < UROS_K_SIGSET_WORDS; i++)
        all[i] = ~0ul;
    (void)__uros_sigprocmask(SIG_SETMASK, all, NULL, UROS_K_SIGSET_BYTES);
}

/*
 * #1169: a fork child starts with one thread, the copy of the one that forked,
 * whose mask is all the counts hold, and no signal thread.  __uros_fork()
 * calls this in the child as it starts, before musl's fork() gives the child
 * back its caller's mask: an unblocking there would wait for a signal thread
 * the child has yet to make.  The lock may have been the parent's signal
 * thread's when the parent forked: made again.
 */
void
__uros_sig_fork_child(void)
{
    unsigned mine = ~(unsigned)__uros_thread_sigmask()[0] & SIG_SENT;

    __atomic_store_n(&__sig_thread_up, 0, __ATOMIC_SEQ_CST);
    (void)pthread_mutex_init(&__sig_take_lock, NULL);
    __sig_taken = 0;
    for (int s = 1; s < PROC_NSIG; s++)
        __atomic_store_n(&__sig_unblocked_by[s], (int)((mine >> (s - 1)) & 1),
                         __ATOMIC_SEQ_CST);
}

/*
 * #1044: a signal this process has sent itself is delivered before the kill()
 * that sent it returns, as POSIX has it -- its handler run, or its default
 * action taken.  kill() returned once proc_server had it, and the
 * signal thread took it when it next ran: a child's raise(SIGTSTP) went on
 * past the call, and its stop came after the SIGSTOP it sent itself 200 ms
 * later.  proc_server's message that a signal has come is on __sig_port, or
 * has been taken, before it answers, so the caller queues a mark behind it
 * and waits until the signal thread has passed it (sig_mark_passed()).  With
 * `look', the signal thread first takes what waits in proc_server
 * (sig_unblocked()).  A stop's default action returns once the
 * process is continued, the caller stopped with it.  Not on the signal
 * thread, which would wait for itself: a signal a handler sends its own
 * process is taken once the handler has returned.
 */
static void
sig_wait_delivered(int look)
{
    sig_mark_msg_t m;
    natural_t      mark;

    pthread_mutex_lock(&__sig_done_lock);
    if (!__sig_thread_up || pthread_equal(pthread_self(), __sig_thread)) {
        pthread_mutex_unlock(&__sig_done_lock);
        return;
    }
    mark = ++__sig_mark_next;
    pthread_mutex_unlock(&__sig_done_lock);

    memset(&m, 0, sizeof m);
    m.head.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
    m.head.msgh_size        = sizeof m;
    m.head.msgh_remote_port = __sig_port;
    m.head.msgh_local_port  = MACH_PORT_NULL;
    m.head.msgh_id          = SIG_MARK_MSGID;
    m.mark                  = mark;
    m.look                  = look != 0;
    if (mach_msg(&m.head, MACH_SEND_MSG, sizeof m, 0, MACH_PORT_NULL,
                 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
        return;

    pthread_mutex_lock(&__sig_done_lock);
    while (__sig_thread_up && (int)(__sig_mark_done - mark) < 0)
        pthread_cond_wait(&__sig_done_cond, &__sig_done_lock);
    pthread_mutex_unlock(&__sig_done_lock);
}

/*
 * #1200: the calling thread execs.  From here on no signal is taken for this
 * image, and the handler of the last one that was has returned: one that comes
 * meanwhile waits in proc_server, for the new image, or for this one if the
 * execve() fails.  The exec stops the signal thread wherever that is, and
 * stopped with a signal in its hands it took it along: its handler never ran,
 * or not to its end, and the new image knew nothing of it.  Answers whether the
 * signals are held, for __uros_sig_exec_failed().
 *
 * A handler that execs is on the signal thread, which takes none meanwhile; and
 * a program without one has none to stop.
 */
int
__uros_sig_exec_begin(void)
{
    if (!__atomic_load_n(&__sig_thread_up, __ATOMIC_SEQ_CST) ||
        pthread_equal(pthread_self(), __sig_thread))
        return 0;
    pthread_mutex_lock(&__sig_take_lock);
    while (__sig_taken != 0) {
        pthread_mutex_unlock(&__sig_take_lock);
        sig_wait_delivered(0);
        pthread_mutex_lock(&__sig_take_lock);
    }
    return 1;
}

/* The execve() failed: what has come since is this image's to take. */
void
__uros_sig_exec_failed(void)
{
    pthread_mutex_unlock(&__sig_take_lock);
}

/*
 * kill() of a process group (#934): pid 0 is the caller's own group, below
 * -1 the group -pid.  It went to proc_kill() as a pid, which none is, and
 * answered ESRCH; proc_killpg() reaches every process of the group.
 * kill(-1), every process, is not served, and answers ESRCH as before.
 */
int
__uros_kill_group(int pid, int signo)
{
    proc_pid_t group = 0, mine = 0;
    unsigned   n_sent = 0;
    int        rc = PROC_ERR_INVAL, rc_mine = PROC_ERR_INVAL;

    if (__uros_proc_port == MACH_PORT_NULL)
        return -ESRCH;
    if (signo < 0 || signo >= PROC_NSIG)
        return -EINVAL;
    if (pid == -1)
        return -ESRCH;
    if (pid == 0) {
        if (proc_getpgid(__uros_proc_port, __uros_my_pid, &group, &rc)
            != KERN_SUCCESS || rc != PROC_OK)
            return -ESRCH;
    } else {
        group = (proc_pid_t)(0u - (unsigned)pid);
    }
    if (proc_killpg(__uros_proc_port, group, signo, &n_sent, &rc)
        != KERN_SUCCESS)
        return -ESRCH;
    switch (rc) {
    case PROC_OK:
        /* #1044: this process among those the group's signal reached. */
        if (signo != 0 && n_sent != 0
            && (pid == 0
                || (proc_getpgid(__uros_proc_port, __uros_my_pid, &mine,
                                 &rc_mine) == KERN_SUCCESS
                    && rc_mine == PROC_OK && mine == group)))
            sig_wait_delivered(0);
        return 0;
    case PROC_ERR_BAD_SIGNO:    return -EINVAL;
    default:                    return -ESRCH;
    }
}

int
__uros_kill(proc_pid_t pid, int signo)
{
    if (__uros_proc_port == MACH_PORT_NULL)
        return -ESRCH;
    if (signo < 0 || signo >= PROC_NSIG)
        return -EINVAL;

    int rc = PROC_ERR_INVAL;
    kern_return_t kr = proc_kill(__uros_proc_port, pid, signo, &rc);
    if (kr != KERN_SUCCESS)
        return -ESRCH;
    switch (rc) {
    case PROC_OK:
        if (signo != 0 && pid == __uros_my_pid)     /* #1044 */
            sig_wait_delivered(0);
        return 0;
    case PROC_ERR_NOT_FOUND:    return -ESRCH;
    case PROC_ERR_BAD_SIGNO:    return -EINVAL;
    case PROC_ERR_NO_SIGPORT:   return 0;   /* target hasn't registered */
    default:                    return -EPERM;
    }
}

/* #927: see internal.h. */
kern_return_t
__uros_process_port(mach_port_t task, mach_port_t *port)
{
    return urmach_task_rights_port(task, URMACH_TASK_RIGHTS_PROCESS, port);
}
