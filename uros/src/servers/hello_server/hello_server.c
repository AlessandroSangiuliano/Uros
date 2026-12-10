/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * hello_server.c — Minimal Mach standalone server for OSFMK
 *
 * A port of the original Uros hello_server from Mach 4 to OSF Mach.
 * This server demonstrates:
 *   - Standalone Mach server startup (bootstrap_ports, printf_init)
 *   - Port allocation and send right management
 *   - Message receive loop
 *   - Console I/O via the Mach device layer
 *
 * It can be used for testing, studying the Mach IPC system, and
 * performance measurement.
 */

#include <mach.h>
#include <mach/bootstrap.h>
#include <mach/mach_port.h>
#include <mach/message.h>
#include <mach/cap_types.h>             /* #216 v2.1 enforcement probe */
#include <mach/thread_switch.h>         /* SWITCH_OPTION_WAIT (Phase 4) */
#include <mach/mach_syscalls.h>         /* syscall_thread_switch (Phase 4) */
#include <device/device.h>
#include <device/device_types.h>
#include <libcap.h>                     /* #216 v2.1 enforcement probe */
#include <mach_init.h>                  /* mach_cap_port (#216 v2.1) */
#include <stdio.h>                      /* musl libc — Phase 3 pilot (#251) */
#include <stdlib.h>                     /* exit family */
#include <unistd.h>                     /* _exit() from musl */
#include <signal.h>                     /* sigaction/raise — Phase 4 (#252) */
#include <pthread.h>                    /* pthread — Phase 6a (#256) */
#include <sys/wait.h>                   /* waitpid — Phase 5 (#254) */
#include <fcntl.h>                      /* open/O_* — Phase 3 fd layer (#262) */
#include <sys/stat.h>                   /* fstat/struct stat — (#262) */
#include <string.h>                     /* memcmp/strlen — (#262) */
#include <uros/libposix.h>
#include <servers/netname.h>            /* netname_look_up{,_mount} (#582) */
#include <libvfs.h>                     /* vfs_stat (#582) */

/*
 * Phase 4 (#252) smoke: SIGUSR1 handler.  File scope so taking its
 * address doesn't trigger a nested-function trampoline (we link with
 * a non-executable stack).
 */
static volatile int hello_handler_fired;
static void
hello_sigusr1(int s)
{
    hello_handler_fired = s;
    printf("(hello_server): handler fired for signo=%d\n", s);
}


/*
 * Phase 3 (#262): end-to-end POSIX file I/O smoke.  Exercises the new
 * libposix-uros fd layer (open/read/lseek/fstat/close) over libvfs.
 * Runs AFTER bootstrap_completed, so ext_server has a chance to mount
 * "/"; we retry open() while it comes up, yielding to let the fs task
 * run.  /posix_smoke.txt is a read-only fixture seeded by
 * make-disk-image.sh — kept separate from /hello.txt (which disk_bench
 * uses as a write scratch file) so the check passes on a non-fresh disk.
 */
/* #1107: whether the fs smoke found its fixture -- the fork-fd and exec-fd
 * smokes open the same file without waiting, and a failed open is a
 * question set aside only when the fs smoke found none either. */
static int posix_fixture_seen;

static void
hello_posix_fs_smoke(void)
{
    static const char expect[] = "libposix-uros POSIX fd layer smoke\n";
    const char *path = "/posix_smoke.txt";
    int fd = -1;

    for (int t = 0; t < 400 && fd < 0; t++) {
        fd = open(path, O_RDONLY);
        if (fd < 0)
            (void)syscall_thread_switch(MACH_PORT_NULL,
                                        SWITCH_OPTION_WAIT, 25);
    }
    if (fd < 0) {
        printf("(hello_server): POSIX fs smoke NOT ASKED — %s not "
               "mountable\n",
               path);
        return;
    }
    posix_fixture_seen = 1;
    printf("(hello_server): POSIX open(%s) -> fd=%d\n", path, fd);

    char buf[64];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    if (n < 0) {
        printf("(hello_server): POSIX fs smoke FAIL — read() failed\n");
        close(fd);
        return;
    }
    buf[n] = '\0';
    int match = ((size_t)n == sizeof(expect) - 1)
                && memcmp(buf, expect, n) == 0;
    printf("(hello_server): POSIX read %d bytes: \"%s\" -> %s\n",
           (int)n, buf, match ? "the fixture's line" : "not the fixture's line");

    struct stat st;
    int stat_ok = fstat(fd, &st) == 0;
    if (stat_ok)
        printf("(hello_server): POSIX fstat size=%u mode=0%o\n",
               (unsigned)st.st_size, (unsigned)st.st_mode);
    else
        printf("(hello_server): POSIX fstat failed\n");

    off_t back = lseek(fd, 0, SEEK_SET);
    char c = 0;
    ssize_t r2 = read(fd, &c, 1);
    printf("(hello_server): POSIX lseek->%d, reread byte='%c' (r2=%d)\n",
           (int)back, (r2 == 1 ? c : '?'), (int)r2);

    close(fd);
    printf("(hello_server): POSIX fs smoke %s\n",
           match && stat_ok ? "PASS" : "FAIL");
}

/*
 * Phase 3 (#262 step 2): fork() must hand the child working copies of
 * the parent's open fds.  Open a file, advance the parent's offset, then
 * fork: the child reads the same fd (proving the fs_server send right was
 * inherited) from its own CoW'd offset.  Child reports via exit status so
 * the result is unambiguous regardless of console interleaving.
 */
static void
hello_posix_fork_fd_smoke(void)
{
    const char *path = "/posix_smoke.txt";
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("(hello_server): fork-fd smoke %s — open(%s) failed%s\n",
               posix_fixture_seen ? "FAIL" : "NOT ASKED", path,
               posix_fixture_seen ? ", where the fs smoke opened it" : "");
        return;
    }
    /* Parent advances to offset 4 so the child's independent (CoW'd)
     * offset is observable rather than shared. */
    char hdr[4];
    (void)read(fd, hdr, sizeof hdr);

    int pid = fork();
    if (pid < 0) {
        printf("(hello_server): fork-fd smoke FAIL — fork() failed\n");
        close(fd);
        return;
    }
    if (pid == 0) {
        /* Child: the inherited fd must be readable. */
        char cb[64];
        ssize_t cn = read(fd, cb, sizeof cb - 1);
        _exit(cn > 0 ? 0 : 1);
    }

    int status = 0;
    int wr = waitpid(pid, &status, 0);
    int child_ok = (wr == pid) && WIFEXITED(status)
                   && WEXITSTATUS(status) == 0;
    close(fd);
    printf("(hello_server): fork-fd smoke %s (child status=0x%x)\n",
           child_ok ? "PASS" : "FAIL", status);
}

/*
 * Phase 3 (#262 step 3): fds must survive exec.  Open a file, then
 * spawn /fd_exec_test — a musl binary that reads the inherited fd 3 and
 * exits 0 on the expected content.  __uros_spawn is exactly the exec
 * path (load + suspended thread + fd handoff + resume) minus the
 * caller's suicide, so it isolates the fd-handoff mechanism: serialise
 * the surviving fds -> insert their fs_server send rights into the
 * suspended new task -> vm_write the table -> resume -> the new image's
 * __uros_absorb_inherited_fds rebuilds the fd table before main.
 *
 * Note: the fork()+execve() combination additionally needs task_create
 * to accept a forked task as the exec parent, which currently fails with
 * KERN_INVALID_ARGUMENT — a separate fork/exec limitation tracked apart
 * from this fd-handoff work.
 */
static void
hello_posix_exec_fd_smoke(void)
{
    extern int __uros_spawn(const char *path,
                            char *const argv[], char *const envp[],
                            mach_port_t *out_task,
                            mach_port_t *out_thread,
                            unsigned int *out_pid,
                            int replace_self);
    extern int __uros_waitpid(int pid, int *status, int options);

    const char *path = "/posix_smoke.txt";
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("(hello_server): exec-fd smoke %s — open(%s) failed%s\n",
               posix_fixture_seen ? "FAIL" : "NOT ASKED", path,
               posix_fixture_seen ? ", where the fs smoke opened it" : "");
        return;
    }
    /* fd is 3 (lowest free); fd_exec_test reads fd 3 explicitly. */
    char *av[] = { (char *)"fd_exec_test", NULL };
    char *ev[] = { NULL };
    unsigned int child_pid = 0;
    int sr = __uros_spawn("/fd_exec_test", av, ev, NULL, NULL, &child_pid,
                          0 /* spawn a child, keep our own pid */);
    if (sr != 0) {
        printf("(hello_server): exec-fd smoke FAIL — spawn failed: %d\n", sr);
        close(fd);
        return;
    }

    int status = 0;
    int wr = __uros_waitpid((int)child_pid, &status, 0);
    int child_ok = (wr == (int)child_pid) && WIFEXITED(status)
                   && WEXITSTATUS(status) == 0;
    close(fd);
    printf("(hello_server): exec-fd smoke %s (child status=0x%x)\n",
           child_ok ? "PASS" : "FAIL", status);
}

/*
 * 🔴 THE EXEC TESTS WAIT FOR WHAT THEY LOAD THROUGH (#582).
 *
 * Each of them asks exec_server for a program, and exec_server reads it from
 * "/".  The bootstrap starts hello_server before both and waits for neither,
 * so the tests ran against whatever had come up by then -- and in all 111
 * boots logged on one machine from 2 October, "/" was not there yet: the
 * four failed with ENOENT, on one processor as on four, and nothing said so.
 *
 * "/" must be SERVED, not merely registered: ext_server registers its mount
 * before its message loop runs, and only the loop answers.  An answered
 * vfs_stat("/") is the loop running, as xfile_test asks it.
 *
 * 0 when both are there.  -1 when either is still missing after
 * HELLO_WAIT_STEPS tenths of a second, or "/" does not answer, having said
 * which: the tests are NOT ASKED either way, and a "/" that does not answer
 * is WRONG besides.
 */
#define HELLO_WAIT_STEPS	1200u

static int
hello_wait_for_exec(void)
{
    char host[80] = "";
    char serv[80] = "exec_server";
    netname_name_t matched;
    mach_port_t port;
    vfs_stat_t st;
    unsigned int step;
    int exec_up = 0, root_up = 0, rc;

    for (step = 0; step < HELLO_WAIT_STEPS; step++) {
        if (!exec_up) {
            port = MACH_PORT_NULL;
            if (netname_look_up(name_server_port, host, serv, &port)
                    == NETNAME_SUCCESS && port != MACH_PORT_NULL) {
                (void)mach_port_deallocate(mach_task_self(), port);
                exec_up = 1;
            }
        }
        if (!root_up) {
            port = MACH_PORT_NULL;
            matched[0] = '\0';
            if (netname_look_up_mount(name_server_port, "/", &port, matched)
                    == NETNAME_SUCCESS && port != MACH_PORT_NULL) {
                (void)mach_port_deallocate(mach_task_self(), port);
                root_up = 1;
            }
        }
        if (exec_up && root_up)
            break;
        (void)syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 100);
    }
    if (!exec_up || !root_up) {
        printf("(hello_server): exec tests: NOT ASKED — %s after %u s\n",
               !exec_up && !root_up ? "no exec_server and no \"/\""
               : !exec_up ? "no exec_server" : "no \"/\" mount",
               HELLO_WAIT_STEPS / 10);
        return -1;
    }
    if ((rc = vfs_stat("/", &st)) != 0) {
        printf("(hello_server): WRONG — \"/\" is registered and a stat of it "
               "failed (%d): ext_server answers nothing\n", rc);
        printf("(hello_server): exec tests: NOT ASKED — \"/\" does not "
               "answer\n");
        return -1;
    }
    return 0;
}

/*
 * Has process `pid' become `name'?  Asked of /proc/<pid>/stat, whose second
 * field is the command proc_server records for it and replaces at an exec's
 * handoff: a forked child is "forked" until its execve lands (#582).
 *
 * 1 when it has; 0 while not yet; -1 when it is a zombie, so it never will;
 * -2 when its stat cannot be read.
 */
#define HELLO_EXEC_STEPS	300u

static int
hello_proc_is(unsigned int pid, const char *name)
{
    char path[32], want[48], buf[256];
    const char *close_paren;
    vfs_fd_t fd;
    ssize_t got;

    snprintf(path, sizeof path, "/proc/%u/stat", pid);
    snprintf(want, sizeof want, "%u (%s) ", pid, name);
    fd = vfs_open(path, VFS_O_RDONLY, 0);
    if (fd == VFS_FD_INVALID)
        return -2;
    got = vfs_read(fd, buf, sizeof buf - 1);
    vfs_close(fd);
    if (got <= 0)
        return -2;
    buf[got] = '\0';
    if (strncmp(buf, want, strlen(want)) == 0)
        return 1;
    /* "<pid> (<command>) <state> ...": the state is what follows. */
    close_paren = strchr(buf, ')');
    if (close_paren != NULL && close_paren[1] == ' ' && close_paren[2] == 'Z')
        return -1;
    return 0;
}

/*
 * Global ports — obtained at startup.
 */
static mach_port_t	host_port;
static mach_port_t	device_port;
static mach_port_t	security_port;
static mach_port_t	root_ledger_wired;
static mach_port_t	root_ledger_paged;

/*
 * Our service port — clients can send messages here.
 */
static mach_port_t	hello_port;

/*
 * Message IDs for our simple protocol.
 */
#define HELLO_MSG_PING		1000
#define HELLO_MSG_PONG		1001
#define HELLO_MSG_SHUTDOWN	1002

/*
 * Generic message buffer for receive.
 */
typedef struct {
    mach_msg_header_t	head;
    char		body[256];
} hello_msg_t;

/*
 * enumerate_ports — list all ports in the current task.
 * Reproduces the mach_port_names() enumeration from the Mach4 version.
 */
static void
enumerate_ports(void)
{
    kern_return_t		kr;
    mach_port_array_t		names;
    mach_msg_type_number_t	names_count;
    mach_port_type_array_t	types;
    mach_msg_type_number_t	types_count;
    unsigned int		i;

    kr = mach_port_names(mach_task_self(),
			 &names, &names_count,
			 &types, &types_count);
    if (kr != KERN_SUCCESS) {
	printf("(hello_server): mach_port_names failed: %d\n", kr);
	return;
    }

    printf("(hello_server): task has %d ports:\n", names_count);
    for (i = 0; i < names_count; i++) {
	printf("  port %d: name=0x%x type=0x%x\n",
	       i, names[i], types[i]);
    }
}

/*
 * check_port_status — verify our hello_port has the expected rights.
 */
static void
check_port_status(mach_port_t port)
{
    kern_return_t		kr;
    mach_port_type_t		ptype;

    kr = mach_port_type(mach_task_self(), port, &ptype);
    if (kr != KERN_SUCCESS) {
	printf("(hello_server): port 0x%x not valid: %d\n", port, kr);
    } else {
	/* not judged here (#839): the rights the name carries */
	printf("(hello_server): port 0x%x type=0x%x%s%s%s\n",
	       port, ptype,
	       (ptype & MACH_PORT_TYPE_RECEIVE) ? " RECV" : "",
	       (ptype & MACH_PORT_TYPE_SEND)    ? " SEND" : "",
	       (ptype & MACH_PORT_TYPE_SEND_ONCE) ? " SONCE" : "");
    }
}

/*
 * message_loop — sit in a receive loop and handle incoming messages.
 */
static void
message_loop(void)
{
    kern_return_t	kr;
    hello_msg_t		msg;
    int			running = 1;

    printf("(hello_server): entering message loop on port 0x%x\n",
	   hello_port);

    while (running) {
	kr = mach_msg(&msg.head,
		      MACH_RCV_MSG,
		      0,			/* send size */
		      sizeof(msg),		/* receive limit */
		      hello_port,		/* receive port */
		      MACH_MSG_TIMEOUT_NONE,
		      MACH_PORT_NULL);

	if (kr != MACH_MSG_SUCCESS) {
	    printf("(hello_server): mach_msg receive failed: %d\n", kr);
	    continue;
	}

	printf("(hello_server): received msg id=%d from port=0x%x\n",
	       msg.head.msgh_id, msg.head.msgh_remote_port);

	switch (msg.head.msgh_id) {
	case HELLO_MSG_PING:
	    /* not judged here (#839): the message's name */
	    printf("(hello_server): PING received\n");
	    break;

	case HELLO_MSG_SHUTDOWN:
	    /* not judged here (#839): the message's name */
	    printf("(hello_server): SHUTDOWN received, exiting\n");
	    running = 0;
	    break;

	default:
	    printf("(hello_server): unknown msg id %d\n",
		   msg.head.msgh_id);
	    break;
	}
    }
}

int
main(int argc, char **argv)
{
    kern_return_t	kr;
    int			i;

    /*
     * musl TLS + stack canary are now brought up by __uros_libc_init()
     * from crt0 (libmach_core) BEFORE main() runs (#259) — main()'s own
     * %gs:0x14 canary prologue depends on it, so it can't live here.
     *
     * stdout is as musl makes it: line-buffered, because isatty(1) answers
     * since #402.  Until #764 it was unbuffered here, and unbuffered, musl
     * hands a line over 80 characters to the console in two writes, with
     * room for another task's line between them.
     */

    /*
     * Step 1: Get privileged ports from the bootstrap server.
     *
     * On Mach 4 this was:
     *   get_privileged_ports(&host_port, &device_port);
     *
     * On OSF Mach, bootstrap_ports() is a MIG routine that also
     * returns ledger and security ports.
     */
    kr = bootstrap_ports(bootstrap_port,
			 &host_port,
			 &device_port,
			 &root_ledger_wired,
			 &root_ledger_paged,
			 &security_port);
    if (kr != KERN_SUCCESS) {
	/* Can't printf yet — no console.  Just exit. */
	_exit(1);
    }

    /*
     * Step 2/3 (was printf_init + panic_init): no longer needed under the
     * musl path — printf goes through SYS_writev to libposix-uros's console,
     * and from there to mach_print (#764),
     * and panic() isn't linked from libmach_core (the file is excluded;
     * abort()/_Exit() from musl take its place).  See #251.
     */

    /*
     * Step 4: We have a console — say hello!
     */
    printf("(hello_server): started, argc=%d\n", argc);
    for (i = 0; i < argc; i++)
	printf("(hello_server): argv[%d]='%s'\n", i, argv[i]);

    printf("(hello_server): host_port=0x%x device_port=0x%x "
	   "bootstrap_port=0x%x\n",
	   host_port, device_port, bootstrap_port);

    /*
     * The console arm (#761): a line with a NUL in the middle, printed to
     * stdout through musl's stdio like any other.  fds 0/1/2 of a task with
     * no controlling tty are the console, and the console used to end the
     * line at the NUL: the rest of its piece never went out, and write() said
     * it had.  scripts/suite-i386.sh waits for the words after the NUL.
     *
     * printf's count is asked too: every character, the NUL among them, is
     * what the console's contract says write() returns.  Its lines were kept
     * under 80 characters while stdout was unbuffered, because musl then
     * handed a longer line over in two writes (#764); they need not be now.
     */
    {
#define	CONSOLE_NUL_LINE "(hello_server): console: a NUL in the middle%c of " \
			 "this line went out (#761)\n"
	char	sized[96];
	int	want = snprintf(sized, sizeof sized, CONSOLE_NUL_LINE, 0);
	int	got;

	printf("(hello_server): console: started (#761)\n");
	got = printf(CONSOLE_NUL_LINE, 0);
	if (got == want)
	    printf("(hello_server): console: printf returned %d, the line's "
		   "%d (#761)\n", got, want);
	else
	    printf("(hello_server): WRONG — console: printf returned %d, the "
		   "line's %d (#761)\n", got, want);
#undef	CONSOLE_NUL_LINE
    }

    /*
     * The line arm (#764): a line longer than the 80 bytes musl's vfprintf
     * formats at a time when stdout is unbuffered, with a conversion before
     * them and one after, reaches the console in one trap.
     *
     * Line-buffered, the line waits in stdout's buffer for its newline and
     * goes over as one writev() of two pieces, which libposix-uros's
     * terminal_write() gathers into one write, and console_write() into one
     * trap.  Two things used to cut it, and either cuts this line.
     * Unbuffered, the long literal in the middle does not fit in what is
     * left of the 80 bytes, so musl sends what it holds with the literal,
     * before the conversion after it is formatted.  And a writev() written
     * piece by piece sends what the buffer holds, then the newline's piece.
     * The line is open between the two writes, and at four processors
     * another task's line landed there: hello_server's one line over 80
     * characters came out cut in 100 of 211 i386 boots.
     * scripts/suite-i386.sh wants this line whole, and printf's count is
     * asked as in the arm above.
     */
    {
#define	CONSOLE_LONG_LINE "(hello_server): console: a line of %d characters, " \
			  "more than the 80 bytes musl formats at a time " \
			  "unbuffered, with a conversion after them: %s (#764)\n"
	char	sized[256];
	int	want, got;

	/* The line's length is in it: three digits, so 100 sizes it. */
	want = snprintf(sized, sizeof sized, CONSOLE_LONG_LINE, 100, "this one");
	got = printf(CONSOLE_LONG_LINE, want, "this one");
	if (got == want)
	    printf("(hello_server): console: printf returned %d, the long "
		   "line's %d (#764)\n", got, want);
	else
	    printf("(hello_server): WRONG — console: printf returned %d, the "
		   "long line's %d (#764)\n", got, want);
#undef	CONSOLE_LONG_LINE
    }

    /*
     * Phase 4b (#253): if the operator passed "crash" as an argv,
     * fault deliberately to validate the Mach exception → POSIX
     * signal path.  Normal boot doesn't, so this is a no-op for
     * the regular smoke.
     */
    /*
     * Phase 4b crash-path is opt-in via an UROS_CRASH_SMOKE build
     * define — keeping the source unchanged here makes the normal
     * smoke deterministic.  See exc.c / hw exception path in
     * libposix-uros.  The opt-in mechanism was kept simple: a
     * one-liner #ifdef wrapper that maintainers can re-add when they
     * want to exercise the exception path locally.
     */
    for (int j = 1; j < argc; j++) {
        const char *a = argv[j];
        /* Manual strcmp — pick the last path component if argv was
         * mangled by bootstrap (e.g. argv[0] is the full ELF path). */
        const char *base = a;
        for (const char *p = a; *p; p++) if (*p == '/') base = p + 1;
        if (base[0] == 'c' && base[1] == 'r' && base[2] == 'a'
            && base[3] == 's' && base[4] == 'h' && base[5] == '\0') {
            printf("(hello_server): --crash requested, dereferencing NULL\n");
            *(volatile int *)0 = 42;
            printf("(hello_server): unreachable\n");
        }
    }

    /*
     * Step 4.5 (Phase 4 / #252): exercise the new POSIX signal path.
     * sigaction() registers the handler in libposix-uros's table, then
     * raise() takes the long way round — musl raise → SYS_tkill →
     * __uros_kill → proc_kill RPC → proc_server posts proc_signal_msg
     * on our signal_port → libposix-uros's handler thread receives it
     * and calls hello_sigusr1.  Anything visible on the console proves
     * the full client+server signal loop works end-to-end.
     */
    extern unsigned int __uros_my_pid;
    printf("(hello_server): signals: pid=%u\n", __uros_my_pid);
    {
        struct sigaction sa = { 0 };
        sa.sa_handler = hello_sigusr1;
        if (sigaction(SIGUSR1, &sa, NULL) != 0)
            printf("(hello_server): sigaction(SIGUSR1) failed\n");
        else
            printf("(hello_server): sigaction(SIGUSR1) installed\n");

        if (raise(SIGUSR1) != 0)
            printf("(hello_server): raise(SIGUSR1) failed\n");
        /* Yield long enough for the handler thread to pick up the msg
         * and run the handler before we move on. */
        for (int j = 0; j < 50 && !hello_handler_fired; j++)
            (void)syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 20);
        printf("(hello_server): handler_fired=%d\n", hello_handler_fired);
    }

    /*
     * Phase 5b (#255): fork() smoke.  Child prints once and
     * _exit(7); parent waitpid's and checks the encoded status.
     *
     * Ahead of the tests that spawn a program, and apart from them: it loads
     * nothing from a filesystem, so it does not wait for one (#582).
     */
    {
        extern int __uros_fork(void);
        extern int __uros_waitpid(int pid, int *status, int options);
        int forked_pid = __uros_fork();
        if (forked_pid < 0) {
            printf("(hello_server): fork() failed: %d\n", forked_pid);
        } else if (forked_pid == 0) {
            printf("(hello_server)[child]: hello from forked child, pid=%u\n",
                   __uros_my_pid);
            printf("(hello_server)[child]: about to _exit(7)\n");
            _exit(7);
        } else {
            printf("(hello_server): fork() -> child_pid=%d\n", forked_pid);
            int fst = 0;
            int fwr = __uros_waitpid(forked_pid, &fst, 0);
            if (fwr < 0)
                printf("(hello_server): waitpid(forked) failed: %d\n", fwr);
            else
                printf("(hello_server): waitpid(forked) -> pid=%d status=0x%x\n",
                       fwr, fst);
        }
    }

    /*
     * #234 Phase 7: spawn the first DYNAMIC binary (/hello_dyn, ET_DYN
     * with PT_INTERP=/lib/ld-musl-i386.so.1).  exec_server maps it + the
     * interpreter (the umbrella libc.so); ld-musl self-relocates, relocates
     * the program, runs musl startup and reaches main(), which mach_print's.
     * Same spawn+observe+terminate dance as hello_exec below.
     *
     * It and every test after it to the end of the /hello_exec block spawn
     * a program, and are asked only once exec_server and "/" are there
     * (#582).  Four arms -- /hello_dyn, /dlopen_test, #269's fork and
     * execve, the spawn of /hello_exec -- each said WRONG when it fails, and
     * counted at the end, which scripts/suite-i386.sh waits for: their
     * failures were printed for weeks as plain lines that no judge read.
     */
    printf("(hello_server): exec tests: started\n");
    int exec_asked = hello_wait_for_exec() == 0;
    unsigned int exec_passed = 0;
    if (exec_asked) {
        extern int __uros_spawn(const char *path, char *const argv[],
                                char *const envp[], mach_port_t *out_task,
                                mach_port_t *out_thread, unsigned int *out_pid,
                                int replace_self);
        extern int __uros_waitpid(int pid, int *status, int options);
        char *dyn_argv[] = { (char *)"hello_dyn", NULL };
        char *dyn_envp[] = { NULL };
        mach_port_t  dt = MACH_PORT_NULL, dth = MACH_PORT_NULL;
        unsigned int dpid = 0;
        int dr = __uros_spawn("/hello_dyn", dyn_argv, dyn_envp,
                              &dt, &dth, &dpid, 0 /* spawn child */);
        if (dr != 0) {
            printf("(hello_server): WRONG — __uros_spawn(/hello_dyn) failed: "
                   "%d\n", dr);
        } else {
            printf("(hello_server): spawned /hello_dyn pid=%u task=0x%x\n",
                   dpid, (unsigned)dt);
            for (int j = 0; j < 60; j++)
                (void)syscall_thread_switch(MACH_PORT_NULL,
                                            SWITCH_OPTION_WAIT, 20);
            (void)task_terminate(dt);
            int dst = 0;
            int dwr = __uros_waitpid((int)dpid, &dst, 0);
            if (dwr == (int)dpid)
                exec_passed++;
            else
                printf("(hello_server): WRONG — waitpid(/hello_dyn pid=%u) "
                       "-> %d\n", dpid, dwr);
        }
    }

    /*
     * #234 Phase 7 incr 4: spawn /dlopen_test, the dlopen end-to-end
     * smoke test.  Same spawn+observe+terminate pattern as hello_dyn
     * above; runs after it so the umbrella libc.so is proven to bring
     * a fresh task up before we ask it to dlopen a second .so.
     */
    if (exec_asked) {
        extern int __uros_spawn(const char *path, char *const argv[],
                                char *const envp[], mach_port_t *out_task,
                                mach_port_t *out_thread, unsigned int *out_pid,
                                int replace_self);
        extern int __uros_waitpid(int pid, int *status, int options);
        char *dl_argv[] = { (char *)"dlopen_test", NULL };
        char *dl_envp[] = { NULL };
        mach_port_t  dlt = MACH_PORT_NULL, dlth = MACH_PORT_NULL;
        unsigned int dlpid = 0;
        int dlr = __uros_spawn("/dlopen_test", dl_argv, dl_envp,
                               &dlt, &dlth, &dlpid, 0 /* spawn child */);
        if (dlr != 0) {
            printf("(hello_server): WRONG — __uros_spawn(/dlopen_test) "
                   "failed: %d\n", dlr);
        } else {
            printf("(hello_server): spawned /dlopen_test pid=%u task=0x%x\n",
                   dlpid, (unsigned)dlt);
            for (int j = 0; j < 60; j++)
                (void)syscall_thread_switch(MACH_PORT_NULL,
                                            SWITCH_OPTION_WAIT, 20);
            (void)task_terminate(dlt);
            int dlst = 0;
            int dlwr = __uros_waitpid((int)dlpid, &dlst, 0);
            if (dlwr == (int)dlpid)
                exec_passed++;
            else
                printf("(hello_server): WRONG — waitpid(/dlopen_test pid=%u) "
                       "-> %d\n", dlpid, dlwr);
        }
    }

    /*
     * Step 4.6 (Phase 5 / #254): spawn /hello_exec via the new
     * __uros_spawn primitive and waitpid for it.  __uros_spawn is the
     * same path execve() uses, but called explicitly here so we don't
     * have to suicide before we can observe the child finish.
     */
    if (exec_asked) {
        extern int  __uros_spawn(const char *path,
                                 char *const argv[], char *const envp[],
                                 mach_port_t *out_task,
                                 mach_port_t *out_thread,
                                 unsigned int *out_pid,
                                 int replace_self);
        extern int  __uros_waitpid(int pid, int *status, int options);

        char *argv_v[] = { (char *)"hello_exec", NULL };
        char *envp_v[] = { NULL };
        mach_port_t  child_task = MACH_PORT_NULL;
        mach_port_t  child_thread = MACH_PORT_NULL;
        unsigned int child_pid = 0;
        int sr = __uros_spawn("/hello_exec", argv_v, envp_v,
                              &child_task, &child_thread, &child_pid,
                              0 /* spawn child */);

        /*
         * #269 reproducer: fork() + execve() in child.  Drives the
         * kernel diagnostic prints in task_create / ref_task_port_locked.
         */
        extern int __uros_fork(void);
        printf("(hello_server): #269 repro — fork+execve\n");
        int xpid = __uros_fork();
        if (xpid < 0) {
            printf("(hello_server): WRONG — #269 fork() failed: %d\n", xpid);
        } else if (xpid == 0) {
            printf("(hello_server)[fxchild]: pid=%u, calling execve\n",
                   __uros_my_pid);
            char *xav[] = { (char *)"hello_exec", NULL };
            char *xev[] = { NULL };
            extern int __uros_execve(const char *p, char *const a[],
                                     char *const e[]);
            int er = __uros_execve("/hello_exec", xav, xev);
            printf("(hello_server)[fxchild]: execve returned %d\n", er);
            _exit(11);
        } else {
            /*
             * 🔴 THE PARENT ENDS WHAT IT STARTED (#576).
             *
             * The child execve's /hello_exec, which by design never exits: it
             * waits for its parent to kill it.  This went straight to
             * waitpid() and waited for ever -- so hello_server never reached
             * the task_terminate of the spawn below either, and both
             * hello_exec outlived the boot, spinning.  On one processor that
             * starved pthread_test's arm [24].
             *
             * The exec is waited for as proc_server sees it, then a beat
             * for the new image to print, the same beat the spawn below
             * gives its child; then SIGKILL through proc_server, which
             * terminates the task; then the waitpid, which now returns.
             *
             * 🔴 THE EXEC IS SEEN, NOT ASSUMED (#582).  The kill ends the
             * child whatever it is doing, so its status says nothing of the
             * exec: one killed while its execve was still on the way leaves
             * 0x9 as surely as one killed after.  A fixed beat stood here,
             * and was taken as the exec's time.
             */
            int seen = 0;
            for (unsigned int j = 0; j < HELLO_EXEC_STEPS && seen == 0; j++) {
                seen = hello_proc_is((unsigned)xpid, "hello_exec");
                if (seen == 0)
                    (void)syscall_thread_switch(MACH_PORT_NULL,
                                                SWITCH_OPTION_WAIT, 100);
            }
            for (int j = 0; j < 30; j++)
                (void)syscall_thread_switch(MACH_PORT_NULL,
                                            SWITCH_OPTION_WAIT, 20);
            int kr_kill = kill(xpid, SIGKILL);
            int xst = 0;
            int xwr = __uros_waitpid(xpid, &xst, 0);
            printf("(hello_server): #269 kill(SIGKILL)=%d, waitpid -> wr=%d "
                   "status=0x%x\n", kr_kill, xwr, xst);
            /*
             * Became /hello_exec, and then killed, is the one right end: a
             * child whose execve returned leaves by its own _exit(11),
             * status 0xb00, before the kill finds it -- as all 111 of
             * October's that #582 counted did.
             */
            if (seen != 1)
                printf("(hello_server): WRONG — #269's child never became "
                       "/hello_exec in /proc/%d/stat: %s\n", xpid,
                       seen == 0 ? "not in the time given"
                       : seen == -1 ? "it ended first"
                       : "the stat could not be read");
            else if (xwr != xpid || !WIFSIGNALED(xst) || WTERMSIG(xst) != SIGKILL)
                printf("(hello_server): WRONG — #269's child was not ended by "
                       "its parent's SIGKILL: wr=%d status=0x%x\n", xwr, xst);
            else
                exec_passed++;
        }

        /*
         * 🔴 THE #256 PTHREAD SMOKE IS GONE, AND ITS REASON WITH IT (#569).
         *
         * A worker and a pthread_create/join around it lived here behind
         * `#ifdef UROS_PTHREAD_SMOKE', which nothing defines, under a comment
         * saying pthread_create "hangs in the post-clone setup" and that a
         * later phase would dig into it.  That was true when it was written
         * and has not been for a long time: pthread_test runs in the bundle
         * and reports 32 of 32 on both targets, which is a far better answer
         * to the same question than two printf in a server.
         *
         * So what stood here was a disabled test kept alive by a comment
         * describing a world that no longer exists -- which is worse than no
         * test, because a reader finds it and believes the explanation.
         */

        if (sr != 0) {
            printf("(hello_server): WRONG — __uros_spawn(/hello_exec) failed: "
                   "%d\n", sr);
        } else {
            printf("(hello_server): spawned /hello_exec pid=%u task=0x%x\n",
                   child_pid, (unsigned)child_task);
            /* hello_exec is a Mach-level test program that mach_print's
             * its AUXV and then spins forever, expecting the parent to
             * kill it.  Give it a beat to print, then task_terminate;
             * proc_server's dead-name handler will mark pid zombie and
             * unblock our waitpid via proc_subscribe_exit. */
            for (int j = 0; j < 30; j++)
                (void)syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 20);
            (void)task_terminate(child_task);
            int status = 0;
            int wr = __uros_waitpid((int)child_pid, &status, 0);
            if (wr < 0)
                printf("(hello_server): waitpid failed: %d\n", wr);
            else
                printf("(hello_server): waitpid -> pid=%d status=0x%x\n",
                       wr, status);
            if (wr == (int)child_pid)
                exec_passed++;
            else
                printf("(hello_server): WRONG — waitpid(/hello_exec pid=%u) "
                       "-> %d\n", child_pid, wr);
        }
        printf("(hello_server): exec tests: %u of 4 arms passed%s\n",
               exec_passed, exec_passed == 4 ? "" : " -- WRONG");
    }

    /*
     * Step 5: Allocate our service port.
     *
     * On Mach 4, the original used a hardcoded HELLO_SERVER_PORT
     * with mach_port_allocate_name().  On OSF Mach we allocate
     * dynamically — the port name is assigned by the kernel.
     */
    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE,
			    &hello_port);
    if (kr != KERN_SUCCESS) {
	printf("(hello_server): port allocate failed: %d\n", kr);
	_exit(1);
    }

    /* Make a send right so others could send to us */
    kr = mach_port_insert_right(mach_task_self(),
				hello_port, hello_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr != KERN_SUCCESS) {
	printf("(hello_server): insert send right failed: %d\n", kr);
	_exit(1);
    }

    printf("(hello_server): allocated service port 0x%x\n", hello_port);

    /*
     * Step 6: Enumerate all ports in our task (diagnostic).
     */
    enumerate_ports();
    check_port_status(hello_port);

    /*
     * Step 6.5: #216 v2.1 enforcement probe.  hello_server's manifest
     * declares zero caps_required, so any cap_request must come back
     * as CAP_ERR_NOT_IN_MANIFEST (2413) when the per-task cap_port is
     * in use.  When TASK_CAP_PORT isn't set (bootstrap without a
     * manifest, or pre-#216 bootstrap), we expect CAP_ERR_NONE
     * because the legacy well-known path is permissive — that's a
     * cleanly reportable state, not a failure.
     */
    {
	struct uros_cap probe;
	kern_return_t pk;

	printf("(hello_server): manifest enforcement probe — "
	       "mach_cap_port=0x%x\n", mach_cap_port);
	pk = cap_request(RESOURCE_BLK_DEVICE, 0xdeadbeefULL,
			 CAP_OP_BLK_READ, 0, &probe);
	if (pk == CAP_ERR_NOT_IN_MANIFEST) {
	    printf("(hello_server): probe -> CAP_ERR_NOT_IN_MANIFEST "
		   "— enforcement works\n");
	} else if (pk == KERN_SUCCESS) {
	    printf("(hello_server): probe -> KERN_SUCCESS "
		   "— WRONG, a capability outside the manifest was issued "
		   "(#1107)\n");
	} else {
	    printf("(hello_server): probe -> kr=%d — WRONG, neither the "
		   "manifest's refusal nor a capability (#1107)\n", pk);
	}
    }

    /*
     * Step 7: Tell the bootstrap we're done initializing.
     * This unblocks loading of subsequent servers (if serialized).
     */
    bootstrap_completed(bootstrap_port, mach_task_self());

    printf("(hello_server): bootstrap_completed, entering message loop\n");

    /*
     * Step 7.5 (Phase 3 / #262): POSIX file I/O smoke over libvfs.
     * Done after bootstrap_completed so ext_server can mount "/".
     */
    hello_posix_fs_smoke();
    hello_posix_fork_fd_smoke();
    hello_posix_exec_fd_smoke();

    /*
     * Step 8: Message receive loop.
     */
    message_loop();

    printf("(hello_server): exiting\n");
    return 0;
}
