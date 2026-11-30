/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * dyn_bootstrap.c — wire mach_init() into the dynamic-task startup
 * (#234 Phase 7 increment 4).
 *
 * Background
 * ----------
 * Static Uros binaries call mach_init() explicitly from their startup
 * paths.  That populates the well-known port globals (bootstrap_port,
 * name_server_port, environment_port, service_port, mach_cap_port) by
 * combining task_get_special_port(TASK_BOOTSTRAP_PORT) with
 * mach_ports_lookup(task_self).
 *
 * A dynamic task linked against the umbrella libc.so runs musl's
 * __libc_start_main → __libc_start_init → __init_array → main; musl
 * does not know about Mach and never calls mach_init().  Result: every
 * Mach-flavoured library call inside the dynamic task saw
 * MACH_PORT_NULL for the well-known ports and failed — surfaced by
 * vfs_open() at the first dlopen() in the #234 incr 4 QEMU run
 * (2026-05-23).
 *
 * Fix
 * ---
 * This source file is part of libposix-uros-pic only.  When that
 * archive is folded into libc.so via --whole-archive, the constructor
 * below ends up in libc.so's .init_array and runs at libc startup,
 * before main(), before any user code can touch a Mach port.  Static
 * binaries link the non-pic libposix-uros (without this file) and
 * keep their explicit mach_init() call path.
 *
 * Why not all of mach_init()?
 * ---------------------------
 * mach_init() is crt0's start, and a program of libc.so needs two of
 * its steps: the task's port seeded, with the reply port, by
 * mach_task_self_init() (mig_support.c, #645), and the well-known ports
 * looked up by mach_init_ports().  __uros_start_personality() makes
 * those.  The rest is no program of libc.so's to want: page zero is
 * reserved by exec_server for every task it loads (#421), and by
 * bootstrap for what it loads, and vm_page_size and the RPC glue vector
 * are read by nothing libc.so holds -- its malloc is musl's, and
 * round_page() rounds by PAGE_MASK.  Two start-up files defined the
 * same globals once, and that was why this said a name could not be
 * called; libmach has one now (#647).
 *
 * The Uros personality tail (#375)
 * --------------------------------
 * Seeding the ports is only half of what a static task gets before
 * main().  Static binaries run crt0's __uros_libc_init(), whose first
 * half hands musl the environment and the program's name (#916) and
 * brings up musl TLS + the stack canary, and whose second half
 * wires the Uros POSIX personality: __uros_signals_init() (which
 * proc_register()s us — so __uros_my_pid / __uros_proc_port become
 * valid and printf can find the session's controlling tty instead of
 * falling back to the raw mach_print console) and
 * __uros_absorb_inherited_fds() (which reclaims any fd table execve
 * handed over).
 *
 * A dynamic task does NOT need the first half — musl's real
 * __libc_start_main already ran __init_libc, which set __environ and
 * __progname from the entry stack exec_server built and ran __init_tls +
 * __init_ssp from the true SysV auxv before .init_array, so this
 * constructor executes with all of it already live.  Calling __uros_libc_init() wholesale
 * would redo (and disturb) that.  So we run only its personality tail
 * here, giving dynamic tools the same proc identity + ctty routing as
 * static ones.
 *
 * #929: the seeding and the tail are __uros_start_personality(), in
 * uros_start.c, which musl's __libc_start_main() calls as well, for a
 * program linked statically with a plain -lc that comes in through crt1
 * too.  This constructor runs first, inside libc.so before the program's
 * crt1, and the later call finds the work done.
 */

void __uros_start_personality(void);

__attribute__((constructor))
static void
__uros_dyn_bootstrap(void)
{
    __uros_start_personality();
}
