#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# cpus-online.sh LOG -- did every processor the board has come up? (#1122)
#
# The harness asks qemu's own monitor for the board's processors as the guest
# starts, `info cpus', and writes their number into the run's conditions block:
#
#   processors:   4, from qemu's monitor (#1122)
#
# The kernel says how many it woke, how many of those reported in, and how many
# it has with the one that booted; and of the rest, the ones that it did not
# wake because xAPIC mode cannot name them (#659) and the ones past its table
# (#663):
#
#   UrMach x86-64: woke 3 processors, 3 reported in — 4 online
#   ... — 2 online, 1 not woken, their ids above what xAPIC mode names (#659)
#   ... — 64 online, 6 more left out past the table of 64 (#663)
#
# and the three together must be the board's.
#
# 🔑 THE REQUIREMENT COMES FROM THE BOARD, NOT FROM THE BOOT, as
# pci-listed.sh's does (#1040).  Each count the kernel makes, and each test that
# needs a second processor, goes by the processors that came: one that was
# numbered wrong, or dropped from the firmware's list, leaves a smaller machine
# that passes, its tests saying that they have no second processor to ask with.
#
# Exit status, and what it prints -- in the verdicts' words, for them to show:
#   0  every processor is accounted for: one line saying so.  Or nothing to ask:
#      the kernel had not come to its processors (nothing printed), or the log
#      records no board (said: before #1122).
#   1  one is missing, or one is there that the board has not: a FAILED
#      paragraph with both counts.
#   2  the log could not be read, or the harness could not ask qemu.
set -u

LOG=${1:-}
if [ ! -r "$LOG" ] || [ -d "$LOG" ]; then
	echo "cpus-online.sh: cannot read the log '$LOG'" >&2
	exit 2
fi

log() { tr -d '\r' < "$LOG"; }

SAID=$(log | sed -n 's/^UrMach x86-64: \(woke [0-9]* processors, [0-9]* reported in — [0-9]* online.*\)/\1/p' | head -n 1)
[ -n "$SAID" ] || exit 0
count() { printf '%s\n' "$SAID" | sed -n "s/$1/\\1/p"; }	# a number in it, or nothing
ONLINE=$(count '.* — \([0-9]*\) online.*')
APART=$(count '.*, \([0-9]*\) not woken, .*')
LEFT=$(count '.*, \([0-9]*\) more left out past the table .*')
HAVE=$((ONLINE + ${APART:-0} + ${LEFT:-0}))

# Read inside the conditions block only: the guest's lines are not the board.
BOARD=$(log | sed -n '/^=== run conditions (#516) ===$/,/^=== end run conditions ===$/s/^  processors:   //p' | head -n 1)
case $BOARD in
"")
	echo "  processors: the board's not recorded -- this log predates #1122, so none was required"
	exit 0 ;;
[0-9]*", from qemu's monitor"*)
	WANT=${BOARD%%,*} ;;
*)
	echo "  qemu's processors were $BOARD"
	exit 2 ;;
esac

if [ "$HAVE" = "$WANT" ]; then
	echo "  processors: the board's $WANT are accounted for, $ONLINE of them online (#1122)"
	exit 0
fi
echo "  FAILED: the kernel has $HAVE of the $WANT processors qemu put on the board (#1122)."
echo "          It said: $SAID"
exit 1
