#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# census-release-check.sh -- a release kernel takes the quiet census only when
# census=1 asks for it, and has no census_test (#1067).
#
# The census runs in every idle loop of a development kernel, where it
# explains the boots that stop when nobody expected them to, and the harness
# reads its periodic lines.  A release kernel takes it only on census=1: it
# can take a boot still at work for a stopped one (#805), and its lines carry
# kernel pointers into a log any task can read (#863).  census_test is a
# development kernel's self-test, and a release kernel has none.  Three boots
# of the build's kernel, which must be a release one:
#   14  bootstrap as init, nothing asked: no line of the census
#   71  the same boot with census=1: the census's periodic lines
#   35  -c, which a development kernel answers with census_test: no line of it
# An absence is only an answer when the line could have come: each boot must
# reach the bundle's last line, taskpanic_load's, which comes after the
# census's first periodic line and after census_test in a development boot;
# a boot that does not is NOT ASKED.  A development build takes the census in
# every boot and runs census_test on -c: nothing is asked of it.
#
# Usage:  scripts/census-release-check.sh [--kvm|--tcg] [--out DIR]
# The build is UROS_BUILD_DIR's, or uros/build-x86_64, as run-x86_64.sh's.
# Each line ends PASS, WRONG or NOT ASKED.  Exit status: 0 every line PASS ·
# 1 a WRONG · 2 the command line is wrong · 4 no WRONG and one or more NOT
# ASKED, which is not a pass either (#1010).

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${UROS_BUILD_DIR:-$REPO/uros/build-x86_64}
KVM=()
OUT=$HOME/uros-tests/census-release/$(date +%Y%m%d-%H%M%S)
# #975: beside the arm's log when it is a Script: of ablate.sh's, as
# harness-lifecycle-check.sh's are.
[ -z "${UROS_X86_64_LOG:-}" ] || OUT=${UROS_X86_64_LOG%.log}-census-release
while [ $# -gt 0 ]; do
	case $1 in
	--kvm)	KVM=(--kvm); shift ;;
	--tcg)	KVM=(); shift ;;	# #1118: the default, said by ablate.sh of a TCG arm
	--out)	OUT=$2; shift 2 ;;
	*)	echo "usage: $0 [--kvm|--tcg] [--out DIR]" >&2; exit 2 ;;
	esac
done
mkdir -p "$OUT" || exit 2
pass=0 wrong=0 unasked=0
say() {		# CHECK, what was seen, verdict
	echo "census-release: $1: $2 -- $3"
	case $3 in
	PASS)	pass=$((pass + 1)) ;;
	WRONG)	wrong=$((wrong + 1)) ;;
	*)	unasked=$((unasked + 1)) ;;
	esac
}

flavor=$(sed -n 's/^UROS_KERNEL_FLAVOR:[A-Z]*=//p' "$BUILD/CMakeCache.txt" 2>/dev/null)
if [ "$flavor" != release ]; then
	say build "the build in $BUILD is ${flavor:-of no flavour}, not release: it takes the census in every boot and runs census_test on -c, and nothing is asked of it" "NOT ASKED"
	echo "census-release: $pass PASS, $wrong WRONG, $unasked NOT ASKED -- $OUT"
	exit 4
fi

END_RE='^taskpanic_load: .*no load'
for e in 14 71 35; do
	UROS_X86_64_LOG="$OUT/e$e.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
		--entry "$e" 600 -smp 4 > "$OUT/e$e.out" 2>&1
done

# A boot that did not reach the bundle's end can say nothing of a line that
# would have come before it.
reached() {	# ENTRY
	grep -aqE "$END_RE" "$OUT/e$1.log" 2>/dev/null
}

if ! reached 14; then
	say 14 "the boot did not reach the bundle's last line ($OUT/e14.out): an absent census says nothing" "NOT ASKED"
else
	n=$(grep -ac '^quiet_census' "$OUT/e14.log")
	if [ "$n" = 0 ]; then
		say 14 "bootstrap as init, nothing asked: no line of the census's, to the bundle's end" PASS
	else
		say 14 "bootstrap as init, nothing asked: $n line(s) of the census's, the first: $(grep -a -m1 '^quiet_census' "$OUT/e14.log" | cut -c1-100) ($OUT/e14.log)" WRONG
	fi
fi

if ! reached 71; then
	say 71 "the boot did not reach the bundle's last line ($OUT/e71.out)" "NOT ASKED"
else
	n=$(grep -ac '^quiet_census: passes=' "$OUT/e71.log")
	if [ "$n" -gt 0 ]; then
		say 71 "census=1: $n periodic report(s) of the census's, the first: $(grep -a -m1 '^quiet_census: passes=' "$OUT/e71.log" | cut -c1-80)" PASS
	else
		say 71 "census=1, and no periodic report of the census's to the bundle's end ($OUT/e71.log)" WRONG
	fi
fi

if ! reached 35; then
	say 35 "the boot did not reach the bundle's last line ($OUT/e35.out)" "NOT ASKED"
else
	n=$(grep -ac '^census_test:' "$OUT/e35.log")
	if [ "$n" = 0 ]; then
		say 35 "-c: no line of census_test's, to the bundle's end" PASS
	else
		say 35 "-c: $n line(s) of census_test's in a release kernel, the first: $(grep -a -m1 '^census_test:' "$OUT/e35.log" | cut -c1-100) ($OUT/e35.log)" WRONG
	fi
fi

echo "census-release: $pass PASS, $wrong WRONG, $unasked NOT ASKED -- $OUT"
[ "$wrong" = 0 ] || exit 1
[ "$unasked" = 0 ] || exit 4
exit 0
