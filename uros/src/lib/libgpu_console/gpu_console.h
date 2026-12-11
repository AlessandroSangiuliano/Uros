/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * libgpu_console — generic "mirror printf to gpu_server" client.
 *
 * Once the in-kernel VGA driver leaves (#199) the kernel "console"
 * device is serial-only.  Servers that want their printf output to
 * also appear on screen (i.e. all of them, except early-boot kernel
 * code which has no choice but serial) link this library and call
 * gpu_console_init() once after they have a bootstrap_port and the
 * name_server is reachable.
 *
 * After init, on i386, every libsa_mach printf is mirrored to the log's
 * surface via the printf hook installed in libsa_mach (see
 * `printf_set_mirror`).  #204: each surface a task writes, and the display
 * it switches and scrolls, is a handle opened the first time, with a
 * capability for that resource the task's manifest must grant.  Failures
 * are silent: gpu_server unreachable, a capability refused, send error —
 * all degrade to "serial only", the caller's printf path keeps working.
 *
 * This is a generalisation of the bootstrap-private log_forwarder
 * landed in #198: same idea, but reusable from every userspace task.
 */

#ifndef _LIBGPU_CONSOLE_H_
#define _LIBGPU_CONSOLE_H_

#include <stddef.h>
#include <stdint.h>
#include <mach/kern_return.h>	/* gpu_console_sync() */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Find gpu_server.  Returns 0 once "gpu" is found, < 0 if it is not
 * (caller treats failure as non-fatal — kernel serial console keeps
 * working).  Idempotent: subsequent calls are no-ops.  #204: it asks for
 * no capability on x86-64; a handle is opened when the task first writes.
 *
 * On i386 it mirrors the task's printf onto the log's surface, if the
 * task's manifest lets it write there (#204), and the
 * optional `tag` is a short label (≤ 16 chars) prepended to every
 * mirrored line so the screen makes it clear which task is printing;
 * NULL disables it.  On x86-64 there is no mirror and `tag` is not used:
 * the kernel's log ring has every task's line there, and bootstrap draws
 * it on the log's surface (#1103).
 */
int  gpu_console_init(const char *tag);

/*
 * Async / retrying init (#209).  Spawns a short-lived detached
 * pthread that retries gpu_console_init() every retry_ms, up to
 * max_tries.  On success the printf hook is installed (on i386, see
 * gpu_console_init) and the thread exits.  Returns 0 if the worker started, < 0 only on
 * pthread_create failure.
 *
 * Use this from servers that boot before gpu_server (today
 * cap_server) — sync init would just fail forever there.  Once a
 * sync or async init has succeeded, every subsequent call is a
 * no-op.
 *
 * Defaults if a value is 0: retry_ms = 100, max_tries = 50
 * (~5 seconds of total retry budget).
 */
int  gpu_console_init_async(const char *tag,
			    unsigned int retry_ms,
			    unsigned int max_tries);

/*
 * Push a chunk of text directly through the gpu mirror, bypassing
 * any libsa_mach hook.  Useful for tasks that don't use the libsa_mach
 * printf path (e.g. raw dumps from a custom logger).  No-op if init
 * failed or wasn't called.
 */
void gpu_console_puts(const char *buf, size_t len);

/*
 * Virtual text surfaces (#204/#364).  gpu_console_puts_surface writes a
 * chunk to a specific on-screen surface: surface 0 is the system
 * console (identical to gpu_console_puts), higher ids are VTs (the
 * console TTY writes the shell's output to surface 1, keeping it off
 * the system log).  gpu_console_set_active_surface makes `surface` the
 * one shown on the physical display — the VT switch.  No-ops if the
 * gpu mirror was never brought up.
 */
void gpu_console_puts_surface(uint32_t surface, const char *buf, size_t len);
void gpu_console_set_active_surface(uint32_t surface);

/*
 * Scroll the on-screen surface through its scrollback by `delta` rows
 * (> 0 = up into history, < 0 = down toward live).  Any fresh output
 * snaps the view back to the bottom.  No-op if the mirror is down.
 */
void gpu_console_scroll(int delta);

/*
 * #204: answered once everything this task sent gpu_server is drawn, as
 * text_sync -- asked on a handle the task holds, the display's or a
 * surface's.  KERN_FAILURE when it holds none.  For a task that must know
 * the screen shows what it sent, as a test that reads the screen back does.
 */
kern_return_t gpu_console_sync(void);

#ifdef __cplusplus
}
#endif

#endif /* _LIBGPU_CONSOLE_H_ */
