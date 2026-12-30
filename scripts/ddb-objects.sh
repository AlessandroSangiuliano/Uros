#!/bin/sh
# Do the debugger's three views of the kernel agree? (#428)
#
# A command that walks a kernel structure is exactly as trustworthy as the
# walk, and this issue already produced one that was not: Mach's typed queues
# read as intrusive lists gave addresses, flag names and wait events that were
# all noise, and it LOOKED like a thread list.
#
# So this does not check that something was printed.  It reads three counters
# maintained by three subsystems that never consult each other --
#
#   the zone named "threads", counted by zalloc
#   the processor set's thread list, linked by the scheduler
#   every task's own list of threads, linked as each is made
#
# -- off a single prompt, and refuses the run if they disagree.  A wrong walk
# breaks the agreement instead of producing plausible output.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
. "$(dirname "$0")/ddb-common.sh"	# boot_iso, end_boot, count, wait_for, ask (#428, #1120)
LOG=${1:-$HOME/uros-tests/ddb-objects.log}
iso_for_entry "stay up, debugger armed" || exit 2
boot_iso
fail() { echo "FAILED: $1"; exit 1; }

wait_for 'staying up on request' || fail "the kernel did not stay up"
sleep 2; printf '\034' >&3; wait_for 'ddb> ' || fail "could not get in"
ask l || true; ask k || true; ask z || true
printf 'c\n' >&3; sleep 1
end_boot

# The scheduler's view: the count the set declares, and the rows actually walked.
DECLARED=$(grep -a 'threads in the default set' "$LOG" | head -1 | awk '{print $1}')
WALKED=$(sed -n "/threads in the default set/,/ddb> /p" "$LOG" | count_stdin '^  0xffff')
# zalloc's view.
ZONED=$(grep -aE '^  [0-9]+\s+[0-9]+\s+[0-9]+\s+threads' "$LOG" | head -1 | awk '{print $2}')
# The tasks' view.
OWNED=$(grep -a 'threads in all the tasks' "$LOG" | head -1 | awk '{print $1}')

echo "pset declares $DECLARED · list walked $WALKED · zone \"threads\" $ZONED · owned by the tasks $OWNED"
[ -n "$DECLARED" ] && [ -n "$WALKED" ] && [ -n "$ZONED" ] && [ -n "$OWNED" ] \
	|| { echo "FAILED: one of the four numbers was not reported"; exit 1; }
[ "$DECLARED" = "$WALKED" ] || { echo "FAILED: the set declares $DECLARED threads and the walk found $WALKED"; exit 1; }
[ "$ZONED" -ge "$WALKED" ] || { echo "FAILED: zalloc has $ZONED threads but the list walked $WALKED"; exit 1; }
[ "$OWNED" = "$WALKED" ] || { echo "FAILED: the tasks own $OWNED threads and the set has $WALKED"; exit 1; }
echo "PASS: three independent counters agree"
