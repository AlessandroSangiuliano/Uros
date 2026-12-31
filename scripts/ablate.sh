#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# ablate.sh -- take a fix out, boot the tree, and say whether its test caught it.
#
# The ablations live in ablations/ as patches, not in the kernel; the format is
# in ablations/README.md.  This applies them to a worktree of the tree asked
# about, builds it with the main build's configuration, boots it with
# run-x86_64.sh, and reads each boot's log, and what run-x86_64.sh printed, for
# what the ablation says must be there (#1102).
# A patch with Screen: lines is booted by fbcons-readback.py instead, and what
# that script read off the screen is read the same way (#670).  One with
# Script: lines is run by the script they name, from the arm's tree and with
# its build, and what that script printed is read the same way, with the log of
# a boot it made through run-x86_64.sh (#618).  One with Option: lines has
# every arm built with those CMake options as well (#970).
#
# A patch that must go over another says so with `Over: NAME.patch' in its
# header, and is applied over it whether or not it was given: the bases come
# first, each once.  A base is a widen the patch needs to mean anything -- an
# ablation whose Expect matched the fixed tree too without its widen reported
# CAUGHT on every boot when given alone (#659) -- a probe it extends, or a patch
# its diff is written over.  Only the patches given are read for Expect: lines:
# a base that is itself an ablation would otherwise catch the run on its own.
# And such a base is in the fixed arm, as the widens are, so that the patch
# asked about is the one difference between the two (#1119): the fixed boot
# shows the base's defect, and passes if what failed it is what the base's own
# Expect: names.  Without it 558-pvlock read CAUGHT in each sweep from 22/11
# on by the panic that its base stops every boot with, and nothing had asked
# what it takes out.  So it brings the fixed arm in without --ab.  A patch
# whose base ends the boot before anything else can be asked says so, `Fixed
# without: BASE.patch -- WHY', and the fixed arm is without it.
#
# A patch may say with `Premise: ERE' what each fixed boot must show for the
# ablated arm to be asked at all: what a widen holds open, or what the catch
# stands on, such as a window of time the test must still have.  It is read
# from every patch of the run, the bases too, and it brings the fixed arm in
# without --ab.  A fixed boot no line of whose log or output matches every
# premise is said to be without its premise and not passed, and an ablated boot
# beside it that is not caught is said not askable, not uncaught (#1010:
# 922-wait-whole-arm read NOT CAUGHT for 700 commits after a sleep of 10 ms
# came to last 20, its window with it, #1009).  One that its harness failed is
# FAILED, and the premise that it lacks is said beside that (#1119): a tree
# that fell inside the window a widen holds, before the widen's line, read as
# one that could not be asked.
# A patch that needs none says why, `Premise: none -- WHY', and nothing is
# read off a boot for it.
#
# A Script: that asks several things says with its 4, in a line that ends in
# "-- NOT ASKED", that none was WRONG and one was not asked, as
# harness-lifecycle-check.sh does.  That is no pass and no miss (#1010): a
# fixed boot is said NOT ASKED, and the ablated one beside it not askable; and
# so is an ablated boot that says it itself.  A patch with a premise names what
# its catch stands on, and a fixed boot that shows it passes, whatever else was
# not asked.  With 0 for that, the fixed tree passed 4 of 4 beside 986's four,
# caught 0 of 4, on a check that had asked nothing in either arm.
#
# A patch whose catch is a race one boot does not always reach says how many
# boots the catch may take, with `Tries: N': each ask boots the ablated arm
# until a boot is caught, N at most, and is caught if one was (#986).  A boot
# that missed with tries still to come is a MISSED TRY, not a miss; an ask
# none of whose tries was caught is NOT CAUGHT, or not askable when a try
# could not be asked.  With the fixed arm every try is a pair, its fixed boot
# judged as any.  The run takes the largest Tries: of its ablations, and
# --boots counts asks.
#
# An ablated boot is stopped at the first line an Expect: matches, and CAUGHT
# there (#980): that line is the whole of its verdict, and a boot its defect
# leaves waiting ran on to the limit of silence of its Run: line, ten minutes
# and more after it.  In the sweep of 20/12 the 36 caught boots that ran over
# five minutes past the median of their entry took 7.7 of its 37.3 hours so.
# Its row has "stopped at its line" where the harness's status goes, and no
# clock and no power source, which the harness writes as a run ends.  A fixed
# boot's pass and an ablated one's miss are of whole boots, and run to their
# end.  So does a caught boot of a Screen: or a Script:, another tool's, one of
# a Measure: patch, which is timed, and one of a run with a patch that changes
# scripts/, since the stop goes through the arm's own run-x86_64.sh; and with
# --whole every boot does, to read what else an ablation breaks.
#
# With --before REV, an ablated arm read NOT CAUGHT raises the question a
# union's giro asks first: did the tree under test lose the catch, or was it
# so before?  The run boots the ablated arm again over REV, the tree the one
# under test was made from -- the epic, in a giro -- with REV's own patches of
# the same names, the same boots, under the accelerators that missed, and says
# which of the two it is (#1010: on 25/11 that took a boot of the epic by
# hand, for 922-wait-whole-arm).
#
# Usage:
#   ablate.sh [--base REV] [--before REV] [--boots N] [--accel tcg,kvm] [--ab] [--whole] [--keep] PATCH... [-- RUN-ARGS...]
#   ablate.sh --check [--base REV] PATCH...
#   ablate.sh --check-all [--base REV]
#   ablate.sh --plan [--base REV] [--boots N] [--accel L] [--ab] [--whole] PATCH... [-- RUN-ARGS...]
#   ablate.sh --make COMMIT PATH...
#
#   --base REV   the tree to take the fix out of (default HEAD)
#   --before REV boot an ablated arm read NOT CAUGHT again over REV, and say
#                whether the tree under test lost the catch or REV did not
#                have it either
#   --boots N    asks per accelerator and arm (default 1): a boot each, or up
#                to a patch's Tries: (#986)
#   --accel L    accelerators, comma-separated, of tcg and kvm (default tcg)
#   --ab         alternate every ablated boot with a boot of the fixed tree:
#                the widen patches, and an ablation that the patches given go
#                over (#1119), without the patches given
#   --whole      let an ablated boot run to its end past the line that caught
#                it (#980)
#   --keep       keep the worktrees and their builds afterwards
#   --check      only say whether each patch still applies to REV, over its
#                bases, each on its own
#   --check-all  --check of every patch of this tree's ablations/, a part of
#                them on each processor (#1191), and a last line saying
#                whether all of them still apply, or naming the ones that do
#                not: the one answer ci/job.sh and merge-test-x86_64.sh both
#                ask for (#769)
#   --plan       say what the same command without --plan would build and
#                boot, and refuse what it would refuse, building nothing
#   --make       print the reverse of COMMIT's changes to the PATHs, under a
#                header to fill in
#   RUN-ARGS     what run-x86_64.sh is given after the accelerator; the
#                default is the patches' Run: line
#
# Exit status: 0 every ablated ask was caught -- its boot, or one of its
# tries -- and every fixed boot passed · 1 at least one was not · 2 a patch
# does not apply, or the command line is wrong · 3 a tree did not build, the
# reference build's cache disagrees with the preset (#1116), or the harness
# could not run a boot -- which says
# nothing about the test · 4 no boot was uncaught or failed, and a fixed
# boot was without its premise, or a boot was not seen whole, the kernel's log
# having lost bytes on the way to the wire (#1018), or a Script: said a check
# NOT ASKED (#1010): the ablation could not be asked there.  What
# --before finds over the other tree is said and leaves the status as it is.
# Sent SIGTERM, it stops what it is doing, the boot it is running or the
# build, says so -- a stopped boot has a row whose verdict is "stopped" --
# prints what the boots it made said, removes its worktrees and ends by the
# signal (#951).
set -eu

REPO=$(cd "$(dirname "$0")/.." && pwd)
DIR=${UROS_ABLATE_DIR:-$HOME/uros-tests/ablations}
# The main build, whose configuration each arm takes: the one the harness would
# boot for this tree, so UROS_BUILD_DIR when the caller has set it (#656).
REF=${UROS_ABLATE_REF_BUILD:-${UROS_BUILD_DIR:-$REPO/uros/build-x86_64}}

die() {
	echo "ablate: $2" >&2
	exit "$1"
}

# The values of one header field, one per line.  The header is everything
# before the first `diff --git', which git apply skips.
header() {
	sed -n -e '/^diff --git /q' -e "s/^$2:[[:space:]]*//p" "$1"
}

if [ "${1:-}" = --make ]; then
	shift
	[ $# -ge 2 ] || die 2 "usage: $0 --make COMMIT PATH..."
	commit=$1
	shift
	git -C "$REPO" rev-parse -q --verify "$commit^{commit}" >/dev/null ||
		die 2 "no commit $commit"
	cat <<EOF
Kind: ablation
Issue: #
Takes out: what $(git -C "$REPO" rev-parse --short "$commit") did, in one line
Run: --entry N SECONDS -smp 4
Expect: an extended regular expression a line of the log, or of what the run printed, must match

EOF
	git -C "$REPO" diff "$commit" "$commit^" -- "$@"
	exit 0
fi

BASE=HEAD
BEFORE=""
BOOTS=1
ACCEL=tcg
AB=0
AB_GIVEN=0
KEEP=0
WHOLE=0
CHECK=0
ALL=0
PLAN=0
PATCHES=()
RUN=()
RUN_GIVEN=0
SELF=$(realpath "$0")
while [ $# -gt 0 ]; do
	case "$1" in
	--base|--before|--boots|--accel)
		[ $# -ge 2 ] || die 2 "$1 needs a value"
		case "$1" in
		--base)		BASE=$2 ;;
		--before)	BEFORE=$2 ;;
		--boots)	BOOTS=$2 ;;
		--accel)	ACCEL=$2 ;;
		esac
		shift 2 ;;
	--ab)		AB=1; AB_GIVEN=1; shift ;;
	--whole)	WHOLE=1; shift ;;
	--keep)		KEEP=1; shift ;;
	--check)	CHECK=1; shift ;;
	--check-all)	CHECK=1; ALL=1; shift ;;
	--plan)		PLAN=1; shift ;;
	--)		shift; RUN=("$@"); RUN_GIVEN=1; break ;;
	-*)		die 2 "unknown option $1" ;;
	*)		[ -e "$1" ] || die 2 "no patch $1"
			PATCHES+=("$(realpath "$1")"); shift ;;
	esac
done
# #769: every patch of the tree's own ablations/, which is what a merge rots.
if [ $ALL = 1 ]; then
	[ ${#PATCHES[@]} -eq 0 ] || die 2 "--check-all takes no patch: it asks every one of ablations/"
	for p in "$REPO"/ablations/*.patch; do
		[ -e "$p" ] && PATCHES+=("$(realpath "$p")")
	done
	[ ${#PATCHES[@]} -gt 0 ] || die 2 "no patch in $REPO/ablations"
fi
[ ${#PATCHES[@]} -gt 0 ] || die 2 "no patch given"
case "$BOOTS" in
''|*[!0-9]*|0)	die 2 "--boots takes a number of boots, not '$BOOTS'" ;;
esac
IFS=, read -r -a ACCELS <<< "$ACCEL"
# #1119: none at all made no boot, and ended with 0.
[ ${#ACCELS[@]} -gt 0 ] || die 2 "--accel takes tcg and kvm, not '$ACCEL'"
for acc in "${ACCELS[@]}"; do
	case "$acc" in
	tcg|kvm) ;;
	*) die 2 "--accel takes tcg and kvm, not '$acc'" ;;
	esac
done

REV=$(git -C "$REPO" rev-parse -q --verify "$BASE^{commit}") || die 2 "no revision $BASE"
SHORT=$(git -C "$REPO" rev-parse --short "$REV")
if [ -n "$BEFORE" ]; then
	BREV=$(git -C "$REPO" rev-parse -q --verify "$BEFORE^{commit}") || die 2 "no revision $BEFORE (--before)"
	BSHORT=$(git -C "$REPO" rev-parse --short "$BREV")
	[ "$BREV" != "$REV" ] || die 2 "--before $BEFORE is the tree under test itself: nothing to tell apart"
fi

# #1191: every patch is asked on every processor at once.  Each is asked on
# its own, over its bases, so nothing is said by the order they are asked in:
# a --check of this script for each processor, of every Nth patch, and one
# answer from theirs, the lines sorted, so that they are the same on any number
# of processors.  One after another, the 1356 of 24/12 took a minute of a
# GitHub runner each time, three times a job.  A part's standard error has a
# line of this script's for each patch that no longer applies, and one more only
# when it refused a patch and stopped there: that is no answer on the ones after
# it.
if [ $ALL = 1 ]; then
	mkdir -p "$DIR"
	parts=$(mktemp -d "$DIR/.check-all.XXXXXX") || die 3 "no scratch directory in $DIR"
	trap 'kill $(jobs -p) 2>/dev/null || true; wait || true; rm -rf "$parts"' EXIT
	trap 'exit 130' INT
	trap 'exit 143' TERM
	trap 'exit 129' HUP
	n=$(nproc)
	pids=()
	for ((i = 0; i < n && i < ${#PATCHES[@]}; i++)); do
		mine=()
		for ((j = i; j < ${#PATCHES[@]}; j += n)); do
			mine+=("${PATCHES[j]}")
		done
		"$SELF" --check --base "$REV" "${mine[@]}" > "$parts/$i.out" 2> "$parts/$i.err" &
		pids+=($!)
	done
	bad=0
	for pid in "${pids[@]}"; do
		wait "$pid" || bad=1
	done
	LC_ALL=C sort "$parts"/*.out
	cat "$parts"/*.err >&2
	if [ $bad = 0 ]; then
		echo "ablate: all ${#PATCHES[@]} patches of ablations/ still apply to $SHORT"
		exit 0
	fi
	! cat "$parts"/*.err | grep '^ablate: ' | grep -qv ' NO LONGER APPLIES to ' || exit 2
	# #769: the answer, one line, each name once.  A widen is asked on its own
	# and again under every patch over it, and an ablation whose hunks need its
	# widen's lines fails with it and is named beside it, as ci/job.sh named
	# them.
	rotted=$(sed -n 's/^ablate: \(.*\) NO LONGER APPLIES to .*/\1/p' "$parts"/*.err | sort -u)
	[ -n "$rotted" ] || die 3 "a part of --check-all ended without an answer"
	echo "ablate: $(wc -l <<< "$rotted") of the ${#PATCHES[@]} patches of ablations/ no longer apply to $SHORT -- regenerate them: $(paste -sd' ' <<< "$rotted")"
	exit 2
fi

# A patch, after the bases its Over: lines name (theirs first), each once.  A
# base the command line did not name is said: the run is not then the patches
# given alone.
with_bases() {
	local p=$1 b stray

	case " ${EXPANDED[*]} " in
	*" $p "*) return ;;
	esac
	case " ${VISITING[*]} " in
	*" $p "*) die 2 "$(basename "$p") goes over itself, through the Over: lines of its bases" ;;
	esac
	VISITING+=("$p")
	[ -r "$p" ] || die 2 "cannot read $p"
	grep -q '^diff --git ' "$p" || die 2 "$p is not a patch: it has no diff"
	# #935: a header line is a key and its value, or blank.  header() reads
	# keyed lines only, so a second Expect written as a bare line under the
	# first was no expectation at all: 935-start-after-return said NOT CAUGHT
	# of four boots, each stopped by a signature on such a line.  What nothing
	# would read is refused, not dropped.
	stray=$(sed -n -E -e '/^diff --git /q' -e '/^$/d' \
		-e '/^(Kind|Issue|Takes out|Holds open|Over|Fixed without|Run|Expect|Premise|Measure|Accel|Script|Screen|Option|Note|Machine|Host|Tries):/d' \
		-e p "$p" | head -n 1)
	[ -z "$stray" ] ||
		die 2 "$(basename "$p") has a header line with no key, which nothing reads: '$stray' -- one Expect: per line"
	# #1010: `Premise: none -- WHY' says why a patch needs no premise -- a
	# window its hold opens on every boot that drives the path, a condition
	# it puts in place.  It is no ERE, and stands alone, with its reason.
	if header "$p" Premise | grep -q '^none'; then
		[ "$(header "$p" Premise | wc -l)" = 1 ] && header "$p" Premise | grep -q '^none -- [^ ]' ||
			die 2 "$(basename "$p")'s Premise: none stands alone and gives its reason: Premise: none -- WHY"
	fi
	for b in $(header "$p" Over); do
		[ -r "$(dirname "$p")/$b" ] ||
			die 2 "$(basename "$p") goes over $b, which is not next to it"
		b=$(realpath "$(dirname "$p")/$b")
		case " ${PATCHES[*]} ${EXPANDED[*]} " in
		*" $b "*) ;;
		*) echo "ablate: $(basename "$p") goes over $(basename "$b"), which comes in first (Over:)" ;;
		esac
		with_bases "$b"
	done
	EXPANDED+=("$p")
}
# #1165: a run's Script: lines are one command, the script and then one
# argument a line, and its Screen: lines are fbcons-readback.py's arguments:
# one patch of the run has them.  They are taken from every patch, a base's
# first, and 1165-widen-shell-gives-terminal-late and each ablation over it
# had `Script: scripts/ush-x86_64.py': the script was handed its own path as
# an argument and refused it, and on OMEGA at 769a6ef1
# 1165-terminal-action-skipped and 1165-ush-spawns-without-the-terminal ended
# with status 2 at their first boot.  590-halves-not-waited,
# 765-char-test-not-waited and 775-handover-announcement-unlocked each had
# merge-test-x86_64.sh's line twice, their widen's first, and nothing said so:
# getopts stops at the second copy, and the merge test ran as asked.  A widen
# leaves the lines to the ablations over it, as 958-widen-ready-first does, or
# has them for ablations that have none, as 1009-widen-uart-writer-held does.
# Asked of the patches of a run together, and under --check of each patch's
# own chain, a patch being checked alone.
one_command() {
	local key q first

	for key in Script Screen; do
		first=""
		for q in "${EXPANDED[@]}"; do
			header "$q" "$key" | grep -q . || continue
			[ -z "$first" ] ||
				die 2 "$(basename "$first") and $(basename "$q") both have $key: lines, and a run's are one command, which one patch of the run has: a widen leaves them to the ablations over it, or has them for ablations that have none"
			first=$q
		done
	done
}
# #1119: a Fixed without: line names an ablation that its patch goes over, and
# says why the fixed arm is not to have it.
without_said() {
	local q p v b

	for q in "${EXPANDED[@]}"; do
		while IFS= read -r v; do
			b=${v%% *}
			[[ $v == "$b -- "[^\ ]* ]] ||
				die 2 "$(basename "$q")'s Fixed without: names a base and gives its reason: Fixed without: BASE.patch -- WHY"
			for p in "${EXPANDED[@]}"; do
				[ "$p" != "$q" ] && [ "$(basename "$p")" = "$b" ] || continue
				[ "$(header "$p" Kind | head -n 1)" != ablation ] || continue 2
			done
			die 2 "$(basename "$q")'s Fixed without: names $b, which is no ablation that it goes over"
		done < <(header "$q" 'Fixed without')
	done
}
# #1119: what fbcons-readback.py prints quotes each text that it was asked for,
# there or not, so a premise that is one of them would hold whatever the boot
# did.  With a ^ before it, it is read on the boot's wire, where the text came
# from; or it has the report's own words for what was found.
premise_quoted() {
	local p s pr

	while IFS= read -r s; do
		[[ $s == --@(expect|absent|wait-for)=* ]] || continue
		while IFS= read -r pr; do
			[[ $pr != 'none -- '* ]] &&
				LC_ALL=C.UTF-8 grep -qE -e "$pr" <<< "fbcons-readback: | ${s#*=}" || continue
			die 2 "a Screen: boot's report quotes what it is asked for, there or not, and the premise is no more than that: $pr -- begin it with ^, for the boot's wire (#1119)"
		done < <(for p in "${EXPANDED[@]}"; do header "$p" Premise; done)
	done < <(for p in "${EXPANDED[@]}"; do header "$p" Screen; done)
}
# #1119: a patch over one that shows something only under some accelerators has
# an Accel: line too, with none that the base's has not.  Who picks a patch's
# accelerators reads them in the patch (sweep_accel() in scripts/ci/job.sh), so
# one that left them to its base was refused by the run, and asked by nobody.
accel_said() {
	local p=${EXPANDED[-1]} q own allow a

	own=$(header "$p" Accel | tr ',\n' '  ')
	for q in "${EXPANDED[@]}"; do
		allow=$(header "$q" Accel | tr ',\n' '  ')
		[ -n "${allow// /}" ] || continue
		for a in ${own:-tcg kvm}; do
			[[ " $allow " == *" $a "* ]] ||
				die 2 "$(basename "$p") goes over $(basename "$q"), which shows something only under ${allow% } (its Accel:), and does not say so itself"
		done
	done
}
# #1119: whether the fixed arm has a patch: a widen, and an ablation that is
# only a base of those asked about, ASKED, unless one of them says without it.
in_fixed() {	# PATCH
	local q

	[ "$(header "$1" Kind | head -n 1)" != widen ] || return 0
	for q in "${ASKED[@]}"; do
		[ "$q" != "$1" ] || return 1
	done
	for q in "${EXPANDED[@]}"; do
		! header "$q" 'Fixed without' | grep -qF -e "$(basename "$1") -- " || return 1
	done
}
EXPANDED=()
VISITING=()
ASKED=("${PATCHES[@]}")
for p in "${PATCHES[@]}"; do
	with_bases "$p"
done
[ $CHECK = 1 ] || { one_command; without_said; premise_quoted; }

# A patch's Accel: line names the accelerators it can show anything under,
# and the run takes only those (#659): under KVM's full irqchip QEMU's plain
# intel-iommu remaps nothing, so 659-kept-mode-eight-bit's ablated tree has
# nothing to print there and was NOT CAUGHT on every KVM boot; and
# fbcons-readback.py's pauses restart KVM's in-kernel 8254 (#661).  A command
# line that leaves a patch none of its accelerators is refused -- but not a
# --check, which boots nothing: with 477-sysret-base's Accel: kvm, a check of
# every patch under the default tcg was refused whole (#643).
if [ $CHECK = 0 ]; then
	for p in "${EXPANDED[@]}"; do
		allow=$(header "$p" Accel | tr ',' ' ')
		[ -n "$allow" ] || continue
		kept=()
		for acc in "${ACCELS[@]}"; do
			case " $allow " in
			*" $acc "*)	kept+=("$acc") ;;
			esac
		done
		[ ${#kept[@]} -gt 0 ] ||
			die 2 "$(basename "$p") shows something only under $allow (its Accel:), and --accel asked for ${ACCELS[*]}"
		[ ${#kept[@]} = ${#ACCELS[@]} ] ||
			echo "ablate: $(basename "$p") is booted under ${kept[*]} only (Accel:)"
		ACCELS=("${kept[@]}")
	done
fi

# Every patch says what it is.  FIXED is the fixed arm's, and BASES those of
# it that are ablations themselves (#1119).
FIXED=()
BASES=()
ABLATIONS=0
for p in "${EXPANDED[@]}"; do
	kind=$(header "$p" Kind | head -n 1)
	case "$kind" in
	ablation)	ABLATIONS=$((ABLATIONS + 1)) ;;
	widen)		;;
	*)		die 2 "$p: its header has no 'Kind: ablation' or 'Kind: widen' line" ;;
	esac
	# Under --check each patch is asked on its own, below.
	[ $CHECK = 0 ] && in_fixed "$p" || continue
	FIXED+=("$p")
	[ "$kind" = widen ] || BASES+=("$p")
done

mkdir -p "$DIR"

# Whether the patches apply to REV, in order, each on top of the ones before:
# checked on a scratch index, so nothing is checked out.  A patch that no
# longer applies has rotted, and is the moment to look at the test again.
check_applies() {
	local idx="$DIR/.index.$$" err="$DIR/.apply.$$" p bad=0

	GIT_INDEX_FILE=$idx git -C "$REPO" read-tree "$REV"
	for p in "$@"; do
		if GIT_INDEX_FILE=$idx git -C "$REPO" apply --cached --check "$p" 2>"$err"; then
			GIT_INDEX_FILE=$idx git -C "$REPO" apply --cached "$p"
			echo "ablate: $(basename "$p") applies to $SHORT"
		else
			echo "ablate: $(basename "$p") NO LONGER APPLIES to $SHORT -- regenerate it, and check that the test still catches the defect" >&2
			sed 's/^/    /' "$err" >&2
			bad=1
		fi
	done
	rm -f "$idx" "$err"
	return $bad
}

# 🔴 #1118: A SCRIPT: IS TOLD ITS ARM'S ACCELERATOR, AND MUST TAKE BOTH.  Only
# --kvm was said, under KVM, and the merge test, which reads a letter a flag,
# refused it: each of the 19 ablations that ran it said "Accel: tcg", to be run
# in the one arm told nothing, and 13 booted under KVM by an -a of their own,
# the header saying an accelerator the boots did not have.  Every arm now
# tells its script --kvm or --tcg (script_args()), and a script that names
# neither -- a check that boots nothing says in a line that it ignores them --
# would take the one it was not written for as an argument of its own: it is
# refused here, under --check too, so that ci/job.sh and the merge test say it
# before anything is built.  The script is read as each arm has it, on a
# scratch index: REV with the fixed arm's patches for that one, with every patch
# for the ablated one -- a widen may add the script, an ablation change it.  A run
# asks it of the arms it runs, ARMS, each of which must have it: without --ab
# the ablated arm alone runs, and harness-lifecycle-check.sh's tries makes a
# probe whose script its ablation adds, which the fixed arm has not.  --check,
# which knows no arms, asks it of each arm that has it, and refuses a script
# neither has.  The run --before makes over another tree is ablate.sh over
# that tree, which asks it there.  Called once the patches are known to apply.
# 🔴 #988: and a script that drives a bundle only another build has says that
# build's options in a Needs: line, and the run's Option: lines must have them.
# ush-x86_64.py's and ps2-input-x86_64.py's patches left the build to whoever
# ran them, UROS_ABLATE_REF_BUILD in a Note, and every sweep and giro gave them
# the preset's: no char_server, the default bundle, and "the boot never reached
# ush\$" 300 s later, in both arms, read as a boot that could not be made.
script_flags_named() {	# [ARM...] -- the arms that run; none: --check's
	local idx="$DIR/.index-flags.$$" s arm q src flag need found="" must=1
	local -a pats arms

	s=$(for q in "${EXPANDED[@]}"; do header "$q" Script; done | head -n 1)
	[ -n "$s" ] || return 0
	arms=("$@")
	if [ ${#arms[@]} = 0 ]; then
		arms=(fixed ablated)
		must=0
	fi
	for arm in "${arms[@]}"; do
		pats=()
		for q in "${EXPANDED[@]}"; do
			if [ $arm = ablated ] || in_fixed "$q"; then
				pats+=("$q")
			fi
		done
		GIT_INDEX_FILE=$idx git -C "$REPO" read-tree "$REV"
		for q in ${pats[@]+"${pats[@]}"}; do
			GIT_INDEX_FILE=$idx git -C "$REPO" apply --cached "$q"
		done
		if ! src=$(GIT_INDEX_FILE=$idx git -C "$REPO" show ":$s" 2>/dev/null); then
			if [ $must = 1 ]; then
				rm -f "$idx"
				die 2 "$s, a Script:, is no file of the $arm arm's tree over $SHORT, which runs it"
			fi
			continue
		fi
		found=1
		for flag in --kvm --tcg; do
			if ! grep -q -e "$flag" <<< "$src"; then
				rm -f "$idx"
				die 2 "$s, as the $arm arm has it over $SHORT, is told its arm's accelerator, --kvm or --tcg, and names no $flag: it would take it for an argument of its own (#1118)"
			fi
		done
		for need in $(sed -n -E 's/^(#[[:space:]]*)?Needs:[[:space:]]*//p' <<< "$src"); do
			for q in "${EXPANDED[@]}"; do header "$q" Option; done | grep -qxF -e "$need" && continue
			rm -f "$idx"
			die 2 "$s, as the $arm arm has it over $SHORT, needs a build with $need (its Needs: line), and no Option: line of the patches gives it: both arms would boot a bundle it cannot type at (#988)"
		done
	done
	rm -f "$idx"
	[ -n "$found" ] || die 2 "$s, a Script:, is no file of either arm's tree over $SHORT"
}

# Each patch on its own, over its bases: a patch is not checked over the
# unrelated ones given beside it, which may touch the same lines.
if [ $CHECK = 1 ]; then
	bad=0
	for p in "${PATCHES[@]}"; do
		EXPANDED=()
		VISITING=()
		ASKED=("$p")
		with_bases "$p"
		one_command
		without_said
		premise_quoted
		accel_said
		if check_applies "${EXPANDED[@]}"; then
			script_flags_named
		else
			bad=1
		fi
	done
	exit $((bad * 2))
fi

[ $ABLATIONS -gt 0 ] || die 2 "no ablation among the patches: there is nothing for a test to catch"

# #804: a patch that only a machine's metal can judge -- Intel's counters, which
# no QEMU here offers: victus and pavillion are AMD, and OMEGA's KVM gives no
# virtual PMU on its hybrid processor.  Booted here, both arms would print the
# same refusal and the ablation would read as not caught.  Its Note says how it
# was run there; --check-all still asks whether it applies.
for p in "${EXPANDED[@]}"; do
	machine=$(header "$p" Machine | head -n 1)
	[ -z "$machine" ] ||
		die 2 "$(basename "$p") is judged on $machine's metal (its Machine:), not under QEMU: its Note says how it was run"
done

# #986: a patch asked under QEMU whose catch needs a kind of host, Host: --
# "amd", where only AMD's KVM refuses what the ablated tree does
# (477-sysret-base: Intel's lets SYSRET's old SS through), "intel", where AMD's
# monitor ends a wait the ablated tree no longer ends (738-wake-without-the-
# store), or "slow", where a race shows only in a guest slowed by a host held
# low (615-displaced-to-set, run at 1.4 GHz).  Elsewhere both arms boot alike
# and the ablated one reads NOT CAUGHT whatever the tree: the sweeps of 22/11
# and 06/12 read 477 and 615 so.  Refused, as Machine: is, on a host that is
# not one.
# "slow" is every core's cpufreq ceiling at 1.6 GHz or under; a host with no
# cpufreq to ask is not one.
# 🔴 #1184: "physical" is a host that is no guest itself, whose processors do
# not have CPUID's hypervisor bit.  A guest under KVM there is a guest's guest,
# and one left its HLT and MWAIT, by qemu's -overcommit cpu-pm=on, never came
# up on GitHub's Intel runners: 5 boots of 5, and in the sweep of 20/12 no
# guest of that runner's ran after one, eight ablations read NOT CAUGHT by
# boots that printed nothing, and the job's last forty never asked.
# A patch with several Host: lines asks for a host that is all of them.
# UROS_ABLATE_CPUINFO names a file read instead of /proc/cpuinfo, for
# harness-lifecycle-check.sh, which has one host to ask of both kinds.
CPUINFO=${UROS_ABLATE_CPUINFO:-/proc/cpuinfo}
host_is() {	# amd | intel | slow | physical
	local f top=0
	case $1 in
	amd)	grep -q '^vendor_id[[:space:]]*: AuthenticAMD' "$CPUINFO" ;;
	intel)	grep -q '^vendor_id[[:space:]]*: GenuineIntel' "$CPUINFO" ;;
	physical) ! grep -q '^flags[[:space:]]*:.* hypervisor\( \|$\)' "$CPUINFO" ;;
	slow)	for f in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_max_freq; do
			[ -r "$f" ] || return 1
			[ "$(cat "$f")" -le "$top" ] || top=$(cat "$f")
		done
		[ "$top" -gt 0 ] && [ "$top" -le 1600000 ] ;;
	*)	return 1 ;;
	esac
}
for p in "${EXPANDED[@]}"; do
	while IFS= read -r h; do
		[ -n "$h" ] || continue
		host_is "$h" ||
			die 2 "$(basename "$p") is asked on a host that is $h (its Host:), and this one is not: its Note says why"
	done < <(header "$p" Host)
done

check_applies "${EXPANDED[@]}" || exit 2

# #670: a test read off the screen.  Screen: lines, one argument of
# fbcons-readback.py each so that none needs quoting, boot every arm with that
# script and its build instead of with run-x86_64.sh, and Expect: is matched
# against what the script printed.  The way to catch an ablation on a machine
# with no UART, which has no serial log to read.
mapfile -t SCREEN < <(for p in "${EXPANDED[@]}"; do header "$p" Screen; done)

# #618: a test that is a script of its own.  Script: lines, the first the
# script's path in the tree and each one after it one argument, run every arm
# with that script of the arm's own tree, its build in UROS_BUILD_DIR and
# its arm's accelerator, --kvm under KVM and --tcg under TCG (#1118), and
# Expect: is matched against what it printed, and the log of a boot it made
# through run-x86_64.sh beside it (#1102).  Other files that it keeps go in a
# directory of its own beside that log, whose name it has in UROS_X86_64_LOG
# (#975).  For what no single run's log can show: a run interrupted, and what it
# left behind.
mapfile -t SCRIPT < <(for p in "${EXPANDED[@]}"; do header "$p" Script; done)
[ ${#SCREEN[@]} -gt 0 ] && [ ${#SCRIPT[@]} -gt 0 ] &&
	die 2 "the patches have both Screen: and Script: lines: an arm is run one way"
# #1118: a Script:'s arguments under ACC, in SARGS: what the plan says of each
# accelerator and what each arm of it runs, one list, so that the plan cannot
# say one command line and the arms run another.
script_args() {	# ACC
	SARGS=("--$1" "${SCRIPT[@]:1}")
}

# #970: build options of the patches' own.  Option: lines, one CMake -D each,
# which every arm's build takes after the main build's configuration: for a
# test that only a build with something more or less boots -- the #920
# readbacks build without gpu_server, which the main build has had since
# #1108, so that the console keeps the screen.  Both arms take them, so the
# one difference between the two is still the patch.
mapfile -t OPTION < <(for p in "${EXPANDED[@]}"; do header "$p" Option; done)

if [ ${#RUN[@]} -eq 0 ] && [ ${#SCREEN[@]} -eq 0 ] && [ ${#SCRIPT[@]} -eq 0 ]; then
	run=$(for p in "${PATCHES[@]}" "${EXPANDED[@]}"; do header "$p" Run; done | head -n 1)
	[ -n "$run" ] || die 2 "no Run: line in the patches, and no RUN-ARGS after --"
	# #975: a line written for a person -- "i386 -- scripts/suite-i386.sh -r
	# bundle-kvm-4", an i386 ablation's -- is nothing run-x86_64.sh can be
	# handed: it said "'i386' is not a number" once both arms were built, and
	# each sweep of every patch, 22/11 to 20/12, had seven or eight of its
	# eight jobs end with 3 for the 20 of them.
	case "$run" in
	-*)	;;
	*)	die 2 "the Run: line is written for a person, not for run-x86_64.sh (#975): \"$run\"" ;;
	esac
	read -r -a RUN <<< "$run"
fi

EXPECT=$(for p in "${PATCHES[@]}"; do
	if [ "$(header "$p" Kind | head -n 1)" = ablation ]; then
		header "$p" Expect
	fi
done)
[ -n "$EXPECT" ] || die 2 "no Expect: line in the ablation patches: nothing would say the test caught it"

# #986: a race one boot does not always reach.  Tries: N on an ablation says
# its catch is asked up to N times: each ask boots the ablated arm until a boot
# is caught, N at most, and is caught if one was.  924-wake-after-the-lock was
# caught in 4 of 6 boots on OMEGA, and a sweep, which boots each patch once,
# could not ask it.  The most any ablation of the run asks for; 1 without the
# line, an ask being one boot.
TRIES=1
for p in "${PATCHES[@]}"; do
	[ "$(header "$p" Kind | head -n 1)" = ablation ] || continue
	t=$(header "$p" Tries | head -n 1)
	[ -n "$t" ] || continue
	case "$t" in
	*[!0-9]*|0)	die 2 "$(basename "$p")'s Tries: takes a number of boots, not '$t'" ;;
	esac
	[ "$t" -le "$TRIES" ] || TRIES=$t
done

# #1010: what each fixed boot must show for the ablated arm to be asked, from
# every patch of the run, the bases too, each once.  A premise is read off a
# fixed boot, so it brings the fixed arm in when --ab was not given.  A patch
# that says it needs none says so to its reader, and nothing is read off a
# boot for it.
PREMISE=$(for p in "${EXPANDED[@]}"; do header "$p" Premise; done | grep -v '^none -- ' | awk '!seen[$0]++')
# #1119: and what a base that is an ablation is caught by, on its own: a boot of
# the fixed arm that shows it is one that the harness fails for that.
BASE_EXPECT=$(for p in "${BASES[@]}"; do header "$p" Expect; done)
base_names=$(for p in "${BASES[@]}"; do basename "$p"; done | paste -sd' ' -)
# What brought the fixed arm in, where --ab did not.
AB_FOR=""
if [ $AB = 0 ]; then
	[ -z "$PREMISE" ] || AB_FOR="the premise (#1010)"
	[ -z "$base_names" ] || AB_FOR="${AB_FOR:+$AB_FOR and for }$base_names, which the patches go over (#1119)"
	[ -z "$AB_FOR" ] || AB=1
fi

if [ $AB = 1 ]; then
	ARMS=(fixed ablated)
else
	ARMS=(ablated)
fi
# #1118: the Script:'s flags, of the arms the run has.
script_flags_named "${ARMS[@]}"

# #1130: UROS_ABLATE_SLOTS="NAME:PROCESSORS ..." -- the arms of each pair boot
# side by side, each in a slot of run-x86_64.sh's (UROS_X86_64_SLOT and
# UROS_X86_64_CORES), the first arm in the first slot and so on, and a pair
# takes the time of one boot.  A boot here is read for a line, never for a
# time, and the slots keep the qemus off each other's processors.  For a Run:
# patch's boots alone, which run-x86_64.sh makes: a Screen: or Script: patch's
# boot is another tool's, and takes the machine whole; and one arm has no pair.
SLOTS=()
read -r -a SLOTS <<< "${UROS_ABLATE_SLOTS:-}"
for s in "${SLOTS[@]}"; do
	[[ $s =~ ^[a-z0-9-]+:[0-9][0-9,-]*$ ]] ||
		die 2 "UROS_ABLATE_SLOTS: '$s' is not NAME:PROCESSORS, a slot's name and the processors taskset pins it to"
done
PARALLEL=""
SLOTS_UNUSED=""
if [ ${#SLOTS[@]} -gt 0 ]; then
	if [ ${#ARMS[@]} -lt 2 ]; then
		SLOTS_UNUSED="one arm, no pair to boot side by side"
	elif [ ${#SCREEN[@]} -gt 0 ] || [ ${#SCRIPT[@]} -gt 0 ]; then
		SLOTS_UNUSED="a Screen: or Script: patch's boot is another tool's, which takes the machine whole"
	elif for p in "${EXPANDED[@]}"; do header "$p" Measure; done | grep -q .; then
		SLOTS_UNUSED="a Measure: patch's boots are timed, and a timing has the machine to itself"
	elif [ ${#SLOTS[@]} -lt ${#ARMS[@]} ]; then
		SLOTS_UNUSED="${#SLOTS[@]} slot(s) for ${#ARMS[@]} arms"
	else
		PARALLEL=1
	fi
fi

# #980: why this run's ablated boots are let run past the line that catches
# them, empty when they are stopped there.
RUNS_ON=""
if [ $WHOLE = 1 ]; then
	RUNS_ON="--whole was given"
elif [ ${#SCREEN[@]} -gt 0 ] || [ ${#SCRIPT[@]} -gt 0 ]; then
	RUNS_ON="a Screen: or Script: patch's boot is another tool's"
elif for p in "${EXPANDED[@]}"; do header "$p" Measure; done | grep -q .; then
	RUNS_ON="a Measure: patch's boots are timed"
elif grep -q '^diff --git a/scripts/' "${EXPANDED[@]}"; then
	RUNS_ON="a patch changes scripts/, and the stop goes through the arm's own run-x86_64.sh"
fi

# 🔴 #1116: THE REFERENCE BUILD'S CACHE AGAINST THE PRESET OF THE TREE TESTED.
#
# Each arm is configured with the options of the reference build's cache
# (configure(), below), and a cache keeps what it was given when it was made:
# a preset changed since does not reach it.  Once #1108 put gpu_server in the
# preset, a build configured before it built both arms without gpu_server,
# and entry 74's patches read NOT CAUGHT, the tree never having been asked.
# The reference build is there for builds the preset does not make -- ush's
# and char's, configured from the preset with options of their own -- so its
# options are kept, and what is refused is a cache that disagrees with a value
# the preset of $REV sets.  An Option: line of the patches names the value it
# wants, and is taken over both.  A boolean is compared as CMake reads one.
cmake_bool() {	# VALUE: ON or OFF as CMake reads it, the value itself if not a boolean
	case $(printf '%s' "$1" | tr '[:lower:]' '[:upper:]') in
	ON|YES|TRUE|Y|1)	echo ON ;;
	OFF|NO|FALSE|N|0|'')	echo OFF ;;
	*)			printf '%s\n' "$1" ;;
	esac
}
ref_disagrees() {	# the preset's values the reference cache disagrees with, one a line
	local cache="$REF/CMakeCache.txt" n v c
	[ -r "$cache" ] || return 0	# configure() says so, with its own words
	while read -r n v; do
		printf '%s\n' "${OPTION[@]}" | grep -q -e "^-D$n=" -e "^-D$n:" && continue
		c=$(sed -n "s/^$n:[A-Z]*=//p" "$cache" | head -n 1)
		[ "$(cmake_bool "$c")" = "$(cmake_bool "$v")" ] ||
			echo "$n is ${c:-unset} in the cache, where the preset says $v"
	done < <(git -C "$REPO" show "$REV:uros/cmake/presets/x86_64.cmake" 2>/dev/null |
		sed -n 's/^set(\([A-Za-z0-9_]*\) \([^ )]*\) CACHE .*/\1 \2/p')
}
STALE=$(ref_disagrees)
if [ -n "$STALE" ]; then
	echo "ablate: the reference build, $REF, was configured otherwise than the preset of $SHORT says (#1116):"
	printf '%s\n' "$STALE" | sed 's/^/ablate:   /'
	die 3 "configure it again from the preset (cmake -C uros/cmake/presets/x86_64.cmake), or name the value on an Option: line of the patch"
fi

# Everything a run refuses has been refused by now, before anything is built:
# a plan is the run up to here, and what it would do after (#656).
if [ $PLAN = 1 ]; then
	for p in "${EXPANDED[@]}"; do
		what=$(header "$p" 'Takes out'; header "$p" 'Holds open')
		echo "ablate: plan: $(basename "$p"): $(header "$p" Kind | head -n 1)," \
			"$(header "$p" Issue | head -n 1): ${what:-says nothing of what it does}"
	done
	if [ ${#SCREEN[@]} -gt 0 ]; then
		echo "ablate: plan: fbcons-readback.py is given: ${SCREEN[*]}"
		read_from="what fbcons-readback.py printed"
	elif [ ${#SCRIPT[@]} -gt 0 ]; then
		echo "ablate: plan: ${SCRIPT[0]} is run, given: ${SCRIPT[*]:1}"
		# #1118: and told its arm's accelerator, as each arm runs it.
		for a in "${ACCELS[@]}"; do
			script_args "$a"
			echo "ablate: plan: under $a, as ${SCRIPT[0]} ${SARGS[*]}"
		done
		read_from="what ${SCRIPT[0]} printed, or of the log of a boot it made,"
	else
		echo "ablate: plan: run-x86_64.sh is given: ${RUN[*]}"
		read_from="the log, or of what run-x86_64.sh printed,"
	fi
	while IFS= read -r e; do
		echo "ablate: plan: caught if a line of $read_from matches: $e"
	done <<< "$EXPECT"
	if [ -n "$PREMISE" ]; then
		while IFS= read -r e; do
			echo "ablate: plan: asked only beside a fixed boot that shows, in its log or what its run printed: $e (Premise:)"
		done <<< "$PREMISE"
	fi
	[ -z "$AB_FOR" ] || echo "ablate: plan: the fixed arm is booted for $AB_FOR, though --ab was not given"
	if [ -z "$RUNS_ON" ]; then
		echo "ablate: plan: an ablated boot is stopped at the first line that matches, and caught there (#980)"
	else
		echo "ablate: plan: an ablated boot runs to its end once caught too: $RUNS_ON (#980)"
	fi
	if [ $AB = 1 ]; then
		echo "ablate: plan: the fixed arm is $SHORT with the $((${#FIXED[@]} - ${#BASES[@]})) widen patch(es)${base_names:+ and with $base_names, which the patches go over (#1119)}, the ablated arm with all ${#EXPANDED[@]}"
	else
		echo "ablate: plan: one arm, $SHORT with all ${#EXPANDED[@]} patch(es)"
	fi
	least=$((BOOTS * ${#ACCELS[@]} * ${#ARMS[@]}))
	if [ "$TRIES" = 1 ]; then
		echo "ablate: plan: $BOOTS boot(s) per arm under each of ${ACCELS[*]}, $least in all"
	else
		echo "ablate: plan: $BOOTS ask(s) per arm under each of ${ACCELS[*]}, each up to $TRIES tries until one is caught (Tries:), $least to $((least * TRIES)) in all"
	fi
	[ -z "$BEFORE" ] ||
		echo "ablate: plan: an ablated boot read NOT CAUGHT is booted again over $BSHORT, under its accelerator, to say whether $SHORT lost the catch (--before)"
	if [ -n "$PARALLEL" ]; then
		said=""
		for i in "${!ARMS[@]}"; do
			said="${said:+$said, }the ${ARMS[i]} arm in slot ${SLOTS[i]%%:*} (processors ${SLOTS[i]#*:})"
		done
		echo "ablate: plan: the arms of each pair boot side by side: $said (#1130)"
	elif [ -n "$SLOTS_UNUSED" ]; then
		echo "ablate: plan: the slots given are not used: $SLOTS_UNUSED (#1130)"
	fi
	exit 0
fi

# #1130: the repository's lock for adding and removing worktrees, which runs
# side by side would otherwise race to name in .git/worktrees.
WT_LOCK="$(git -C "$REPO" rev-parse --path-format=absolute --git-common-dir)/ablate-worktree.lock"
# #1130: a directory of its own, taken by mkdir, which only one of two runs
# started in the same second over the same tree wins; the other takes the
# next name.  scripts/ablations-in-slots.sh starts several at once.
mkdir -p "$DIR/runs"
RUNDIR="$DIR/runs/$(date +%Y%m%d-%H%M%S)-$SHORT"
n=1
until mkdir "$RUNDIR" 2>/dev/null; do
	n=$((n + 1))
	RUNDIR="$DIR/runs/$(date +%Y%m%d-%H%M%S)-$SHORT-$n"
done
printf '%s\n' "$EXPECT" > "$RUNDIR/expect"
[ -z "$PREMISE" ] || printf '%s\n' "$PREMISE" > "$RUNDIR/premise"
[ -z "$BASE_EXPECT" ] || printf '%s\n' "$BASE_EXPECT" > "$RUNDIR/base-expect"
[ -z "$AB_FOR" ] || echo "ablate: the fixed arm is booted for $AB_FOR, though --ab was not given"

# #1010: the first premise no line of the boot's files matches, or nothing.
# Its files are the serial log and what the run printed: a Script: run's
# output is what its Expect is read off, and the kernel's lines, where a
# widen says its window was open, are in the log beside it.  Read off the
# output alone, 889-widen-a48-round-robin's line was in none of its fixed
# boots, which said it 4 times of 4 in their logs.  Each is read as an
# Expect is, with its cut lines rejoined (#943).  A Screen: boot's log is in
# its own directory, and what the kernel or a test printed is read there
# (#1119), which a ^ before the text sees to: what the script printed quotes
# each text that it was asked for.
premise_missing() {	# FILE...
	local pr f
	[ -s "$RUNDIR/premise" ] || return 0
	while IFS= read -r pr; do
		for f in "$@"; do
			[ -f "$f" ] && "$REPO/scripts/ablate-match.sh" "$f" <(printf '%s\n' "$pr") && continue 2
		done
		printf '%s\n' "$pr"
		return 0
	done < "$RUNDIR/premise"
}

cleanup() {
	local arm

	# #1130: a boot of the other arm left in flight, by an exit between the
	# two judgements, is stopped before its worktree goes.
	if [ -n "${CHILD:-}" ]; then
		# shellcheck disable=SC2086
		kill -TERM $CHILD 2>/dev/null
		# shellcheck disable=SC2086
		wait $CHILD 2>/dev/null
		CHILD=""
	fi
	[ $KEEP = 1 ] && return
	for arm in "${ARMS[@]}"; do
		[ -d "$RUNDIR/$arm" ] || continue
		( flock 9; git -C "$REPO" worktree remove --force "$RUNDIR/$arm" ) 9> "${WT_LOCK:-/dev/null}" ||
			echo "ablate: the $arm arm's worktree was not removed: git worktree remove --force $RUNDIR/$arm" >&2
	done
	return 0
}
# 🔴 A SECOND SIGNAL WAITS UNTIL THE WORKTREES ARE GONE (#801), as in
# run-x86_64.sh.  Stopping a unit signals what is left of it twice -- its main
# process, a script with no trap, dies on the first -- and the second ended
# the EXIT trap's git worktree remove: a run stopped in a boot left both arms,
# 2 runs of 2.  So INT, TERM and HUP are ignored while they go, and get their
# default back only for the kill that ends the script; and a removal that
# fails says which, where under set -e it ended the loop before the other arm.
stopped_by() {
	trap - EXIT
	trap '' INT TERM HUP
	if [ -n "$CHILD" ]; then
		# shellcheck disable=SC2086 -- #1130: every boot in flight
		kill -TERM $CHILD 2>/dev/null
		# shellcheck disable=SC2086
		wait $CHILD 2>/dev/null
	fi
	cleanup
	echo "ablate: stopped by SIG$1" >&2
	trap - INT TERM HUP
	kill -s "$1" "$$"
}
# #951: SIGTERM is how ci/job.sh stops an A/B or a sweep at a campaign job's
# time, and it asks more of a run than INT and HUP do: the boot it stops is
# said, in a row of its own, and so is what the boots before it said.  So the
# trap passes it on to what the run is doing, a build or a boot, which is a
# job waited for so that the trap runs during it (#801), and the run stops
# where it is: before its first boot, after the build it was in; in a boot,
# once that boot has stopped; or between two, before the next.
CHILD=""
STOP=""
trap cleanup EXIT
trap 'stopped_by INT' INT
trap 'STOP=TERM; [ -z "$CHILD" ] || kill -TERM $CHILD 2>/dev/null' TERM
trap 'stopped_by HUP' HUP
# A long step, run as a job waited for: its status, or that of its stop.  A
# SIGTERM during the wait ends it at once, with 143 whatever the job did, and
# the job's own status is the next wait's; one that came before the job was
# known is passed on here.  The job gets SIGINT and SIGQUIT back, which an
# asynchronous command of a shell without job control starts with ignored: a
# Ctrl-C is its own to stop at, as it was in the foreground.  The boots below
# are started the same way.
waited() {
	local rc=0
	env --default-signal=INT,QUIT "$@" <&0 &
	CHILD=$!
	[ -z "$STOP" ] || kill -TERM "$CHILD" 2>/dev/null
	wait "$CHILD" || rc=$?
	if [ -n "$STOP" ] && [ $rc -gt 128 ]; then
		rc=0
		wait "$CHILD" || rc=$?
	fi
	CHILD=""
	return $rc
}
# A run asked to stop before its first boot ends here, its worktrees removed:
# nothing was booted, so nothing is said but where it stopped.
stop_before_boots() {	# what it was doing
	[ -z "$STOP" ] && return 0
	trap - EXIT
	trap '' INT TERM HUP
	cleanup
	echo "ablate: stopped by SIG$STOP while $1, before its first boot"
	trap - INT TERM HUP
	kill -s "$STOP" "$$"
}

# The build is configured with every OSFMK_* and UROS_* option of the reference
# build, which may have some that the preset does not name, and none that it
# names otherwise (ref_disagrees, above).
configure() {
	local wt=$1 cache="$REF/CMakeCache.txt" gen bt l n rest t v opts=()

	[ -r "$cache" ] || { echo "no $cache to take the configuration from"; return 1; }
	gen=$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' "$cache")
	bt=$(sed -n 's/^CMAKE_BUILD_TYPE:STRING=//p' "$cache")
	while IFS= read -r l; do
		n=${l%%:*}
		rest=${l#*:}
		t=${rest%%=*}
		v=${rest#*=}
		opts+=("-D$n:$t=$v")
	done < <(grep -E '^(OSFMK|UROS)_[A-Z0-9_]*:(BOOL|STRING|UNINITIALIZED)=' "$cache" | grep -v '_LAST:')
	echo "configuring with ${#opts[@]} options of $REF, and ${#OPTION[@]} of the patches': ${OPTION[*]}"
	waited cmake -S "$wt/uros" -B "$wt/uros/build-x86_64" -G "$gen" -DCMAKE_BUILD_TYPE="$bt" "${opts[@]}" "${OPTION[@]}"
}

# The first line of a boot's files that an ERE of FILE matches: its serial log,
# then what its run printed.
line_of() {	# FILE BOOT
	local f
	for f in "$RUNDIR/$2.log" "$RUNDIR/$2.out"; do
		[ -f "$f" ] && "$REPO/scripts/ablate-match.sh" --line "$f" "$1" && return 0
	done
	return 1
}

# One worktree per arm: the ablated one takes every patch, the fixed one those
# that are not asked about.
for arm in "${ARMS[@]}"; do
	wt="$RUNDIR/$arm"
	# #1130: one worktree add at a time in the repository, which runs side by
	# side would otherwise race to name in .git/worktrees.
	( flock 9; git -C "$REPO" worktree add -q --detach "$wt" "$REV" ) 9> "$WT_LOCK"
	if [ "$arm" = ablated ]; then
		apply=("${EXPANDED[@]}")
	else
		apply=("${FIXED[@]}")
	fi
	for p in "${apply[@]}"; do
		git -C "$wt" apply "$p" || die 2 "$(basename "$p") does not apply to $SHORT"
	done
	configure "$wt" > "$RUNDIR/$arm-configure.log" 2>&1 ||
		{ stop_before_boots "configuring the $arm arm"; die 3 "$arm: the configuration failed, see $RUNDIR/$arm-configure.log"; }
	stop_before_boots "configuring the $arm arm"
	waited ninja -C "$wt/uros/build-x86_64" > "$RUNDIR/$arm-build.log" 2>&1 ||
		{ stop_before_boots "building the $arm arm"; die 3 "$arm: the tree does not build, see $RUNDIR/$arm-build.log"; }
	stop_before_boots "building the $arm arm"
	# Which kernel the arm built, by its code: the md5 of the whole file
	# changes from one build of the same tree to the next, the md5 of .text
	# does not, so the two arms' lines say whether their kernels differ.
	# #734: and they can say it.  The kernel's __FILE__ strings were absolute
	# paths, fixed/ and ablated/ differ in length, and every string after
	# them moved, so the two md5s differed whatever the patches changed; the
	# build maps the paths to src/... and build/... now.  The same md5 on both
	# lines says the patches left the kernel's code alone: a patch outside the
	# kernel, or a kernel patch under an #if the configuration leaves off.
	kernel="$wt/uros/build-x86_64/export/uros/boot/mach_kernel"
	objcopy -O binary --only-section=.text "$kernel" "$RUNDIR/$arm.text" 2>/dev/null ||
		die 3 "$arm: no kernel text to read at $kernel"
	echo "ablate: $arm tree built ($SHORT + ${#apply[@]} patches), kernel .text md5 $(md5sum < "$RUNDIR/$arm.text" | cut -c1-12)"
	rm -f "$RUNDIR/$arm.text"
done

CSV="$DIR/ablate.csv"
[ -s "$CSV" ] ||
	echo "date,time,host,base,patches,arm,boot,accel,run,clock_mhz,power,harness_status,verdict,log" > "$CSV"
names=$(for p in "${EXPANDED[@]}"; do basename "$p" .patch; done | paste -sd+)
# uname and not hostname: the Arch Linux container the campaign runs in has
# no hostname, which is in inetutils, and this line under set -e ended its
# first A/B with both arms built and no boot (#656).
host=$(uname -n)

caught=0 missed=0 passed=0 failed=0
# #986: tries missed before a catch or an ask's end, and the try each caught
# ask was caught at.
missed_tries=0
caught_at=()
# #1010: fixed boots without their premise, and the ablated boots beside them
# that were not caught: not asked, rather than uncaught.
unpremised=0 unaskable=0
# #1010: and fixed boots, and ablated asks, whose Script: said a check NOT ASKED.
unasked_fixed=0 unasked_ablated=0
# #1018: boots not seen whole, the kernel's log having lost bytes on the way
# to the wire: an ablated one is neither caught nor missed, a fixed one
# neither passed nor failed.
unseen_ablated=0 unseen_fixed=0
# #1010: the accelerators under which an ablated boot read NOT CAUGHT, for
# --before.
MISSED_ACCS=""
# #951: the boots made so far, of all the run plans, for the line a stopped run
# ends with.
# #1130: one arm's boot of the pair started, a job waited for as the boots
# always were: its PID in ARM_CHILD and among the boots in flight in CHILD,
# which a stop signals, its log in ARM_LOG, its start in ARM_START.
declare -A ARM_CHILD=() ARM_LOG=() ARM_START=()
launch_arm() {	# ARM INDEX
	local arm=$1 i=$2 log kvm=() slot=()
	MADE=$((MADE + 1))
	log="$RUNDIR/$arm-$acc-$b.log"
	[ "$acc" = kvm ] && kvm=(--kvm)
	[ -z "$PARALLEL" ] || slot=(UROS_X86_64_SLOT="${SLOTS[i]%%:*}" UROS_X86_64_CORES="${SLOTS[i]#*:}")
	# 🔴 EACH ARM BOOTS ITS OWN BUILD (#656).  run-x86_64.sh takes
	# UROS_BUILD_DIR from the environment when it finds one there, and
	# the caller's environment reaches both arms.  scripts/ci/job.sh
	# exports it, so both arms would boot the one build it names: an
	# A/B of a tree against itself, which no log would show, because a
	# log does not say which tree it booted (#587).  So every boot is
	# handed its arm's build here.
	# #951: and each is a job waited for, so that a SIGTERM's
	# trap runs during it and passes the signal on; its
	# standard input named, which an asynchronous command
	# would otherwise have from /dev/null.
	ARM_START[$arm]=$SECONDS
	if [ ${#SCREEN[@]} -gt 0 ]; then
		# #670: its own build again, read off its screen; the
		# script's exit 2 is a run it could not make, as the
		# harness's is.
		log="$RUNDIR/$arm-$acc-$b.out"
		mkdir -p "$RUNDIR/$arm-$acc-$b"
		env --default-signal=INT,QUIT python3 "$RUNDIR/$arm/scripts/fbcons-readback.py" "${kvm[@]}" \
			--build "$RUNDIR/$arm/uros/build-x86_64" \
			--out "$RUNDIR/$arm-$acc-$b" "${SCREEN[@]}" \
			> "$log" 2>&1 <&0 &
	elif [ ${#SCRIPT[@]} -gt 0 ]; then
		# #618: its own tree's script, with its own build;
		# its exit 2 is a run it could not make.  A boot it
		# makes through run-x86_64.sh with no log of its own
		# writes the log beside this output, not over the
		# default one, which every arm would share (#591).
		log="$RUNDIR/$arm-$acc-$b.out"
		script_args "$acc"
		UROS_BUILD_DIR="$RUNDIR/$arm/uros/build-x86_64" \
		UROS_X86_64_LOG="$RUNDIR/$arm-$acc-$b.log" \
			env --default-signal=INT,QUIT "$RUNDIR/$arm/${SCRIPT[0]}" "${SARGS[@]}" \
			> "$log" 2>&1 <&0 &
	else
		# #1130: in its slot when the arms boot side by side.
		env --default-signal=INT,QUIT "${slot[@]}" \
			UROS_BUILD_DIR="$RUNDIR/$arm/uros/build-x86_64" UROS_X86_64_LOG="$log" \
			"$RUNDIR/$arm/scripts/run-x86_64.sh" "${kvm[@]}" "${RUN[@]}" \
			> "$RUNDIR/$arm-$acc-$b.out" 2>&1 <&0 &
	fi
	ARM_CHILD[$arm]=$!
	ARM_LOG[$arm]=$log
	CHILD="${CHILD:+$CHILD }$!"
	[ -z "$STOP" ] || kill -TERM "$!" 2>/dev/null
	return 0
}
# #980: waits for an ablated boot until it ends, or until a line of its files
# matches an Expect:, and then stops it as a stop from outside does: SIGTERM to
# run-x86_64.sh, which stops its qemu and gives its lock back (#801).  Answers 0
# if it sent one.  The files are the two the verdict is read from, read as it
# reads them, but for a line still being written: half a line can match what
# the whole of it does not, and is left for the next look.  Of two arms side by
# side, the ablated boot is looked at once the fixed one is judged: the pair
# lasts as long as that one, whichever way.
stop_at_line() {	# PID FILE...
	local pid=$1 f n size last=""
	shift
	while kill -0 "$pid" 2>/dev/null; do
		# #951: a stop from outside, which its trap has passed on.
		[ -z "$STOP" ] || return 1
		size=$(stat -c %s "$@" 2>/dev/null | paste -sd+)
		if [ "$size" != "$last" ]; then
			last=$size
			for f in "$@"; do
				[ -s "$f" ] || continue
				n=$(wc -l < "$f")
				"$REPO/scripts/ablate-match.sh" <(head -n "$n" "$f") "$RUNDIR/expect" || continue
				kill -TERM "$pid" 2>/dev/null
				return 0
			done
		fi
		sleep 1
	done
	return 1
}
MADE=0
TOTAL=$(( BOOTS * ${#ACCELS[@]} * ${#ARMS[@]} * TRIES ))
# #986: with tries, the most the run can make.
TOTAL_SAID=$TOTAL
[ "$TRIES" = 1 ] || TOTAL_SAID="at most $TOTAL"
STOPPED_AT=""
for i in $(seq 1 "$BOOTS"); do
	for acc in "${ACCELS[@]}"; do
		# #986: an ask's tries -- one, for a patch without Tries: -- each a pair
		# where the fixed arm is booted, until one is caught.
		ask_caught=0 ask_unseen=0 ask_unaskable=0 ask_unasked=0
		for t in $(seq 1 "$TRIES"); do
			# The boot's name in its files, its row and its lines: the ask,
			# and the try where there are tries.
			if [ "$TRIES" = 1 ]; then
				b=$i bsaid="boot $i"
			else
				b="$i-t$t" bsaid="boot $i, try $t of $TRIES"
			fi
			# #1010: what the fixed boot of this pair said of the premise.
			pair_premise=""
			for ai in "${!ARMS[@]}"; do
				arm=${ARMS[ai]}
				# #1130: side by side, both boots of the pair start at its
				# first arm; one at a time, each arm's at its turn.  Each is
				# then waited for and judged in turn, the fixed one first, as
				# the ablated one's premise is the fixed one's.
				if [ -z "$PARALLEL" ] || [ "$ai" = 0 ]; then
					# #951: asked to stop between two boots, it starts no other.
					if [ -n "$STOP" ]; then
						STOPPED_AT="before boot $((MADE + 1)) of $TOTAL_SAID"
						break 4
					fi
					set +e
					if [ -n "$PARALLEL" ]; then
						for aj in "${!ARMS[@]}"; do
							launch_arm "${ARMS[aj]}" "$aj"
						done
					else
						launch_arm "$arm" "$ai"
					fi
				fi
				set +e
				log=${ARM_LOG[$arm]}
				started=${ARM_START[$arm]}
				# #980: how far into the boot it was stopped at its line.
				at_line=""
				if [ "$arm" = ablated ] && [ -z "$RUNS_ON" ] &&
				   stop_at_line "${ARM_CHILD[$arm]}" "$RUNDIR/$arm-$acc-$b.log" "$RUNDIR/$arm-$acc-$b.out"; then
					at_line=$((SECONDS - started))
				fi
				wait "${ARM_CHILD[$arm]}"
				rc=$?
				if [ -n "$STOP" ] && [ $rc -gt 128 ]; then
					wait "${ARM_CHILD[$arm]}"
					rc=$?
				fi
				left=""
				for pid in $CHILD; do
					[ "$pid" = "${ARM_CHILD[$arm]}" ] || left="${left:+$left }$pid"
				done
				CHILD=$left
				set -e
				# Stopped by the signal, the boot is said to be, and judged no
				# further; one that ended by itself first is judged as any
				# other, and the run stops before the next.
				# #980: one that ended by itself before its stop came has the
				# status it ended with.
				[ $rc = 143 ] || at_line=""
				status=$rc
				ended="harness status $rc"
				if [ -n "$STOP" ] && [ $rc -gt 128 ] && [ -z "$at_line" ]; then
					verdict=stopped
				else
					# Above 128 the boot's runner was killed by a signal: a
					# run not made, like 2 and 3, and not a verdict on the
					# tree (#661's review, seven rounds).  Not the signal
					# this script sent it at its line (#980).
					case $rc in
					2|3|129|1[3-9][0-9]|2[0-5][0-9])
						[ -n "$at_line" ] ||
							die 3 "$arm, $acc, $bsaid: the harness could not run it (status $rc), see $RUNDIR/$arm-$acc-$b.out" ;;
					esac
					hit=0 by=""
					# In UTF-8 wherever this runs: over ssh a machine can have
					# no LANG at all, and in the C locale the . that a patch
					# writes for an em dash is one byte of three.  And with the
					# log's cut lines rejoined, as the harness reads it: a WRONG
					# line another writer cut at byte 256 read NOT CAUGHT (#943).
					# #1102: in the serial log and in what the run printed,
					# as a premise is read.  A Run: boot's verdict -- "still
					# waiting for:", "NOTHING ARRIVED for" -- is only in what
					# run-x86_64.sh printed, and read in the log alone an
					# Expect naming it was NOT CAUGHT whatever the tree did:
					# 526-idle-restores could never be caught, and
					# 970-lent-port-unchecked read 0 of 4.
					by=$(line_of "$RUNDIR/expect" "$arm-$acc-$b") && hit=1
					# #980: the stop and the verdict read the same files the
					# same way: apart, they would be this script's fault, and
					# no answer on the tree.
					if [ -n "$at_line" ]; then
						[ $hit = 1 ] ||
							die 3 "$arm, $acc, $bsaid: stopped at a line that matched, and none of $RUNDIR/$arm-$acc-$b.log or .out does"
						status="stopped at its line"
						ended="stopped at its line, $at_line s into the boot"
					fi
					lacks="" its_base=""
					# #1018: whether the boot was seen whole.  run-x86_64.sh
					# says NOT SEEN WHOLE of a boot that would have passed and
					# lost bytes of the kernel's log, and exits 4; beside a
					# failure it names the losses; the merge test puts them in
					# its verdict line's note.  An Expect absent from such a
					# boot may have been among the bytes lost.  Read at the
					# start of their lines, in the shape each writes them: a
					# script's own output may quote the words, as
					# harness-lifecycle-check.sh's klogloss does of its --judge,
					# and a fixed boot of 1018-loss-not-named read NOT SEEN
					# WHOLE for that.
					seen=whole
					grep -aqE -e '^  NOT SEEN WHOLE: reached the end' \
						-e "^          the kernel.s log lost bytes on the way to the wire" \
						-e "^merge-test: entry .*the kernel.s log lost [0-9]+ bytes" \
						"$RUNDIR/$arm-$acc-$b.out" && seen=part
					# #1010: whether what it asks was asked.  A 4 without
					# the words is a boot not seen whole, as above.
					unasked=""
					[ ${#SCRIPT[@]} -eq 0 ] || [ $rc != 4 ] ||
						unasked=$(grep -a -m1 -e '-- NOT ASKED$' "$RUNDIR/$arm-$acc-$b.out") || true
					if [ "$arm" = ablated ]; then
						if [ $hit = 1 ]; then
							verdict=CAUGHT
							ask_caught=1
						elif [ $seen = part ]; then
							verdict="NOT SEEN WHOLE"
							ask_unseen=$((ask_unseen + 1))
						elif [ "$pair_premise" = missing ]; then
							verdict="NOT ASKABLE"
							ask_unaskable=$((ask_unaskable + 1))
						elif [ -n "$unasked" ]; then
							verdict="NOT ASKED"
							ask_unasked=$((ask_unasked + 1))
						# #986: a miss with tries still to come, or after a
						# try that could not be asked, is a try missed; the
						# ask's own miss is its last try's, every try asked.
						elif [ "$t" -lt "$TRIES" ] || [ $((ask_unseen + ask_unaskable + ask_unasked)) -gt 0 ]; then
							verdict="MISSED TRY"
							missed_tries=$((missed_tries + 1))
						else
							verdict="NOT CAUGHT"
						fi
					else
						# #1119: a boot that the harness failed is
						# FAILED, its premise there or not.  The premise
						# was read first, for a harness that asks for what
						# a widen holds open and fails the boot where the
						# widen did not open it (762-refusal-unsaid, once),
						# and so a tree that fell inside the window, and a
						# script's check that said WRONG where the premise
						# was its PASS, read as not asked.  Which of the
						# two it was is in the boot's log, and the premise
						# that it lacks is said beside the verdict.
						# A fixed boot whose Expect matched says the test
						# took the fixed tree for the defect, or for its
						# base's, and fails whatever its premise.
						[ $hit = 1 ] ||
							lacks=$(premise_missing "$RUNDIR/$arm-$acc-$b.log" "$RUNDIR/$arm-$acc-$b.out" \
								"$RUNDIR/$arm-$acc-$b/fbcons-readback.log")
						[ -z "$lacks" ] || pair_premise=missing
						# #1119: the arm has an ablation in it that the
						# patch goes over, and the harness fails the boot
						# for that: by a line that its own Expect: names.
						[ $hit = 1 ] || [ $rc = 0 ] || [ $rc = 4 ] || [ ! -s "$RUNDIR/base-expect" ] ||
							its_base=$(line_of "$RUNDIR/base-expect" "$arm-$acc-$b") || true
						broke=""
						[ $rc = 0 ] || [ $rc = 4 ] || [ -n "$its_base" ] || broke=1
						if [ -n "$lacks" ] && [ -z "$broke" ]; then
							verdict="NO PREMISE"
							unpremised=$((unpremised + 1))
						# #1010: a check of its script's NOT ASKED, and no
						# premise that names the one the catch stands on.
						elif [ $hit = 0 ] && [ -n "$unasked" ] && [ -z "$PREMISE" ]; then
							verdict="NOT ASKED"
							unasked_fixed=$((unasked_fixed + 1))
							pair_premise=missing
						# #1018: a boot that would have passed, its kernel
						# log not seen whole -- the harness's 4, or the merge
						# test's 0 with the words in its note.  A failure
						# beside a loss stays a failure, as the harness says.
						elif [ $hit = 0 ] && { [ $rc = 0 ] || [ $rc = 4 ]; } &&
						     grep -aqE -e '^  NOT SEEN WHOLE: reached the end' \
							-e '^merge-test: entry .* -- as it should be .*NOT SEEN WHOLE: ' \
							"$RUNDIR/$arm-$acc-$b.out"; then
							verdict="NOT SEEN WHOLE"
							unseen_fixed=$((unseen_fixed + 1))
							pair_premise=shown
						elif [ $hit = 0 ] && { [ $rc = 0 ] || [ -n "$unasked" ] || [ -n "$its_base" ]; }; then
							verdict=PASSED
							passed=$((passed + 1))
							pair_premise=shown
						else
							verdict=FAILED
							failed=$((failed + 1))
						fi
					fi
				fi
				clock=$(sed -n 's/.*clock in run: median \([0-9]*\)MHz.*/\1/p' "$log" | head -n 1)
				power=$(sed -n 's/.*host start:.* power=\([^ ]*\).*/\1/p' "$log" | head -n 1)
				runcol="${RUN[*]}"
				[ ${#SCREEN[@]} -gt 0 ] && runcol="fbcons-readback.py ${SCREEN[*]}"
				[ ${#SCRIPT[@]} -gt 0 ] && runcol="${SCRIPT[*]}"
				# No comma inside a field: scripts/ci/job.sh and
				# pull-results.sh split a row on every comma, quotes or
				# not, and "-smp 1,sockets=2,..." or "-cpu max,hypervisor=off"
				# made a row of more columns, refused (#659).  The merge
				# test writes its topology the same way, with ';'.
				runcol=${runcol//,/;}
				echo "$(date +%F,%T),$host,$SHORT,$names,$arm,$b,$acc,\"$runcol\",$clock,$power,$status,$verdict,$log" >> "$CSV"
				if [ "$verdict" = stopped ]; then
					echo "ablate: $arm, $acc, $bsaid: stopped (SIG$STOP $((SECONDS - started)) s into the boot, harness status $rc)"
					STOPPED_AT="at boot $MADE of $TOTAL_SAID, $arm, $acc, $bsaid"
					break 4
				fi
				echo "ablate: $arm, $acc, $bsaid: $verdict ($ended, ${clock:-?} MHz, power ${power:-?})"
				# #1119: the line that the verdict stands on.  A catch
				# in a boot that the harness passed is the Expect's word
				# alone, and one that has gone stale reads so.
				if [ -n "$by" ] && [ "$arm" = fixed ]; then
					echo "ablate:   the Expect matches the fixed tree: ${by:0:300}"
				elif [ -n "$by" ] && [ $rc = 0 ]; then
					echo "ablate:   by a line of a boot that the harness passed: ${by:0:300}"
				elif [ -n "$by" ]; then
					echo "ablate:   by: ${by:0:300}"
				fi
				[ -z "$its_base" ] || echo "ablate:   the harness failed it for the defect of its base, $base_names: ${its_base:0:300}"
				[ -z "$lacks" ] || echo "ablate:   no line of it matches the premise: $lacks"
				[ -z "$unasked" ] || echo "ablate:   a check of it was not asked: $unasked"
			done
			[ $ask_caught = 0 ] || break
		done
		# #986: the ask, from its tries: caught if one was; not askable, or
		# not seen whole, if none was and a try could not be asked; missed
		# only if every try was asked and missed.
		if [ $ask_caught = 1 ]; then
			caught=$((caught + 1))
			caught_at+=("$t")
		elif [ $ask_unaskable -gt 0 ]; then
			unaskable=$((unaskable + 1))
		elif [ $ask_unseen -gt 0 ]; then
			unseen_ablated=$((unseen_ablated + 1))
		elif [ $ask_unasked -gt 0 ]; then
			unasked_ablated=$((unasked_ablated + 1))
		else
			missed=$((missed + 1))
			case ",$MISSED_ACCS," in
			*",$acc,"*) ;;
			*) MISSED_ACCS=${MISSED_ACCS:+$MISSED_ACCS,}$acc ;;
			esac
		fi
	done
done

# #1130: a stop or a break between the two judgements of a pair leaves the
# other arm's boot in flight: stopped and waited for before anything is said.
if [ -n "$CHILD" ]; then
	# shellcheck disable=SC2086
	kill -TERM $CHILD 2>/dev/null
	# shellcheck disable=SC2086
	wait $CHILD 2>/dev/null
	CHILD=""
fi
# #951: a stopped run says where it stopped, and then what the boots it made
# said, as a whole run does.
[ -z "$STOP" ] || echo "ablate: stopped by SIG$STOP ${STOPPED_AT:-after its last boot, $MADE of $TOTAL}"
echo "ablate: ablated tree caught $caught of $((caught + missed))"
# #986: where there are tries, the counts are of asks, and the try each caught
# ask was caught at is said, with the tries missed on the way.
asks="boot(s)"
if [ "$TRIES" != 1 ]; then
	asks="ask(s)"
	at=""
	[ ${#caught_at[@]} = 0 ] || at="caught at try $(printf '%s\n' "${caught_at[@]}" | paste -sd, - | sed 's/,/, /g'); "
	echo "ablate: each ask up to $TRIES tries until one is caught (Tries:): $at$missed_tries missed tr$([ "$missed_tries" = 1 ] && echo y || echo ies)"
fi
[ $unaskable = 0 ] || echo "ablate: $unaskable ablated $asks not askable, not caught beside a fixed boot without its premise, or NOT ASKED itself (#1010)"
[ $unseen_ablated = 0 ] || echo "ablate: $unseen_ablated ablated $asks not seen whole, neither caught nor missed: the kernel's log lost bytes on the way to the wire, and the Expect may have been among them (#1018)"
[ $unasked_ablated = 0 ] || echo "ablate: $unasked_ablated ablated $asks not askable, a check of their own said NOT ASKED (#1010)"
[ $AB = 1 ] && echo "ablate: fixed tree passed $passed of $((passed + failed + unpremised + unasked_fixed))"
[ $unasked_fixed = 0 ] || echo "ablate: $unasked_fixed fixed boot(s) not askable, a check of theirs said NOT ASKED and no Premise: names the one the ablation stands on (#1010)"
[ $unseen_fixed = 0 ] || echo "ablate: $unseen_fixed fixed boot(s) not seen whole, neither passed nor failed: the kernel's log lost bytes on the way to the wire (#1018)"
[ $unpremised = 0 ] || echo "ablate: the premise was missing in $unpremised of $((passed + failed + unpremised)) fixed boot(s): the ablation could not be asked there (#1010)"
# #1010: --before.  The ablated arm read NOT CAUGHT is booted again over the
# tree the one under test was made from, by this same script: the same boots,
# under the accelerators that missed, with the fixed arm only where this run
# had it (--ab, or a premise, which the run over there reads again).  Its
# worktrees, rows and log are its own, its rows naming that tree; this run's
# worktrees go first.  Its answer is said as one of the two, and it does not
# change this run's status: a catch lost or never had is not caught here.
#
# Over there it boots that tree's own patches of the same names, its
# ablations/ as they were: the question is whether the catch was had before,
# and a union may have made a patch again -- 922-widen-slow-stat, remade by
# #996 around a new include, no longer applies to the epic it came from.  A
# patch that tree does not have is new since, and nothing is asked there.
bnew=()
if [ -n "$BEFORE" ] && [ $missed -gt 0 ] && [ -z "$STOP" ]; then
	cleanup
	bdir="$RUNDIR/before"
	mkdir -p "$bdir"
	git -C "$REPO" archive "$BREV" ablations | tar -x -C "$bdir"
	bpatches=() bchanged=()
	for p in "${PATCHES[@]}"; do
		n=$(basename "$p")
		if [ -e "$bdir/ablations/$n" ]; then
			bpatches+=("$bdir/ablations/$n")
		else
			bnew+=("$n")
		fi
	done
	# Changed since: the bases too, which the run over there takes from
	# its own ablations/ by their Over: lines.
	for p in "${EXPANDED[@]}"; do
		n=$(basename "$p")
		[ ! -e "$bdir/ablations/$n" ] || cmp -s "$p" "$bdir/ablations/$n" || bchanged+=("$n")
	done
fi
if [ ${#bnew[@]} -gt 0 ]; then
	echo "ablate: $missed ablated boot(s) not caught over $SHORT, and $BSHORT has no ${bnew[*]}: new since, nothing to ask there (--before)"
elif [ -n "$BEFORE" ] && [ $missed -gt 0 ] && [ -z "$STOP" ]; then
	bargs=(--base "$BREV" --boots "$BOOTS" --accel "$MISSED_ACCS")
	[ $AB_GIVEN = 0 ] || bargs+=(--ab)
	[ $WHOLE = 0 ] || bargs+=(--whole)
	[ $KEEP = 0 ] || bargs+=(--keep)
	bargs+=("${bpatches[@]}")
	[ $RUN_GIVEN = 0 ] || bargs+=(-- "${RUN[@]}")
	echo "ablate: $missed ablated boot(s) not caught over $SHORT: the ablated arm booted again over $BSHORT, under $MISSED_ACCS, with its own patches${bchanged[*]:+, of which ${bchanged[*]} changed since} (--before)"
	set +e
	waited "$SELF" "${bargs[@]}" > "$RUNDIR/before.out" 2>&1 < /dev/null
	brc=$?
	set -e
	sed 's/^/    /' "$RUNDIR/before.out"
	read -r bcaught basked < <(sed -n 's/^ablate: ablated tree caught \([0-9]*\) of \([0-9]*\)$/\1 \2/p' "$RUNDIR/before.out" | tail -n 1) || true
	bfailed=$(grep -c '^ablate: fixed, .*: FAILED (' "$RUNDIR/before.out") || true
	if [ -n "$STOP" ]; then
		:
	elif [ $brc = 2 ]; then
		echo "ablate: the patches do not apply over $BSHORT, so whether $SHORT lost the catch is not asked (--before)"
	elif [ $brc = 4 ]; then
		# #1018: 4 is a premise missing (#1010) or a boot not seen whole;
		# which, said, and what was caught there all the same.
		why4=""
		grep -q '^ablate: .*premise was missing' "$RUNDIR/before.out" && why4="the premise was missing"
		grep -q '^ablate: .*not seen whole' "$RUNDIR/before.out" &&
			why4="${why4:+$why4, and }a boot was not seen whole, the kernel's log having lost bytes (#1018)"
		echo "ablate: over $BSHORT ${why4:-the run answered 4}: not askable there in full${basked:+, the ablated tree caught $bcaught of $basked} (--before)"
	elif [ -z "${basked:-}" ] || [ "$basked" = 0 ] || { [ $brc != 0 ] && [ $brc != 1 ]; }; then
		echo "ablate: over $BSHORT the run was not made (status $brc), so whether $SHORT lost the catch is not asked (--before)"
	elif [ "$bfailed" != 0 ] && [ "$bcaught" != 0 ]; then
		# #1119: that catch may be of a line that the fixed tree there has too.
		echo "ablate: over $BSHORT the ablated tree caught $bcaught of $basked beside a fixed tree that FAILED: whether $SHORT lost the catch is not told (--before)"
	elif [ "$bcaught" = "$basked" ]; then
		echo "ablate: over $BSHORT the ablated tree caught $bcaught of $basked: the catch was LOST by $SHORT (--before)"
	elif [ "$bcaught" = 0 ]; then
		echo "ablate: over $BSHORT the ablated tree caught 0 of $basked: NOT CAUGHT THERE EITHER, so $SHORT did not lose it (--before)"
	else
		echo "ablate: over $BSHORT the ablated tree caught $bcaught of $basked: caught there in part, so $SHORT alone does not tell (--before)"
	fi
	[ $((failed + bfailed)) = 0 ] ||
		echo "ablate: the fixed tree FAILED in $failed boot(s) over $SHORT and in $bfailed over $BSHORT (--before)"
fi
# And it ends by the signal, its worktrees removed first, with the signals
# that could cut the removal short ignored, as stopped_by() does.
if [ -n "$STOP" ]; then
	trap - EXIT
	trap '' INT TERM HUP
	cleanup
	trap - INT TERM HUP
	kill -s "$STOP" "$$"
fi
[ $missed = 0 ] && [ $failed = 0 ] || exit 1
[ $((unpremised + unseen_ablated + unseen_fixed + unasked_ablated + unasked_fixed)) = 0 ] || exit 4
exit 0
