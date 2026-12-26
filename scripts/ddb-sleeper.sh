#!/bin/sh
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# Does the debugger walk a thread that is asleep? (#428, #1078)
#
# A thread that sleeps keeps its frames, and `T' starts from the frame pointer
# that the switch saved and walks them.  -L (GRUB entry 11) puts a thread to
# sleep in sleeper_waits(), called by sleeper_calls(), and opens the prompt:
# the walk has to name both, the inner one first, and after them the function
# the thread began in and the one that every thread's stack begins in.
#
# Usage:  ddb-sleeper.sh [LOG]
# Exit:   0 it named them · 1 it did not, or the prompt never opened
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
. "$(dirname "$0")/ddb-common.sh"	# count, wait_for, ask (#428)
LOG=${1:-$HOME/uros-tests/ddb-sleeper.log}
iso_for_entry "a thread asleep, for the debugger" || exit 1
IN=$(mktemp -u /tmp/ddb-sleeper.XXXXXX); mkfifo "$IN"; : > "$LOG"
qemu-system-x86_64 -cpu max -smp 4 -cdrom "$REPO/uros/build-x86_64/uros-x86_64.iso" \
	-nographic -serial mon:stdio -no-reboot < "$IN" > "$LOG" 2>&1 &
Q=$!; exec 3>"$IN"

wait_for 'ddb> ' || { echo "FAILED: the prompt never opened"; kill $Q 2>/dev/null; rm -f "$IN"; exit 1; }
TH=$(grep -aoE 'sleeper: thread 0x[0-9a-f]+ sleeps' "$LOG" | head -n 1 | grep -oE '0x[0-9a-f]+' || true)
[ -z "$TH" ] || ask "T $TH" || true
printf 'c\n' >&3; sleep 1
kill $Q 2>/dev/null || true; wait $Q 2>/dev/null || true; exec 3>&-; rm -f "$IN"

[ -n "$TH" ] || { echo "FAILED: the kernel put no thread to sleep: $(grep -a 'sleeper:' "$LOG" | head -n 1)"; exit 1; }
# The names of the frames after `T', in the order the walk gave them.
WALK=$(sed -n '/ddb> *T /,/ddb> *c/p' "$LOG")
NAMES=$(printf '%s\n' "$WALK" | grep -aoE '<(sleeper_waits|sleeper_calls|sleeper_body|context_thread_start)\+' | tr -d '<+' | tr '\n' ' ')
if [ "$NAMES" = "sleeper_waits sleeper_calls sleeper_body context_thread_start " ]; then
	echo "PASS: the walk of a sleeping thread named the functions it sleeps under, down to its first"
else
	echo "FAILED: the walk of thread $TH named \"$NAMES\""
	printf '%s\n' "$WALK" | head -n 30
	exit 1
fi
