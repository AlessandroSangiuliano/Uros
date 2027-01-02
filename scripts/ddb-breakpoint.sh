#!/bin/sh
# Does a breakpoint stop the kernel and let it go again? (#428)
#
# Set on clock_event_tick, which on an idle machine (-S) is called a hundred
# times a second on every processor -- so a breakpoint that works fires within
# ten milliseconds, and one that does not is not slow, it is broken.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
. "$(dirname "$0")/ddb-common.sh"	# boot_iso, end_boot, count, wait_for, ask (#428, #1120)
LOG=${1:-$HOME/uros-tests/ddb-breakpoint.log}
iso_for_entry "stay up, debugger armed" || exit 2
TARGET=$(nm "$BUILD/iso-x86_64/boot/mach_kernel" | awk '$3=="clock_event_tick"{print $1}')
[ -n "$TARGET" ] || { echo "FAILED: no clock_event_tick symbol"; exit 1; }
boot_iso

wait_for 'staying up on request' || { echo "FAILED: the kernel did not stay up"; exit 1; }
sleep 2
printf '\034' >&3
wait_for 'ddb> ' || { echo "FAILED: could not get in"; exit 1; }

ask "b $TARGET" || true
ask "b" || true
printf 'c\n' >&3

# It must stop again, at the breakpoint, on its own.
if wait_for 'ddb: breakpoint'; then
	echo "PASS: the breakpoint fired"
else
	echo "FAILED: the machine continued and never stopped at the breakpoint"
	exit 1
fi
ask "r" || true
ask "d 0" || true
printf 'c\n' >&3; sleep 2

# And once removed it must NOT fire again.
n=$(count 'ddb: breakpoint' "$LOG")
sleep 2
m=$(count 'ddb: breakpoint' "$LOG")
end_boot
[ "$n" = "$m" ] || { echo "FAILED: it kept firing after being removed ($n -> $m)"; exit 1; }
echo "PASS: removed, and it stopped firing"
