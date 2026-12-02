#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# pci-listed.sh LOG -- did the HAL list every PCI function the board has, and
# none it has not? (#1040)
#
# The harness asks qemu's own monitor for the board's functions as the guest
# starts, `info pci', and writes them into the run's conditions block, bus,
# device and function in decimal with each one's vendor and device:
#
#   pci:          8 functions, from qemu's monitor (#1040): 00:00.0 8086:1237, 00:01.0 8086:7000, ...
#
# The HAL prints the devices its discovery modules found, after its first scan
# and after each rescan:
#
#   hal:   00:01.1  vendor=0x70108086  class=0x01018000  irq=0  regions=1
#
# and every function on the board must be among them, and nothing else.
#
# 🔑 THE REQUIREMENT COMES FROM THE BOARD, NOT FROM THE BOOT, as
# disks-attached.sh's does (#591).  pci_scan reads a slot's functions 1 to 7
# only when function 0 says the device has them (#1040, PCI Local Bus
# Specification Rev. 3.0, 3.2.2.3.4): a scan that misread that bit would lose
# every function past 0 -- on qemu's i440FX the IDE controller and the power
# management function at 00:01 -- and no line the boot prints could say so.
# The other way, a device that answers for all eight function numbers, which
# the specification allows a single-function device to do, would be listed
# eight times: qemu's devices decode the function number, so on qemu that
# side is asked only of a scan that invents a function.
#
# The HAL's lists are taken together: a line of one cut by another writer
# (#802) does not lose a function that another list has.
#
# Exit status, and what it prints -- in the verdicts' words, for them to show:
#   0  the HAL listed the board's functions, each once: one line saying so.
#      Or nothing to ask: the HAL listed nothing in this boot (nothing
#      printed), or the log records no board (said: before #1040).
#   1  it did not: a FAILED paragraph naming what it missed and what it
#      listed that the board has not.
#   2  the log could not be read, or the harness could not ask qemu.
set -u

LOG=${1:-}
if [ ! -r "$LOG" ] || [ -d "$LOG" ]; then
	echo "pci-listed.sh: cannot read the log '$LOG'" >&2
	exit 2
fi

log() { tr -d '\r' < "$LOG"; }

# The guest's output: everything before qemu's own messages and the conditions.
guest() { log | sed -e "/^=== qemu's own messages /,\$d" -e '/^=== run conditions (#516) ===$/,$d'; }

# "00:01.1 8086:7010", one a line, sorted: what the HAL listed, all its lists.
HAL=$(guest | sed -n 's/^hal:   \([0-9][0-9]*\):\([0-9][0-9]*\)\.\([0-7]\)  vendor=0x\([0-9a-f]\{4\}\)\([0-9a-f]\{4\}\)  .*/\1:\2.\3 \5:\4/p' \
	| awk -F'[:. ]' '{ printf "%02d:%02d.%d %s:%s\n", $1, $2, $3, $4, $5 }' | sort -u)
[ -n "$HAL" ] || exit 0

# Read inside the conditions block only: the guest's lines are not the board.
BOARD=$(log | sed -n '/^=== run conditions (#516) ===$/,/^=== end run conditions ===$/s/^  pci:          //p' | head -1)
if [ -z "$BOARD" ]; then
	echo "  PCI functions: not recorded -- this log predates #1040, so none was required"
	exit 0
fi
case $BOARD in
"not asked"*)
	echo "  qemu's PCI functions were $BOARD"
	exit 2 ;;
esac
WANTED=$(printf '%s\n' "${BOARD#*: }" | tr ',' '\n' | sed -n 's/^ *\([0-9]\{2,3\}:[0-9][0-9]\.[0-7] [0-9a-f]\{4\}:[0-9a-f]\{4\}\) *$/\1/p' | sort -u)
if [ -z "$WANTED" ]; then
	echo "  qemu's PCI functions could not be read off the conditions: '$BOARD'"
	exit 2
fi

MISSED=$(comm -23 <(printf '%s\n' "$WANTED") <(printf '%s\n' "$HAL"))
EXTRA=$(comm -13 <(printf '%s\n' "$WANTED") <(printf '%s\n' "$HAL"))
n=$(printf '%s\n' "$WANTED" | wc -l)
if [ -z "$MISSED" ] && [ -z "$EXTRA" ]; then
	echo "  PCI functions: the HAL listed the board's $n, each one qemu has (#1040)"
	exit 0
fi

echo "  FAILED: the HAL's PCI scan did not list what qemu put on the board (#1040)."
[ -z "$MISSED" ] || echo "          It did not list $(printf '%s\n' "$MISSED" | wc -l) function(s) qemu has: $(printf '%s\n' "$MISSED" | paste -sd, - | sed 's/,/, /g')."
[ -z "$EXTRA" ] || echo "          It listed $(printf '%s\n' "$EXTRA" | wc -l) function(s) qemu has not: $(printf '%s\n' "$EXTRA" | paste -sd, - | sed 's/,/, /g')."
echo "          The board, $n function(s), from qemu's monitor: $(printf '%s\n' "$WANTED" | paste -sd, - | sed 's/,/, /g')."
exit 1
