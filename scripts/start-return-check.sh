#!/usr/bin/env bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# #771: the verdict on a -l boot (GRUB entry 58, "a first function that
# returns").
#
# The kernel does not survive the question -- a thread's first function that
# returns has nowhere to go, and the machine stops -- so the answer is read from
# the log run-x86_64.sh wrote:
#
#   PASS       thread_begin_trampoline's panic, naming start_return_body, and
#              not context_thread_start's, which knows only that "a thread
#              function" returned: the named one came first and stopped it;
#   WRONG      the nameless panic, or none at all after the probe started its
#              thread, or one of the probe's own WRONG lines;
#   NOT ASKED  the probe never started its thread, so nothing returned.
#
# Prints one line, PASS, WRONG or NOT ASKED; exits 0, 1 or 2.
set -u
LOG=${1:?usage: start-return-check.sh LOG}
if [ ! -r "$LOG" ]; then
	echo "start-return-check: NOT ASKED — no log at $LOG"
	exit 2
fi

named='thread [^ ]+: its first function, [^ ]+ <start_return_body\+0x0>, returned'
made='start_return: thread [^ ]+ has a first function that returns'

if LC_ALL=C grep -aqE 'start_return: WRONG' "$LOG"; then
	echo "start-return-check: WRONG — $(LC_ALL=C grep -aoE 'start_return: WRONG.*' "$LOG" | head -n 1)"
	exit 1
fi
if ! LC_ALL=C grep -aqE "$made" "$LOG"; then
	echo "start-return-check: NOT ASKED — the probe never started its thread"
	exit 2
fi
if LC_ALL=C grep -aqF 'a thread function returned' "$LOG"; then
	echo "start-return-check: WRONG — the function returned into context_thread_start's nameless panic: the trampoline did not name it"
	exit 1
fi
if LC_ALL=C grep -aqE "panic\(cpu [0-9]+\): $named" "$LOG"; then
	echo "start-return-check: PASS — $(LC_ALL=C grep -aoE "$named" "$LOG" | head -n 1)"
	exit 0
fi
echo "start-return-check: WRONG — the probe started its thread and no panic named its first function"
exit 1
