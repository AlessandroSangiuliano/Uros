#!/usr/bin/awk -f
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# long-lines.awk -- lines on the console longer than the bound within which a
# task's line reaches the wire whole (#802).
#
# consolewrite() holds the console for one line, or CONSOLE_CHUNK (256) bytes
# of a line, whichever is shorter (#551, x86_64/cpu/console_cdev.c): past 256
# bytes a task's line leaves in two holds, and another writer can land between
# them.  act_test [23]'s 303-byte line took char_server's announcement of the
# klog forwarder at byte 256 in a campaign in October, and fork_cap_test [4]'s
# 328-byte line took the same announcement in three boots of entry 14 @char at
# four processors on 02/12/2026.  The bound was written down (#578) and kept
# by nobody: a test that printed past it passed, until the boot in which
# another writer fell into the gap.  This prints every line longer than 256
# bytes that is not named below, so that a new one fails on its first boot.
#
# Named, and expected past the bound:
#   - lines the kernel prints.  kern/printf.c holds printf_lock for a whole
#     call, whatever its length (printf_writer_take() to printf_writer_give()),
#     so another processor's writer does not land inside one; an interrupt on
#     the holder's own processor that prints takes the path without the lock
#     and can, at any length, which no bound on a line keeps out (#599).  The
#     prefixes are those of the kernel's own lines, in mach_kernel/x86_64/
#     (boot/boot_c.c, syscall/syscall.c, ddb/cons_cost.c, cpu/quiet_census.c,
#     time/hpet_event.c, pmap/collect_bench.c, trap/wait_preempt_test.c, and
#     cpu/hwp.c, whose two are the metal's: a guest here has neither HWP nor
#     APERF and MPERF) and in kern/syscall_profile.c, the header of a dump of
#     the trap phase profile, which only a kernel built with the profile
#     prints: not named, it failed every boot of such a kernel (#1154);
#   - pthread_test's 300 characters through mach_print, which the kernel cuts
#     at 255 and marks, there to cross the bound on purpose (#763);
#   - char_test [4]'s writes of 4096 bytes to the tty, there to go past
#     uart.so's transmit ring on purpose.
#
# Counted in BYTES, as the console counts them: run it under LC_ALL=C.  The
# carriage return is taken off.  The run's conditions block is the harness's
# record and not the guest's output (#618), and is not read; nor are qemu's own
# messages, which come before it under a header of their own (#613), and what the
# host's checks print after them.  One of qemu's names a disk's file by its whole
# path, and entry 87, whose disk refuses a flush, passed or failed by the name of
# the directory it was booted from (#965).
BEGIN {
	n = 0
	named[n++] = "^UrMach x86-64: "
	named[n++] = "^quiet_census: "
	named[n++] = "^clock_event: "
	named[n++] = "^pmap_bench: "
	named[n++] = "^wait_preempt: "
	named[n++] = "^hwp: on in "
	named[n++] = "^clock: at bring-up, "
	named[n++] = "^syscall_profile trap "
	named[n++] = "^pthread_test: 300 characters through mach_print "
	named[n++] = "^char_test: \\[4\\] write [0-9]+ of [0-9]+, [0-9]+ bytes, past uart\\.so's transmit ring"
}
/^=== qemu's own messages / || /^=== run conditions \(#516\) ===/ { skip = 1 }
skip {
	if ($0 ~ /^=== end run conditions ===/)
		skip = 0
	next
}
{
	line = $0
	sub(/\r$/, "", line)
	if (length(line) <= 256)
		next
	for (i = 0; i < n; i++)
		if (line ~ named[i])
			next
	printf "%d: %d bytes: %s...\n", NR, length(line), substr(line, 1, 100)
}
