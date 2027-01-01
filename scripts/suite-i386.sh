#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# suite-i386.sh -- the i386 boots a change to shared code must pass, and their
# verdicts.
#
# i386 is the mature target, so for the code both targets share it is the only
# net.  A regression round boots the full bundle eight times: six times under
# KVM at four processors, once under KVM at one, once under TCG at four.  The
# six repeat because the failures this net exists for are intermittent: #544's
# struck a quarter of the runs.  Until this script the set lived outside the
# repository, in a campaign script each round copied, which judged a boot only
# by whether pthread_test, cap_test and hal_bar_test ended and ipc_bench
# completed.  It is this script's default, and each boot is judged as
# run-x86_64.sh judges x86-64's:
#
#   bundle-kvm-4   six times
#   bundle-kvm-1
#   bundle-tcg-4
#
# Other runs are asked for by name with -r, in order, a name as many times as
# wanted: bundle-tcg-1; and smoke-kvm-1 and smoke-tcg-1, the ush smoke, which
# boots the minimal bundle, where no self-test runs, and asks only that the
# shell comes up, runs a program in the background and powers off.  Each -r
# adds its runs to those of the -r before it, so -r "smoke-kvm-1 smoke-tcg-1"
# and -r smoke-kvm-1 -r smoke-tcg-1 ask the same two, and the runs asked take
# the place of the eight.  A second -r used to replace the first in silence:
# the summary of a run of smoke-kvm-1 and smoke-tcg-1 said "1 of 1 runs passed"
# of smoke-tcg-1 alone (#1046).  --plan says the runs a command line asks for,
# in the order they would boot, and boots nothing.
#
# Usage: suite-i386.sh [--battery] [-o DIR] [-r "RUN..."]... [--plan]
#        suite-i386.sh --judge LOG     judge a bundle boot's log already written
#   -o DIR      where the logs go (default ~/uros-tests/suite-i386/<time>-<tree>)
#   -r RUNS     these runs instead of the eight; again for more
#   --plan      say the runs, and boot nothing
#   --battery   start on battery.  Without it a laptop off its charger refuses:
#               the supply moves the clock, and with it which races open, so
#               boots on battery are not comparable with boots on mains.  A
#               machine that lists no mains supply is a desktop, on mains.
#
# One CSV row per boot goes to ~/uros-tests/suite-i386.csv.  Besides the
# verdict it holds the host's clock during the boot (the lowest, median and
# highest of a sample every two seconds), the supply, how many times the host
# suspended, the kernel's md5, and ipc_bench's x4 RPC and x16 fault-stress
# times, so that boots of different days and machines can be put side by side.
# Its tree is the one that boot's image was made from, as its log names it:
# the commit, and after a + the sources mark of a tree that differed from it
# (#587).  It used to be this checkout's commit, taken once, whatever tree
# UROS_BUILD_DIR's build compiled and however the tree moved between boots.
#
# Exit status: 0 every run passed, or with --plan every run asked exists · 1 at
# least one did not pass · 2 refused to start (another qemu is running, on
# battery, or no such run) · 3 a run could not be started at all.
#
# ── How a bundle run is judged ─────────────────────────────────────────
#
# As run-x86_64.sh judges x86-64's (#425): the bundle starts its tasks in order
# and they run at the same time, so no single line can mark the end.  Every
# test that announced itself must also have concluded; pthread_test, cap_test,
# hello_server's exec tests and ipc_bench must have spoken, so that a boot
# that stopped before the tests is not passed for having started none; and no
# line may say WRONG, FAIL or panic -- any FAIL but a count of none, the rule
# run-x86_64.sh's verdict reads (#704).  A run that stops printing for QUIET
# seconds, or goes on past CAP, is stopped and said to be so.
#
# hello_server's exec tests are among them because for weeks every one of
# their spawns failed, printed as a plain line no judge looked for (#582).
#
# QUIET must outlast the longest stretch in which a healthy boot prints
# nothing, and that is ipc_bench's fault-stress x32, which reports only at its
# end: on a 1.4 GHz host, up to 75 s under KVM and 304 s under TCG at four
# processors.  So QUIET is 300 s under KVM and 900 s under TCG, and CAP, at
# 1200 s and 3600 s, is about twice the longest healthy boot seen: 250 s and
# 1850 s.  Under TCG the same kernel at the same clock has taken 1199 s and
# 1850 s, so a TCG boot's length says little on its own.
set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${UROS_BUILD_DIR:-$REPO/uros/build}
# #1037: the build's flavour (#485), read off its cache as run-x86_64.sh reads
# it.  A release build makes none of the self-tests bootstrap and the name
# server make inside themselves, and none of their lines is asked of it.
# #1117: each boot's log says it in run-qemu.sh's conditions, and a log is
# judged by its own; this is read only for a log whose conditions do not say
# it, and --judge says so.
FLAVOR=$(sed -n 's/^UROS_KERNEL_FLAVOR:[A-Z]*=//p' "$BUILD/CMakeCache.txt" 2>/dev/null)
# The tree the build compiles, not this checkout's (#587): with UROS_BUILD_DIR
# it can be a worktree's.  It names the logs' directory and the summary; each
# boot builds anew, so each CSV row takes its own from its log (boot_tree).
. "$REPO/scripts/run-conditions.sh"
TREE_DIR=$(uros_tree_of "$BUILD") || TREE_DIR=$REPO
TREE=$(git -C "$TREE_DIR" rev-parse --short=8 HEAD 2>/dev/null) || TREE=unknown
OUT=$HOME/uros-tests/suite-i386/$(date +%Y%m%d-%H%M%S)-$TREE
RUNS=(bundle-kvm-4 bundle-kvm-4 bundle-kvm-4 bundle-kvm-4 bundle-kvm-4 bundle-kvm-4
	bundle-kvm-1 bundle-tcg-4)
JUDGE="" BATTERY=0 PLAN=0 ASKED=()
usage() {
	echo "usage: $0 [--battery] [-o DIR] [-r \"RUN...\"]... [--plan]   or   $0 --judge LOG" >&2
	exit 2
}
while [ $# -gt 0 ]; do
	case $1 in
	--judge)	[ -r "${2:-}" ] || usage; JUDGE=$2; shift 2 ;;
	--battery)	BATTERY=1; shift ;;
	--plan)		PLAN=1; shift ;;
	-o)		[ -n "${2:-}" ] || usage; OUT=$2; shift 2 ;;
	-r)		[ -n "${2:-}" ] || usage; ASKED+=($2); shift 2 ;;
	*)		usage ;;
	esac
done
[ ${#ASKED[@]} = 0 ] || RUNS=("${ASKED[@]}")
for run in "${RUNS[@]}"; do
	if ! [[ $run =~ ^(smoke|bundle)-(kvm|tcg)-[0-9]+$ ]]; then
		echo "suite-i386: no run called $run" >&2
		exit 2
	fi
done
if [ $PLAN = 1 ]; then
	echo "suite-i386: plan: ${#RUNS[@]} run(s), in order: ${RUNS[*]}"
	exit 0
fi
CSV=$HOME/uros-tests/suite-i386.csv


# The started/finished pairs.  The first block is run-x86_64.sh's list for the
# tests the two targets share; a test that never starts on this target is
# never waited for.  The second is i386's own.
PAIRS=(
	'pthread_test: starting'	'pthread_test: \(ALL [0-9]* TESTS PASSED\|SOME TESTS FAILED\)'
	'msg_server_test: started'	'msg_server_test: [0-9]* of [0-9]* arms passed'
	'cap_test: starting'		'cap_test: \(ALL TESTS PASSED\|SOME TESTS FAILED\)'
	'dma_reclaim: started'		'dma_reclaim: [0-9]* of [0-9]* arms passed'
	'hal_bar: started'		'hal_bar: [0-9]* of [0-9]* arms passed'
	'blk: read-back self-test on'	'blk: read back [0-9]* partition(s), [0-9]* with an ext2'
	'io_claim_race: started'	'io_claim_race: [0-9]* of [0-9]* arms passed'
	'=== ext2 filesystem server'	"ext2: ready, entering message loop\\|ext_server' task terminated"
	'xfile_read: started'		'xfile_read: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)'
	'xfile_write: started'		'xfile_write: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)'
	# #995: the four notifications bootstrap does not ask for, made as it
	# starts on its servers' notification port and on its trusted one, each
	# said, as its self-test's, as it is taken.
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a send-once notification from its self-test, on its servers. notification port: said, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a port-deleted notification from its self-test for 0x[0-9a-f]*, on its servers. notification port: said, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a no-senders notification from its self-test, make-send count [0-9]*, on its servers. notification port: said, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a port-destroyed notification from its self-test, on its servers. notification port: the right 0x[0-9a-f]* it brings is no service port.s, so the notice is refused and its message destroyed with the right, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a send-once notification from its self-test, on its trusted notification port: said, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a port-deleted notification from its self-test for 0x[0-9a-f]*, on its trusted notification port: said, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a no-senders notification from its self-test, make-send count [0-9]*, on its trusted notification port: said, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a port-destroyed notification from its self-test, on its trusted notification port: the right 0x[0-9a-f]* it brings is no service port.s, so the notice is refused and its message destroyed with the right, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a dead-name notification from its self-test for 0x[0-9a-f]*, on its trusted notification port, which no service port has: its reference let go (0x0), the name gone, and bootstrap goes on'
	# #995: and what the third review round of 24/11 asked: each port-destroyed
	# refusal's right destroyed, the dead name no server's task has, and the
	# control announced, whose unmarked line judge_bundle asks for by its name.
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a dead-name notification from its self-test for 0x[0-9a-f]*, on its servers. notification port: the port its port-destroyed notice brought is destroyed; its references let go (0x0), the name gone, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a dead-name notification from its self-test for 0x[0-9a-f]*, on its trusted notification port: the port its port-destroyed notice brought is destroyed; its references let go (0x0), the name gone, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a dead-name notification from its self-test for 0x[0-9a-f]*, on its servers. notification port, which no server.s task has: its reference let go (0x0), the name gone, and bootstrap goes on'
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: the self-test.s control:'
	# #995: and bootstrap's question of its handlers, a request naming no task,
	# whatever they answered: an answer other than a refusal says WRONG.
	'bootstrap: making the four notifications it does not ask for'	'bootstrap: a request naming no task, before any server is made: its arguments 0x[0-9a-f]*, its completion 0x[0-9a-f]*, where 0x4 refuses'
	# #995: and the name server's, on its notification port, the four and a
	# dead-name notice for a port it does not watch.
	'name_server: making the four notifications it does not ask for'	'name_server: a send-once notification from its self-test, on its notification port: said, and the name server goes on'
	'name_server: making the four notifications it does not ask for'	'name_server: a port-deleted notification from its self-test for 0x[0-9a-f]*, on its notification port: said, and the name server goes on'
	'name_server: making the four notifications it does not ask for'	'name_server: a no-senders notification from its self-test, make-send count [0-9]*, on its notification port: said, and the name server goes on'
	'name_server: making the four notifications it does not ask for'	'name_server: a port-destroyed notification from its self-test: the right 0x[0-9a-f]* it brings, none it asked for, is refused and destroyed with its message; the name server goes on'
	'name_server: making the four notifications it does not ask for'	'name_server: a dead-name notification from its self-test for 0x[0-9a-f]*, which no port it watches has: its reference let go (0x0), the name gone, and the name server goes on'
	'name_server: making the four notifications it does not ask for'	'name_server: a dead-name notification from its self-test for 0x[0-9a-f]*: the port its port-destroyed notice brought is destroyed; its references let go (0x0), the name gone, and the name server goes on'
	'name_server: making the four notifications it does not ask for'	'name_server: the self-test.s control:'
	# #1157: and the four ways a watcher ends, made by the name server as it
	# starts: a name's and a mount's that stop waiting, one told after it had
	# stopped, and one told, each said as its self-test's.
	'name_server: watching its watchers'	'name_server: the watcher of the name "ns-selftest-1157" from its self-test stopped waiting before it was told: its record taken off, its references let go (0x0), the name gone'
	'name_server: watching its watchers'	'name_server: the watcher of the mount "/ns-selftest-1157" from its self-test stopped waiting before it was told: its record taken off, its references let go (0x0), the name gone'
	'name_server: watching its watchers'	'name_server: a watcher from its self-test told after it had stopped waiting: the notice.s reference let go (0x0), the name gone'
	'name_server: watching its watchers'	'name_server: a watcher from its self-test told: its dead-name request went with its right'
	'=== kernel242_test ('		'=== kernel242_test: [0-9]* PASS, [0-9]* FAIL ==='
	'=== sig_test ('			'=== sig_test: [0-9]* PASS, [0-9]* FAIL ==='
	'fperr_test: x87 arm starting'	'fperr_test: x87 arm \(PASS\|NOT ASKED\|FAIL\)'
	'fperr_test: SIMD arm starting'	'fperr_test: SIMD arm \(PASS\|NOT ASKED\|FAIL\)'
	'irq_claim_test: '		'irq_claim_test: [0-9]* of 6 line arms passed'
	'(hello_server): exec tests: started'	'(hello_server): exec tests: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)'
	# #704: what the two programs hello_server spawns among its exec tests
	# say once they run.  Its count asks only that the spawn and the wait
	# answered; hello_dyn says it reached main through ld-musl only when it
	# did, and dlopen_test says PASS or FAIL, and nothing asked for either
	# line: a run in which neither got that far passed.  A FAIL closes the
	# pair and is an unexplained line besides.
	'(hello_server): spawned /hello_dyn pid='	'hello_dyn: reached main via ld-musl'
	'(hello_server): spawned /dlopen_test pid='	'dlopen_test: \(PASS\|FAIL\)'
	# #763: 300 characters through mach_print, printed cut at 255 with a
	# mark -- i386's copyinstr used to cut them silently.
	'pthread_test: starting'	'\[mach_print: cut at 255 bytes\]'
	# #761: the words after a NUL in the middle of a line, which the
	# console used to drop with the rest of their piece.
	'(hello_server): console: started'	'(hello_server): console: a NUL in the middle of this line went out'
	# #764: 155 characters with a conversion on each side of musl's 80-byte
	# cut, which must come out whole: a line cut in two by another task's
	# line no longer matches, and a cut that holds gpu_server's echo is
	# left out with the echo.
	'(hello_server): console: started'	'(hello_server): console: a line of [0-9]* characters, more than the 80 bytes musl formats at a time unbuffered, with a conversion after them: this one (#764)'
)
# What every full boot must have said: the tests that are always in the bundle.
# #995: the self-test of the notifications bootstrap does not ask for, which
# opens the pairs on its notices, and the name server's, which opens the pairs
# on its: a development build's alone (#1037), asked of a log whose flavour is
# not release (#1117).
DEV_MUST=(
	'bootstrap: making the four notifications it does not ask for'
	'name_server: making the four notifications it does not ask for'
	'name_server: watching its watchers'	# #1157
)
MUST=(
	'pthread_test: \(ALL [0-9]* TESTS PASSED\|SOME TESTS FAILED\)'
	'cap_test: \(ALL TESTS PASSED\|SOME TESTS FAILED\)'
	'(hello_server): exec tests: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)'
	'(hello_server): console: a NUL in the middle of this line went out'
	'(hello_server): console: a line of [0-9]* characters, more than the 80 bytes musl formats at a time unbuffered, with a conversion after them: this one (#764)'
	'^=== Benchmark complete ==='
)
# A line that fails the run wherever it appears -- among them a task killed by
# an exception nobody catches, which a normal boot never prints (#617's i386
# face ends ipc_bench that way).  A panic is matched by its own form, panic(cpu
# N) or a <panic+0x...> frame for a first line that arrived in pieces (#578):
# the word alone is in a test's "freed 256 ports without panic".  So is the
# line i386's clock watch prints when processor 0's tick stops (#599), which
# no healthy boot prints, even if the tick runs again.  gpu_server echoes the
# console into its own lines, which would count each failure twice (as the
# #599 campaigns found), so its echo is left out of every search.  So is the
# run's conditions block, which is run-qemu.sh's record and not the guest's
# output, as run-x86_64.sh's verdict has left it out since #618: its tree
# fields name the files that differ from the commit (#587), and a file name is
# anyone's choice, WRONG and panic(cpu among what it may hold.
#
# #704: any FAIL, as run-x86_64.sh's verdict reads it, except a count of none
# -- "protected payload: 3 PASS, 0 FAIL" says nothing failed, and NONE_RE
# takes it out by its zero, so "3 PASS, 2 FAIL" still fails.  This pattern
# named a few forms of FAIL alone -- SOME TESTS FAILED, "N FAIL ===", " arm
# FAIL" -- and every other was a line like any other: ipc_bench's disk suites'
# "stress: 3 PASS, 2 FAIL", its smokes' "-- FAIL", dlopen_test's "FAIL
# dlopen(...) returned NULL" and hello_server's "POSIX fs smoke FAIL" all
# passed the i386 net.  Judged again on 11/12, omen's 124 logs of i386 boots
# passed since 01/10 hold 1766 lines with FAIL in them, every one a count of
# none.
FAIL_RE='WRONG|FAIL|panic\(cpu|<panic\+0x|Assertion failed|double fault|exception_no_server: terminating task|clock: processor 0.s tick has not run'
NONE_RE='[0-9]+ PASS, 0 FAIL'

clean() {
	sed '/^=== run conditions (#516) ===$/,/^=== end run conditions ===$/d' "$1" |
		grep -av 'gpu_server: text_puts'
}

# The tree a boot's image was made from, as the block of its log names it
# (#587): the commit, and after a + the sources mark of a tree that differed
# from it; nothing for a log that names none.  The commit is the FIRST " at "
# and eight hex digits: the paths that follow it are anyone's to name.
boot_tree() {
	local t c m
	t=$(tr -d '\r' < "$1" |
		sed -n '/^=== run conditions (#516) ===$/,/^=== end run conditions ===$/p' |
		grep -a '^  tree:  ' | head -1)
	c=$(printf '%s\n' "$t" | grep -o ' at [0-9a-f]\{8\}[ ,]' | head -1 | cut -c5-12)
	m=$(printf '%s\n' "$t" | sed -n 's/.*; sources \([0-9a-f]\{12\}\)$/\1/p')
	[ -n "$c" ] && echo "$c${m:++$m}"
}

mhz() {	# the host's clock now, the mean over its processors, in MHz
	awk -F: '/^cpu MHz/ {s += $2; n++} END {if (n) printf "%d\n", s / n}' /proc/cpuinfo
}

supply() {	# AC or battery; a machine that lists no mains supply is a desktop, on mains
	local s p=AC
	for s in /sys/class/power_supply/*; do
		[ "$(cat "$s/type" 2>/dev/null)" = Mains ] || continue
		p=battery
		if [ "$(cat "$s/online" 2>/dev/null)" = 1 ]; then p=AC; break; fi
	done
	echo $p
}

# Each started test with no closing line, one per line, and the line it waits
# for; nothing when all closed.  The closing line is named because two pairs can
# open on the same line -- #761's and #764's console arms both do -- and the
# start alone printed the same words twice, without saying which was open (#768).
open_reports() {
	local log=$1 i
	for ((i = 0; i < ${#PAIRS[@]}; i += 2)); do
		if clean "$log" | grep -aq "${PAIRS[i]}" && ! clean "$log" | grep -aq "${PAIRS[i+1]}"; then
			echo "${PAIRS[i]%% (}, awaiting ${PAIRS[i+1]}"
		fi
	done
}

# #1012: and of those, each whose closing line is in the log all the same, its
# letters in order among another writer's bytes.  On i386 the kernel's console
# and char_server's uart.so write COM1 with no lock in common (#287, #544), and
# ush's banner has come out between a report's letters: on 26/11 xfile_write's
# NOT ASKED, spread over 170 bytes, was read as a test that never reported, and
# a reader went after xfile_test.  scripts/mixed-report.py says where the
# letters are and what else is in the stretch; every start line and the other
# reports' closing lines are masked, which are no place for this one's letters
# (the bound and its measure are in its header).  Said beside "never reported",
# not in place of it: a verdict read through another writer's bytes is not a
# verdict read, and the run still fails.
mixed_reports() {
	local log=$1 i k out
	local -a masks
	for ((i = 0; i < ${#PAIRS[@]}; i += 2)); do
		clean "$log" | grep -aq "${PAIRS[i]}" || continue
		! clean "$log" | grep -aq "${PAIRS[i+1]}" || continue
		masks=()
		for ((k = 0; k < ${#PAIRS[@]}; k += 2)); do
			masks+=(--mask "${PAIRS[k]}")
			[ $k = $i ] || masks+=(--mask "${PAIRS[k+1]}")
		done
		out=$(python3 -I "$REPO/scripts/mixed-report.py" "$log" "${PAIRS[i+1]}" "${masks[@]}") &&
			echo "${PAIRS[i]%% (}, awaiting ${PAIRS[i+1]}: $out"
	done
	return 0
}

# Why a run that went quiet was cut, from what its log shows (#768).  The run
# waits for every line it must say, so a boot that ran to the bundle's end
# without one of them goes quiet and stays so: that is not a machine that
# stopped, and the lines it never said follow in the verdict.  This used to say
# "the machine stopped" of every quiet run, and in each of the nine runs it was
# said of up to #764 the boot had printed "=== Benchmark complete ===".
quiet_cut() {	# quiet_cut LOG SECONDS -> the reason, one line
	if clean "$1" | grep -aq '^=== Benchmark complete ==='; then
		echo "NOTHING ARRIVED for ${2}s after the bundle's end (=== Benchmark complete ===): what it never said follows"
	else
		echo "NOTHING ARRIVED for ${2}s, before the bundle's end: the machine stopped"
	fi
}

over() {
	local log=$1 m fl
	for m in "${MUST[@]}"; do
		clean "$log" | grep -aq "$m" || return 1
	done
	# #1117: and a development build's self-tests, by the log's flavour.
	fl=$(uros_log_flavour "$log") || fl=${FLAVOR:-development}
	if [ "$fl" != release ]; then
		for m in "${DEV_MUST[@]}"; do
			clean "$log" | grep -aq "$m" || return 1
		done
	fi
	[ -z "$(open_reports "$log")" ]
}

judge_bundle() {	# judge_bundle LOG CUT -> prints the reasons; status 0 = passed
	local log=$1 cut=$2 bad=0 m disks unmarked who ann ctl port said controls= fl
	local selftests="bootstrap name_server"
	# #1117: the flavour the log's conditions say, or the cache's.  A boot of
	# this run must say it: run-qemu.sh writes it, and a log of ours without
	# it would be judged by the cache, as every log was, with nobody the wiser.
	if ! fl=$(uros_log_flavour "$log"); then
		fl=${FLAVOR:-development}
		if [ -z "$JUDGE" ]; then
			echo "    the run's conditions do not say its build's flavour (#1117): run-qemu.sh wrote none"
			bad=1
		fi
	fi
	# #591: every disk controller on the board must have attached, as
	# run-x86_64.sh asks; run-qemu.sh records the board in the conditions.
	# First, so that a boot cut short for want of a disk names the disk.
	disks=$("$REPO/scripts/disks-attached.sh" "$log" 2>&1) || bad=1
	[ -z "$disks" ] || printf '%s\n' "$disks" | sed 's/^/  /'
	if [ -n "$cut" ]; then echo "    $cut"; bad=1; fi
	clean "$log" | grep -aE "$FAIL_RE" | grep -avE "$NONE_RE" | head -8 | sed 's/^/    unexplained: /' | grep . && bad=1
	# #995: a notification bootstrap or the name server did not make, said
	# unmarked, is unexplained, but each self-test's control, said unmarked
	# once under the name and on the port it announces, as run-x86_64.sh asks;
	# and the controls read are said, as there (#507, the sixth review round
	# of 24/11).
	unmarked=$(clean "$log" | grep -a '\(bootstrap\|name_server\): a \(send-once\|port-deleted\|no-senders\|port-destroyed\|dead-name\) notification\(,\| for\|:\)' || true)
	# #1037: a release build has no self-test, and so no control to ask for.
	[ "$fl" != release ] || selftests=
	for who in $selftests; do
		ann=$(clean "$log" | grep -a "$who: the self-test's control:" | head -n 1)
		[ -n "$ann" ] || continue
		ctl=$(printf '%s\n' "$ann" | sed -n 's/.*: the self-test.s control: a port-deleted notification for \(0x[0-9a-f]*\),.*/\1/p')
		port=$(printf '%s\n' "$ann" | sed -n 's/.*: the self-test.s control: a port-deleted notification for 0x[0-9a-f]*, on \(.*\), which it does not owe.*/\1/p')
		if [ -z "$ctl" ] || [ -z "$port" ]; then
			echo "    $who's control was announced, and its name or its port could not be read off its announcement (#995): $ann"
			bad=1
			continue
		fi
		said=$(printf '%s\n' "$unmarked" | grep -nF "$who: a port-deleted notification for $ctl, on $port:" | head -n 1 | cut -d: -f1)
		if [ -n "$said" ]; then
			unmarked=$(printf '%s\n' "$unmarked" | sed "${said}d" | sed '/^$/d')
			controls="$controls${controls:+; }$who's control $ctl said unmarked under its name, on $port"
		else
			echo "    $who's control, the port-deleted notification for $ctl it does not owe, was not said unmarked under its name, on $port (#995)"
			bad=1
		fi
	done
	[ -z "$controls" ] || echo "    read: $controls (#995)"
	if [ -n "$unmarked" ]; then
		printf '%s\n' "$unmarked" | head -8 | sed 's/^/    unexplained, a notification nobody made (#995): /'
		bad=1
	fi
	for m in "${MUST[@]}"; do
		clean "$log" | grep -aq "$m" || { echo "    never said: $m"; bad=1; }
	done
	if [ "$fl" != release ]; then
		for m in "${DEV_MUST[@]}"; do
			clean "$log" | grep -aq "$m" || { echo "    never said: $m"; bad=1; }
		done
	fi
	open_reports "$log" | sed 's/^/    started and never reported: /' | grep . && bad=1
	mixed_reports "$log" | sed 's/^/    a report mixed with another writer'\''s bytes: /' | grep . && bad=1
	return $bad
}

if [ "$JUDGE" ]; then
	# #1117: a log whose conditions do not say its flavour is judged by the
	# cache beside the judge, as all were, and that is said.
	if ! uros_log_flavour "$JUDGE" > /dev/null; then
		if [ -n "$FLAVOR" ]; then
			echo "suite-i386: $JUDGE: flavour $FLAVOR, read from $BUILD's cache: its conditions do not say it (#1117), and that build may not be the one its boot was made from"
		else
			echo "suite-i386: $JUDGE: flavour development, the default: its conditions do not say it (#1117), and no cache in $BUILD names one"
		fi
	fi
	judge_bundle "$JUDGE" ""
	if [ $? = 0 ]; then echo "suite-i386: $JUDGE: PASSED"; exit 0; fi
	echo "suite-i386: $JUDGE: FAILED"; exit 1
fi

if pidof qemu-system-i386 qemu-system-x86_64 > /dev/null || [ -d /tmp/uros-x86_64-run.lock ] ||
   compgen -G '/tmp/uros-x86_64-run.lock.slot-*' > /dev/null; then	# #1130: a run in a slot too
	echo "suite-i386: another qemu, or an x86-64 run, is in flight -- not starting" >&2
	exit 2
fi
if [ "$(supply)" = battery ] && [ $BATTERY = 0 ]; then
	echo "suite-i386: on battery -- not starting (--battery to start anyway)" >&2
	exit 2
fi
mkdir -p "$OUT"

# The build before any clock (#592): run-qemu.sh builds before each boot, and
# the first boot would otherwise spend its budget compiling.
echo "suite-i386: tree $TREE, build $BUILD, logs in $OUT"
if ! (cd "$REPO" && UROS_BUILD_DIR=$BUILD ./scripts/run-qemu.sh --build-only > "$OUT/build.log" 2>&1); then
	echo "suite-i386: the build failed, see $OUT/build.log" >&2
	exit 3
fi

cap=$(sort -n /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_max_freq 2>/dev/null | tail -1)
[ -s "$CSV" ] || echo "date,time,host,tree,run,verdict,seconds,cap_khz,mhz_min,mhz_med,mhz_max,power,suspends,kernel_md5,x4_ns,x16_ns,log" > "$CSV"

passed=0 n=0
for run in "${RUNS[@]}"; do
	n=$((n + 1))
	power=$(supply)
	if [ $power = battery ] && [ $BATTERY = 0 ]; then
		echo "suite-i386: the host went on battery -- stopping before run $n of ${#RUNS[@]}" >&2
		break
	fi
	IFS=- read -r kind accel smp <<< "$run"
	tcg=""
	[ "$accel" = tcg ] && tcg=--tcg
	log=$OUT/$n-$run.log
	m=()
	t0=$(date +%s)
	case $kind in
	smoke)
		(cd "$REPO" && UROS_BUILD_DIR=$BUILD exec ./scripts/smoke-ush.sh $tcg --smp "$smp" --log "$log") \
			> "$OUT/$n-$run.out" 2>&1 < /dev/null &
		pid=$!
		while kill -0 $pid 2>/dev/null; do
			sleep 2
			m+=($(mhz))
		done
		wait $pid
		if [ $? = 0 ]; then verdict=PASSED; else verdict=FAILED; fi
		why=$(grep -aE 'FAIL|timed out|TIMEOUT' "$OUT/$n-$run.out" | head -3 | sed 's/^/    /')
		;;
	bundle)
		quiet=300 capsec=1200
		[ "$accel" = tcg ] && { quiet=900; capsec=3600; }
		(cd "$REPO" && UROS_BUILD_DIR=$BUILD exec ./scripts/run-qemu.sh --fresh-disk $tcg \
			--smp "$smp" -display none -serial mon:stdio > "$log" 2>&1 < /dev/null) &
		pid=$!
		cut="" size=-1 still=0
		while kill -0 $pid 2>/dev/null; do
			sleep 2
			m+=($(mhz))
			if over "$log"; then
				break
			fi
			if clean "$log" | grep -aqE 'panic\(cpu|<panic\+0x'; then
				sleep 5		# the backtraces come after the first line
				break
			fi
			now=$(stat -c %s "$log" 2>/dev/null || echo 0)
			if [ "$now" = "$size" ]; then still=$((still + 2)); else still=0; size=$now; fi
			if [ $still -ge $quiet ]; then cut=$(quiet_cut "$log" $quiet); break; fi
			if [ $(( $(date +%s) - t0 )) -ge $capsec ]; then cut="still printing after ${capsec}s: cut"; break; fi
		done
		if ! kill -0 $pid 2>/dev/null && ! over "$log" && [ -z "$cut" ]; then
			cut="qemu ended before every test reported"
		fi
		kill $pid 2>/dev/null
		wait $pid 2>/dev/null
		if [ "$(wc -c < "$log")" -lt 1000 ]; then
			echo "suite-i386: $run produced almost nothing -- see $log" >&2
			exit 3
		fi
		why=$(judge_bundle "$log" "$cut")
		if [ $? = 0 ]; then verdict=PASSED; else verdict=FAILED; fi
		;;
	esac
	t1=$(date +%s)
	secs=$((t1 - t0))
	p1=$(supply)
	[ $p1 = $power ] || power=$power-then-$p1
	read -r mlo mmed mhi <<< "$(printf '%s\n' "${m[@]}" | sort -n |
		awk 'NF {a[++k] = $1} END {if (k) print a[1], a[int((k + 1) / 2)], a[k]}')"
	# A host that slept stopped the guest with it, and the boot looks wedged.
	if s=$(journalctl -k -q --since "@$t0" --until "@$t1" 2>/dev/null); then
		suspends=$(grep -c 'PM: suspend entry' <<< "$s")
	else
		suspends='?'
	fi
	if [ "$suspends" != 0 ] && [ "$suspends" != '?' ]; then
		why="${why:+$why
}    the host suspended $suspends time(s) during this boot: a stop may be the host's"
	fi
	md5=$(md5sum < "$BUILD/export/uros/boot/mach_kernel" 2>/dev/null | cut -c1-12)
	x4=$(clean "$log" 2>/dev/null | grep -ao 'concurrent same-space x4 *[0-9]* RPCs in [0-9]* ns' |
		head -1 | grep -o '[0-9]* ns$' | grep -o '[0-9]*')
	x16=$(clean "$log" 2>/dev/null | grep -ao 'fault-stress x16 .* in [0-9]* ns' |
		head -1 | grep -o '[0-9]* ns$' | grep -o '[0-9]*')
	row_tree=$(boot_tree "$log") || row_tree=$TREE
	echo "$(date +%F,%T),$(hostname),$row_tree,$run,$verdict,$secs,$cap,$mlo,$mmed,$mhi,$power,$suspends,$md5,$x4,$x16,$log" >> "$CSV"
	echo "suite-i386: $n of ${#RUNS[@]}, $run: $verdict in ${secs}s"
	[ -n "$why" ] && echo "$why"
	[ "$verdict" = PASSED ] && passed=$((passed + 1))
done

echo "suite-i386: $passed of ${#RUNS[@]} runs passed (tree $TREE, cap ${cap:-?} kHz)"
[ $passed = ${#RUNS[@]} ]
