/*
 * uros_syscall_stub.c — weak placeholder syscall dispatcher (#234 incr 2a).
 *
 * Building musl as a shared library links libc.so with -Wl,--no-undefined,
 * so the patched arch/i386/syscall_arch.h (which routes every __syscallN to
 * an external __uros_syscallN, see #250) would otherwise fail to link: the
 * real dispatcher lives in libposix-uros, a *separate* archive that the
 * dynamic linker (== libc.so itself) cannot depend on — the ldso must be
 * self-contained.
 *
 * Increment 2a only needs libc.so / ld-musl-i386.so.1 to *link* so the
 * shared-build glue and the exec_server PT_INTERP hand-off can be exercised
 * structurally.  These definitions are therefore WEAK and return -ENOSYS:
 * any real Uros image links libposix-uros, whose strong __uros_syscallN
 * symbols override these stubs.  Increment 2b (the umbrella libc.so) bundles
 * the real dispatcher + Mach/VFS stack directly into libc.so and these
 * weak stubs simply drop out.
 *
 * Author: Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * License: MIT
 */

#include <errno.h>

#define UROS_SYS_STUB __attribute__((__weak__))

UROS_SYS_STUB long __uros_syscall0(long n)
{ (void)n; return -ENOSYS; }

UROS_SYS_STUB long __uros_syscall1(long n, long a1)
{ (void)n; (void)a1; return -ENOSYS; }

UROS_SYS_STUB long __uros_syscall2(long n, long a1, long a2)
{ (void)n; (void)a1; (void)a2; return -ENOSYS; }

UROS_SYS_STUB long __uros_syscall3(long n, long a1, long a2, long a3)
{ (void)n; (void)a1; (void)a2; (void)a3; return -ENOSYS; }

UROS_SYS_STUB long __uros_syscall4(long n, long a1, long a2, long a3, long a4)
{ (void)n; (void)a1; (void)a2; (void)a3; (void)a4; return -ENOSYS; }

UROS_SYS_STUB long __uros_syscall5(long n, long a1, long a2, long a3,
                                   long a4, long a5)
{ (void)n; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; return -ENOSYS; }

UROS_SYS_STUB long __uros_syscall6(long n, long a1, long a2, long a3,
                                   long a4, long a5, long a6)
{ (void)n; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
  return -ENOSYS; }

/*
 * Two more externs the patched asm stubs reach for (clone.s →
 * __uros_clone, __set_thread_area.s → __uros_set_thread_area_tp; see
 * UROS_PATCHES.md #256/#258).  Same weak-stub treatment so libc.so
 * links standalone in 2a; libposix-uros provides the strong versions.
 * Signatures must match libposix-uros so 2b overrides cleanly.
 */
UROS_SYS_STUB int __uros_clone(int (*fn)(void *), void *stack, int flags,
                               void *arg, int *ptid, void *newtls, int *ctid)
{ (void)fn; (void)stack; (void)flags; (void)arg;
  (void)ptid; (void)newtls; (void)ctid; return -ENOSYS; }

UROS_SYS_STUB int __uros_set_thread_area_tp(void *tp)
{ (void)tp; return -ENOSYS; }

/* x86-64's __unmapself.s reaches for this one (#414). */
UROS_SYS_STUB void __uros_unmapself(void *base, unsigned long size)
{ (void)base; (void)size; }

/*
 * __libc_start_main reaches for this one (#929): libposix-uros's start of a
 * program that comes in through crt1.  Here only so that musl's own libc.so
 * links under --no-undefined; libc-musl.a is made without this file, and the
 * umbrella libc.so links libposix-uros's strong one over it.
 */
UROS_SYS_STUB void __uros_start_personality(void)
{ }

/* _Fork() reaches for this one (#1201): libposix-uros's fork. */
UROS_SYS_STUB int __uros_fork(const void *mask)
{ (void)mask; return -ENOSYS; }

/*
 * posix_spawn() reaches for this one (#1165): libposix-uros's spawn of a new
 * task.  Here only so that musl's own libc.so links under --no-undefined, as
 * the ones above; a program that runs links libposix-uros's strong one.
 */
UROS_SYS_STUB int __uros_posix_spawnx(void *res, const char *path, int search,
	const void *ops, int nops, int flags, int pgrp, const void *mask,
	const void *def, char *const argv[], char *const envp[])
{
	(void)res; (void)path; (void)search; (void)ops; (void)nops;
	(void)flags; (void)pgrp; (void)mask; (void)def; (void)argv; (void)envp;
	return ENOSYS;
}
