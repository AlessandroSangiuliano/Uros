#!/bin/sh
# Drive the x86-64 debugger prompt headlessly (#428).
#
# The one done-when of #428 that had never been demonstrated is "DDB can be
# entered": every log on this target is a self-test run, and a self-test run
# never opens the prompt.  Reading the code and believing it is exactly the
# habit that let five defects through in #453.
#
# So this boots the entry titled "debugger entry" (-rB: debugger armed,
# Debugger() called from ordinary kernel context), waits for the prompt to ACTUALLY appear on the
# wire, then types at it and reads the answers back.
#
# ⚠️ Waits for the prompt rather than sleeping a guessed number of seconds.
# A driver that types before the prompt is there feeds its commands to the
# boot messages and then reports that the debugger answered nothing.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
. "$(dirname "$0")/ddb-common.sh"	# iso_for_entry, boot_iso, end_boot, wait_for (#750, #1120)
LOG=${1:-$HOME/uros-tests/ddb-drive.log}

iso_for_entry "debugger entry" || exit 2
boot_iso

if ! wait_for 'ddb> '; then
	echo "FAILED: the prompt never appeared — the debugger was not entered"
	exit 1
fi
echo "prompt reached"

for cmd in r t c; do
	printf '%s\n' "$cmd" >&3
	sleep 1
done

wait_for 'Debugger() RETURNED' || true
sleep 1
end_boot
echo "log: $LOG"
