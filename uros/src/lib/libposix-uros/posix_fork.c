/*
 * libposix-uros — POSIX fork() over Mach task_create (#255 / Phase 5b).
 *
 * The setjmp-meets-task_create recipe:
 *
 *   parent                                  child
 *   ------                                  -----
 *   capture state (eax = 0)
 *   task_create(self, inherit_memory=TRUE)
 *   extract+insert critical port rights
 *     into the child's IPC space
 *   proc_register(child) → new pid
 *   vm_write &__uros_my_pid := new_pid
 *   state.eax = FORK_MARKER
 *   thread_create_running(child, state) -->  resume at captured EIP,
 *   return new_pid                            with eax = FORK_MARKER,
 *                                             branch into child path,
 *                                             reset cached task-self
 *                                             & call post-fork init,
 *                                             return 0
 *
 * The CoW VM means the child sees the parent's globals, stack and
 * heap as they were at the moment of task_create.  Port name values
 * are also CoW'd, but port NAMES only refer to send/receive rights
 * in the IPC space of the task that owns them.  The parent's IPC
 * space is not cloned by task_create — the child starts with an
 * empty one — so a port name like 0x803 in the child's BSS would
 * refer to nothing unless we re-insert the right at that name.  Hence
 * the extract+insert dance for the bootstrap and registered ports, proc,
 * exec, the clocks (#923), the libvfs fds' servers (#262) and char_server,
 * which the tty fds go through (#948).
 *
 * Of the ports libmach reads at start, which names are re-inserted is what
 * the kernel decides the child holds (#945).  It copies the bootstrap port
 * and every registered port at task_create, so the child gets each of them
 * under the parent's name.  It does not copy the per-task capability port,
 * which is the parent's identity to cap_server, so that name is not
 * re-inserted but forgotten, in mach_task_self_init().
 *
 * Out of scope for Phase 5b: vfork (musl maps it to fork; that's
 * fine), pthread_atfork hooks, FP/SSE state across fork, stdio
 * buffer reset in the child.
 *
 * Author: Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * License: MIT
 */

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <mach.h>
#include <mach/mach_port.h>
#include <mach/mach_traps.h>
#include <mach/mach_interface.h>
#include <mach/mach_syscalls.h>
#include <mach/message.h>
#include <mach/thread_status.h>
#include <mach_error.h>    /* mach_error_string */
#include <mach_init.h>

#include "proc.h"
#include "proc_types.h"
#include "internal.h"      /* __uros_port_t */
#include "posix_pipe.h"    /* __uros_pipe_fork (#904) */

#define UROS_FORK_MARKER  0xCAFEBABEu

#if defined(__x86_64__)
typedef struct x86_64_thread_state uros_fork_state_t;
#define UROS_FORK_FLAVOR        x86_64_THREAD_STATE
#define UROS_FORK_FLAVOR_COUNT  x86_64_THREAD_STATE_COUNT

/* The four numbers x86_64/fork_capture.S is written with, of its eight. */
_Static_assert(offsetof(uros_fork_state_t, rbx) == 8
               && offsetof(uros_fork_state_t, rsp) == 56
               && offsetof(uros_fork_state_t, r15) == 120
               && offsetof(uros_fork_state_t, rip) == 128,
               "fork_capture.S and struct x86_64_thread_state disagree");
#else
typedef struct i386_thread_state uros_fork_state_t;
#define UROS_FORK_FLAVOR        i386_THREAD_STATE
#define UROS_FORK_FLAVOR_COUNT  i386_THREAD_STATE_COUNT
#endif

extern int  __uros_capture_state(uros_fork_state_t *state)
    __attribute__((returns_twice));

extern mach_port_t  __uros_proc_port;
extern mach_port_t  __uros_exec_port;     /* defined as static — fwd here via getter */
extern unsigned int __uros_my_pid;
extern __uros_port_t __cached_task_self;  /* in handlers.c */
extern void __uros_sig_fork_child(void);   /* signals.c (#1169) */
extern void __uros_sig_fork_sets(const void *mask, unsigned *held,
                                 unsigned *ignored);          /* #1201 */
extern void          __uros_post_fork_init(void);

/* posix_exec.c keeps __uros_exec_port file-static for lookup caching.
 * Expose a thin getter+setter so fork can inherit + the child can
 * reset.  Implemented at the bottom of posix_exec.c via this header-
 * less weak symbol so we don't broaden the public ABI. */
mach_port_t __uros_get_exec_port(void);
void        __uros_set_exec_port(mach_port_t p);
/* #923: the clock ports clock_gettime() keeps (posix_time.c), by index. */
mach_port_t __uros_get_clock_port(int which);
/* #948: the char_server port the tty fds' I/O goes through (posix_fd.c). */
mach_port_t __uros_get_char_port(void);

#if defined(__i386__)
/* posix_tls.c: install the per-thread LDT TLS descriptor for the
 * calling thread with base = tp, and load %gs.  Returns 0 on success. */
extern int  __uros_set_thread_area_tp(void *tp);

/*
 * The calling thread's TLS pointer (%gs:0), captured by the parent just
 * before task_create and therefore CoW-visible to the child.  The
 * child's main thread comes up with %gs forced to USER_DS by
 * thread_create_running (i386_THREAD_STATE), so it must reinstall its
 * LDT TLS descriptor before any libc (stdio locks, errno, the SSP
 * canary) runs — see #259.  CoW means the child's TCB lives at the same
 * virtual address, so the parent's TP value is exactly what the child
 * reinstalls.
 */
static unsigned int __uros_fork_saved_tp;
#endif

/* ------------------------------------------------------------------ */
/* A refused fork says why                                             */
/* ------------------------------------------------------------------ */

extern void mach_print(const char *);

/*
 * #936: every step that can refuse a fork answers EAGAIN -- all but the
 * first, a process with no port to proc_server, which is ENOSYS -- so errno
 * cannot tell them apart, and a fork refused once in thousands of boots
 * leaves nothing else to go on.  So the step that refused says so, with what
 * it answered, on a line of its own.  mach_print reaches the log whatever state
 * stdio is in, and needs no port.  The format attribute has -Wall check each
 * call's arguments against its format.
 */
static void fork_refused(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

static void
fork_refused(const char *fmt, ...)
{
    static const char prefix[] = "libposix: fork() refused: ";
    char    line[MACH_PRINT_MAX];
    va_list ap;
    int     n;

    memcpy(line, prefix, sizeof prefix - 1);
    va_start(ap, fmt);
    n = vsnprintf(line + sizeof prefix - 1,
                  sizeof line - (sizeof prefix - 1) - 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        n = 0;
    n += (int)(sizeof prefix - 1);
    if (n > (int)sizeof line - 2)
        n = (int)sizeof line - 2;
    line[n] = '\n';
    line[n + 1] = '\0';
    mach_print(line);
}

/* ------------------------------------------------------------------ */
/* Port inheritance                                                    */
/* ------------------------------------------------------------------ */

/*
 * Copy a single send right from our IPC space to the child's, keeping
 * the same port NAME on both sides so the child's CoW'd globals stay
 * valid.  Best-effort: failure on a specific port leaves the child
 * without that capability, which may degrade gracefully (e.g. no
 * exec_server lookup → execve returns -ENOSYS).
 */
static void
inherit_send_right(mach_port_t parent, mach_port_t child, mach_port_t name)
{
    if (name == MACH_PORT_NULL)
        return;
    mach_port_t   right = MACH_PORT_NULL;
    mach_msg_type_name_t acquired = 0;
    kern_return_t kr;

    kr = mach_port_extract_right(parent, name,
                                 MACH_MSG_TYPE_COPY_SEND,
                                 &right, &acquired);
    if (kr != KERN_SUCCESS)
        return;

    /*
     * Insert into the child under the same name.  If a right already
     * lives at that name in the child (shouldn't, but defensive), we
     * silently swallow KERN_NAME_EXISTS — same port, same value.
     */
    (void)mach_port_insert_right(child, name, right, acquired);
}

/* ------------------------------------------------------------------ */
/* fork() entry point                                                  */
/* ------------------------------------------------------------------ */

extern mach_port_t bootstrap_port;        /* libmach_core */

/*
 * `mask' is the signal mask that the child's thread has as _Fork() returns
 * there, the caller's, for proc_server (#1201); NULL, from the system call
 * itself, for the one this thread has.
 */
int
__uros_fork(const void *mask)
{
    uros_fork_state_t state = {0};
    kern_return_t kr;
    int magic;

    /*
     * #936: with no port to proc_server, no fork can be made on this boot
     * at all: ENOSYS, as execve() answers with no exec_server, and not
     * EAGAIN, which says another try may go through.  Asked before anything
     * is made; every refusal after this one is EAGAIN.  musl_test reads the
     * difference: a refused fork is NOT ASKED there only for ENOSYS.
     */
    if (__uros_proc_port == MACH_PORT_NULL) {
        fork_refused("this process has no port to proc_server");
        return -ENOSYS;
    }

    magic = __uros_capture_state(&state);

    /* ===== Child path ============================================ */
    if (magic == (int)UROS_FORK_MARKER) {
        /*
         * We are the freshly-created task, resumed at the captured
         * EIP with state.eax holding FORK_MARKER.  Everything below
         * is the post-fork cleanup the child does for itself.
         *
         * 1. The cached task-self port name is the parent's — drop it
         *    so the next IPC call refetches via the trap (which is
         *    per-task and Just Works).
         * 2. Signal_port / exception_port the parent owned refer to
         *    nothing in our brand-new IPC space.  Wipe them and let
         *    __uros_post_fork_init re-allocate + re-register.
         */
        __cached_task_self = 0;
        /* Reset the MIG caches (reply port + task-self) BEFORE anything
         * that issues an RPC: the parent's reply port is meaningless
         * in our fresh IPC space.  __uros_set_thread_area_tp installs the
         * LDT via the i386_set_ldt MIG RPC, so the reset must precede it.
         * __uros_post_fork_init re-runs this (idempotent). */
        mach_task_self_init();
#if defined(__i386__)
        /* Reinstall our TLS: thread_create_running forced %gs to USER_DS,
         * so the canary, errno and stdio locks are unusable until the LDT
         * descriptor is back.  The TP was captured by the parent below
         * and CoW'd into our address space. */
        (void)__uros_set_thread_area_tp((void *)__uros_fork_saved_tp);
#endif
        /*
         * #1169: no signal pending, and the counts of this thread alone,
         * before musl's fork() puts the mask back.  After the TLS, as it
         * reads this thread's mask: on i386 %gs reaches nothing before.
         */
        __uros_sig_fork_child();
        /*
         * #292: do NOT run __uros_post_fork_init() here.  It spawns the
         * signal handler pthread, which must happen AFTER musl's __post_Fork
         * resets the thread list — so it is registered as a pthread_atfork
         * child handler (see __uros_signals_init) and fires from fork()'s
         * __fork_handler() once we return.
         */
        return 0;
    }

    /* ===== Parent path =========================================== */

#if defined(__x86_64__)
    /*
     * 0. The FS base is a field of the state, and the TCB is at the same
     *    address in the child, so the child has its TLS from its first
     *    instruction.  musl keeps the thread's own address at %fs:0.
     */
    __asm__ __volatile__("movq %%fs:0, %0" : "=r"(state.fs_base));
#else
    /*
     * 0. Capture the calling thread's TLS pointer (%gs:0) before
     *    task_create snapshots the VM, so the child can reinstall its
     *    LDT descriptor (the child resumes with %gs = USER_DS).
     */
    __asm__ __volatile__("movl %%gs:0, %0" : "=r"(__uros_fork_saved_tp));
#endif

    /*
     * 1. task_create with inherit_memory=TRUE.  The kernel makes a
     *    CoW copy of our entire VM map (including stack, heap, .data,
     *    .bss, all the musl + libposix-uros state).  inherit_memory
     *    is the only knob we have on the trap; the IPC space is NOT
     *    cloned, so we explicitly seed the few send rights the child
     *    needs to keep working.
     */
    mach_port_t  child_task = MACH_PORT_NULL;
    kr = syscall_task_create(mach_task_self(),
                             0 /* ledgers */, 0 /* num_ledgers */,
                             TRUE /* inherit_memory */,
                             &child_task);
    if (kr != KERN_SUCCESS) {
        fork_refused("task_create() answered %s (0x%08x)",
                     mach_error_string(kr), (unsigned)kr);
        return -EAGAIN;
    }

    /*
     * 2. Inherit the send rights that musl-linked code reaches for.
     *    Reusing the same NAME on both sides means the child's CoW'd
     *    globals (which still hold the parent's port-name values)
     *    keep working without any vm_write.
     */
    inherit_send_right(mach_task_self(), child_task, bootstrap_port);
    inherit_send_right(mach_task_self(), child_task, name_server_port);
    /*
     * #945: and the other registered ports mach_init_ports() read, which
     * the kernel hands the child as well.  cap_server's is where libcap
     * asks when there is no per-task port, and the child never has one:
     * without it the child's requests went to whatever its name named.
     */
    inherit_send_right(mach_task_self(), child_task, urmach_cap_server_port);
    inherit_send_right(mach_task_self(), child_task, environment_port);
    inherit_send_right(mach_task_self(), child_task, service_port);
    inherit_send_right(mach_task_self(), child_task, __uros_proc_port);
    inherit_send_right(mach_task_self(), child_task, __uros_get_exec_port());
    /* #923: and the clocks, whose names the child's memory keeps too. */
    inherit_send_right(mach_task_self(), child_task, __uros_get_clock_port(0));
    inherit_send_right(mach_task_self(), child_task, __uros_get_clock_port(1));
    /* #948: and char_server's, which the tty fds' I/O goes through: the
     * child's fd table still says which fds are ttys. */
    inherit_send_right(mach_task_self(), child_task, __uros_get_char_port());

    /*
     * 2b. Inherit the fs_server send rights behind every open libvfs fd
     *     (#262 step 2).  The child's CoW'd vfs fd table holds these
     *     port NAMES but they resolve to nothing until we re-insert the
     *     rights under the same names.  After this the child can read/
     *     write its inherited fds.  Note: parent and child share the
     *     fs_server-side open handle (only the client offset is CoW'd
     *     and independent); a per-task dup notion is a later refinement.
     */
    {
        extern int vfs_enum_open_ports(mach_port_t *ports, int max);
        mach_port_t fd_ports[64];
        int np = vfs_enum_open_ports(fd_ports, 64);
        for (int i = 0; i < np; i++)
            inherit_send_right(mach_task_self(), child_task, fd_ports[i]);
    }

    /*
     * 3. Register the child with proc_server.  The new pid is the
     *    return value the parent hands back; we also write it into
     *    the child's BSS at &__uros_my_pid so the child's signal
     *    re-init knows who it is.
     */
    proc_pid_t  new_pid = 0;
    int         prc     = PROC_ERR_INVAL;
    char        cmd[128] = "forked";
    mach_port_t proc_task = MACH_PORT_NULL;
    unsigned    held = 0, ignored = 0;

    /* #1201: a signal sent to the child from its registration on, and until
     * it takes its own, waits for it if it catches or blocks it. */
    __uros_sig_fork_sets(mask, &held, &ignored);
    /* #927: by the child's reduced port, never its task port. */
    kr = __uros_process_port(child_task, &proc_task);
    if (kr != KERN_SUCCESS) {
        fork_refused("the child's process port answered %s (0x%08x)",
                     mach_error_string(kr), (unsigned)kr);
    } else {
        /*
         * #936: the message's own answer too.  When it is not
         * KERN_SUCCESS, MIG wrote neither new_pid nor prc, and
         * proc_server may have registered the child all the same.
         */
        kr = proc_register(__uros_proc_port, __uros_my_pid,
                           proc_task, cmd, held, ignored, &new_pid, &prc);
        (void)mach_port_deallocate(mach_task_self(), proc_task);
        if (kr != KERN_SUCCESS) {
            fork_refused("proc_register() answered %s (0x%08x)",
                         mach_error_string(kr), (unsigned)kr);
            prc = PROC_ERR_INVAL;
            new_pid = 0;
        } else if (prc != PROC_OK || new_pid == 0) {
            fork_refused("proc_register() answered result %d and "
                         "pid %u", prc, (unsigned)new_pid);
        }
    }

    /*
     * #389: a failed registration (PROC_ERR_NO_SLOT on a full pid
     * table) MUST fail the fork.  Before this check the child was
     * started anyway — unregistered, and with the parent's CoW'd
     * __uros_my_pid as its identity — and the parent got new_pid = 0
     * back: it took the child branch of its own fork and exec'd or
     * _exit()ed itself (the shell suicide at kill x fork storm
     * iteration ~254, where the 256-slot table fills).
     */
    if (prc != PROC_OK || new_pid == 0) {
        (void)task_terminate(child_task);
        (void)mach_port_deallocate(mach_task_self(), child_task);
        return -EAGAIN;
    }

    {
        proc_pid_t pid_copy = new_pid;
        (void)vm_write(child_task, (vm_address_t)&__uros_my_pid,
                       (vm_offset_t)&pid_copy, sizeof pid_copy);
    }

    /*
     * 3b. #904: the pipes, whose names the child's memory holds: their ports,
     *     and a token of the child's own for each end, asked for its pid --
     *     before it runs, since its first close() gives one back.
     */
    __uros_pipe_fork(child_task, (unsigned int)new_pid);

    /*
     * 4. Hand the child our captured state, the return register bumped
     *    to FORK_MARKER so it picks up at the child branch above.
     *    thread_create_running both creates the thread and starts it
     *    atomically.
     */
#if defined(__x86_64__)
    state.rax = UROS_FORK_MARKER;
#else
    state.eax = UROS_FORK_MARKER;
#endif

    mach_port_t child_thread = MACH_PORT_NULL;
    kr = thread_create_running(child_task,
                               UROS_FORK_FLAVOR,
                               (thread_state_t)&state,
                               UROS_FORK_FLAVOR_COUNT,
                               &child_thread);
    if (kr != KERN_SUCCESS) {
        fork_refused("thread_create_running() answered %s (0x%08x) for "
                     "pid %u, whose task is terminated",
                     mach_error_string(kr), (unsigned)kr, (unsigned)new_pid);
        (void)task_terminate(child_task);
        (void)mach_port_deallocate(mach_task_self(), child_task);
        return -EAGAIN;
    }

    /* Drop the parent's send rights to the child's task/thread — the
     * child owns its own, and proc_server keeps a separate copy for
     * task_terminate during the SIGCHLD path. */
    (void)mach_port_deallocate(mach_task_self(), child_thread);
    (void)mach_port_deallocate(mach_task_self(), child_task);

    return (int)new_pid;
}
