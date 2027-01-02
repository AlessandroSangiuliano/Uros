#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# sweep-verdict.sh -- what ci/job.sh's sweep says of one patch: ablate.sh's
# exit status read beside what it printed of each boot (#975).
#
# A status alone does not say it.  ablate.sh ends with 1 where an ablated boot
# was not caught, and also where one was and a boot of the fixed tree, which a
# Premise: asks for, failed: in the sweep of 27/12 four patches read "NOT
# CAUGHT, caught 1 of 1" for that.  It ends with 4 where a boot could not be
# asked, the ablated one beside it caught or not.  And with 3 where a tree did
# not build and where the harness could not run a boot, which its last line
# tells apart and the sweep did not.
#
# Usage:  sweep-verdict.sh STATUS OUT
#         STATUS is ablate.sh's exit status, OUT what it printed, errors too
# Prints: one line, the status that the job counts for the patch, 0 to 3, and
#         what is said of it: "1 NOT CAUGHT, caught 0 of 1"; of a catch, the
#         line that made it too, since a sweep boots the ablated tree alone and
#         an Expect that a good boot matches reads CAUGHT there (#1119)
# Exit:   0 the line is printed · 2 OUT cannot be read
set -u

if [ $# -ne 2 ]; then
	echo "usage: sweep-verdict.sh STATUS OUT" >&2
	exit 2
fi
if [ ! -r "$2" ]; then
	echo "sweep-verdict: cannot read $2" >&2
	exit 2
fi
status=$1
out=$2

# "caught N of M", as ablate.sh sums its ablated boots up at its end: empty in
# a run that did not get there.
got=$(sed -n 's/^ablate: ablated tree \(caught [0-9]* of [0-9]*\)$/\1/p' "$out" | tail -n 1)
missed=1
[[ $got =~ ^caught\ ([0-9]+)\ of\ ([0-9]+)$ && ${BASH_REMATCH[1]} = "${BASH_REMATCH[2]}" && ${BASH_REMATCH[1]} != 0 ]] && missed=0
failed=$(grep -c '^ablate: fixed, .*: FAILED (' "$out")
judged=$(grep -cE '^ablate: (fixed|ablated), [^:]*: [A-Z][A-Z ]+ \(' "$out")
last=$(sed -n 's/^ablate: //p' "$out" | tail -n 1)
by=$(sed -n 's/^ablate:   \(by[ :].*\)$/\1/p' "$out" | head -n 1 | cut -c1-200)

case $status in
0)	say="CAUGHT${got:+, $got}${by:+, $by}" ;;
1)	if [ "$failed" = 0 ]; then
		say="NOT CAUGHT${got:+, $got}"
	elif [ $missed = 0 ]; then
		say="FIXED TREE FAILED, in $failed boot(s), the ablated one $got"
	else
		say="NOT CAUGHT${got:+, $got}, and the FIXED TREE FAILED, in $failed boot(s)"
	fi ;;
# #1010: a fixed boot without the premise the catch stands on -- a verdict that
# is no pass, as 1 is, and not a missed defect.  #1018: or a boot not seen
# whole, the kernel's log having lost bytes on the way to the wire, or a check
# of its script's NOT ASKED (#1010), each of which ablate.sh says on a line.
4)	if grep -q 'not seen whole' "$out"; then
		why="a boot was not seen whole, the kernel's log having lost bytes on the way to the wire (#1018)"
	elif grep -q '^ablate: .* not askable, a check of the' "$out"; then
		why="a check of its script said NOT ASKED (#1010)"
	else
		why="the fixed tree did not show the premise its catch stands on"
	fi
	if [ $missed = 0 ]; then
		say="CAUGHT, $got, beside a boot that could not be asked: $why"
	else
		say="not askable: $why${got:+, $got}"
	fi
	status=1 ;;
2)	say="refused: ${last:-it does not apply, or ablate.sh will not run it}" ;;
*)	say="not run$([ "$judged" = 0 ] || echo " to its end, after $judged boot(s)"): ${last:-ablate.sh did not say why} (status $status)"
	status=3 ;;
esac
echo "$status $say"
