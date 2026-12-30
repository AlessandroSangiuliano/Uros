#!/bin/sh
# Enter the debugger on a RUNNING machine, from the console (#428).
#
# Boots the entry titled "stay up, debugger armed", waits until the kernel is
# past its self-tests and running threads, then types the break character and
# waits for the prompt.  No fault is involved: this is the door that was
# missing, the one for a machine that has stopped answering rather than died.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
. "$(dirname "$0")/ddb-common.sh"	# boot_iso, end_boot, count, wait_for, ask (#428, #1120)
LOG=${1:-$HOME/uros-tests/ddb-break.log}
iso_for_entry "stay up, debugger armed" || exit 2
boot_iso
# Wait for the kernel to be up and ticking -- the door is polled from the tick,
# so typing before the first tick would prove nothing about the door.
# One command, and wait for the prompt to come back before the next.
#
# ⚠️ Firing them a fixed interval apart mixes the answers into whatever the
# kernel is printing, and a reader then scores the command as having answered
# nothing.  That happened, and a working backtrace was nearly reported as
# broken.

# ── The console door, on a machine that is actually running ───────────
#
# That entry is `-rS': the kernel parks the thread that would reach
# bootstrap_create and idles instead, so there is a live machine to break
# into.  Every other entry stops within milliseconds of its first tick, which
# is why this door went written and undemonstrated.
if ! wait_for 'staying up on request'; then
	echo "FAILED: the kernel did not stay up — wrong entry?"
	exit 1
fi

# Let it idle a while, so the prompt cannot be an accident of the boot still
# being in progress.  Several ticks must pass with nothing happening.
sleep 3
grep -aq 'ddb> ' "$LOG" && { echo "FAILED: the prompt was already open before anything was typed"; exit 1; }

printf '\034' >&3          # Ctrl-\, the break character
if ! wait_for 'ddb> '; then
	echo "FAILED: the break character did not open the prompt on a running machine"
	exit 1
fi
echo "the break character opened the prompt on a running machine"

for c in r t p l; do ask "$c" || break; done

printf 'c\n' >&3; sleep 1
printf '\034' >&3          # Ctrl-\, the break character
sleep 2
sleep 1
end_boot
echo "log: $LOG"
