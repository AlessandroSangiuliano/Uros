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
# the thread began in and the one that every thread's stack begins in.  And
# `l' has to say of it which function that was, since a thread of the kernel
# has no other name.
#
# It makes another and does not let it go: `T' on that one has to say that it
# never ran, and what it is to begin in, and walk nothing.
#
# Usage:  ddb-sleeper.sh [LOG]
# Exit:   0 it said all of it · 1 it did not, or the prompt never opened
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
NEW=$(grep -aoE 'sleeper: thread 0x[0-9a-f]+ was made' "$LOG" | head -n 1 | grep -oE '0x[0-9a-f]+' || true)
[ -z "$TH" ] || ask "T $TH" || true
[ -z "$NEW" ] || ask "T $NEW" || true
ask "l" || true
printf 'c\n' >&3; sleep 1
kill $Q 2>/dev/null || true; wait $Q 2>/dev/null || true; exec 3>&-; rm -f "$IN"

[ -n "$TH" ] && [ -n "$NEW" ] || { echo "FAILED: the kernel did not make both threads: $(grep -a 'sleeper:' "$LOG" | head -n 1)"; exit 1; }
# What the prompt answered to command $1, up to the next prompt.
answer() { tr -d '\r' < "$LOG" | sed -n "/ddb> *$1\$/,/ddb> *\(T 0x\|[lc]\$\)/p" | sed -n '2,$p' | grep -v 'ddb> '; }
bad=0
no() { echo "FAILED: $1"; answer "$2" | head -n 30; bad=1; }

# The names of the frames, in the order the walk gave them.
NAMES=$(answer "T $TH" | grep -aoE '<(sleeper_waits|sleeper_calls|sleeper_body|context_thread_start)\+' | tr -d '<+' | tr '\n' ' ')
[ "$NAMES" = "sleeper_waits sleeper_calls sleeper_body context_thread_start " ] ||
	no "the walk of thread $TH, asleep, named \"$NAMES\"" "T $TH"
answer "T $NEW" | grep -aq 'it has never run: it is to begin in <sleeper_never>' ||
	no "\`T' did not say that thread $NEW never ran and is to begin in sleeper_never()" "T $NEW"
answer "l" | grep -a "$TH" | grep -aq 'began in <sleeper_body>' ||
	no "\`l' did not say that thread $TH began in sleeper_body()" "l"
[ $bad = 0 ] || exit 1
echo "PASS: the walk of a sleeping thread named the functions it sleeps under, down to its first; one never let go was said to have never run"
