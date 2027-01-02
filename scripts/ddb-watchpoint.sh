#!/bin/sh
# Does a watchpoint stop the kernel when memory is written? (#428)
#
# Set on clock_tick_delivered, which the timer handler increments a hundred
# times a second on every processor.  A watchpoint that works fires within ten
# milliseconds; one that does not is not slow, it is broken.
#
# ⚠️ The point of the test is the SECOND half: that it stops on a WRITE, and
# that removing it stops that.  A stop that happened for any other reason
# would read the same in the log, so the reason is checked, not just the stop.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
. "$(dirname "$0")/ddb-common.sh"	# boot_iso, end_boot, count, wait_for, ask (#428, #1120)
LOG=${1:-$HOME/uros-tests/ddb-watchpoint.log}
iso_for_entry "stay up, debugger armed" || exit 2
TARGET=$(nm "$BUILD/iso-x86_64/boot/mach_kernel" | awk '$3=="clock_tick_delivered"{print $1}')
[ -n "$TARGET" ] || { echo "FAILED: no clock_tick_delivered symbol"; exit 1; }
boot_iso
fail() { echo "FAILED: $1"; exit 1; }

wait_for 'staying up on request' || fail "the kernel did not stay up"
sleep 2
printf '\034' >&3
wait_for 'ddb> ' || fail "could not get in"

ask "w $TARGET" || true
grep -aq 'watchpoint 0 at' "$LOG" || fail "the watchpoint was refused"
ask "b" || true
printf 'c\n' >&3

wait_for 'ddb: watchpoint' || fail "the machine ran on and never stopped on the write"
echo "PASS: the watchpoint fired on a write"

ask "r" || true
ask "d 0" || true
printf 'c\n' >&3; sleep 2
n=$(count 'ddb: watchpoint' "$LOG"); sleep 3
m=$(count 'ddb: watchpoint' "$LOG")
end_boot
[ "$n" = "$m" ] || fail "it kept firing after being removed ($n -> $m)"
echo "PASS: removed, and it stopped firing"
