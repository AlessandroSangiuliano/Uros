#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# ci/job.sh -- one job of the campaign on the epic (#653): the toolchain, the
# x86-64 build from the preset with no warning, then the merge test round after
# round, one CSV row per boot; and in the first job, before the boots, both
# kernels built with the trap phase profile on (#622).  Or, with --ablate, an A/B of fixes taken out in
# place of the merge test (#656).
#
# Why.  The short A/B and the merge test run on a batch of branches save hours
# of machine time, and they also find fewer rare races by chance: #651, #519
# and #644 came out of rounds that were looking for something else.  So the
# boots saved are spent here, on GitHub's runners, inside an Arch Linux
# container, because the tree is built with GCC 16 and booted with Arch's qemu
# and the runners' Ubuntu has neither.  Every verdict is a line printed by
# merge-test-x86_64.sh and the entries are its own list, read out of it: a
# second copy of either would be a second half free to disagree with the first.
#
# A defect some runners show and the home machines do not -- #603's, on the AMD
# EPYC 9V45 under KVM -- can only be taken out and put back where it shows, and
# that is what --ablate is for: scripts/ablate.sh --ab on this tree, with the
# patches of ablations/ named, the fixed tree and the tree with the fixes taken
# out booted one after the other, the same build checks before them.
#
# And --sweep runs the patches of ablations/ once each, every one in an
# ablate.sh run of its own with the ablated arm alone (#643): what a merge that
# moved the code under them asks of every patch -- whether it still applies,
# builds, and is caught.  The jobs of a campaign share the list out with
# --share.
#
# Usage:
#   scripts/ci/job.sh [--entries "N ..."] [--rounds R] [--smp "N ..."] [--stop-at T]
#                     [--accel L] [--out DIR] [--no-install] [--dry-run]
#   scripts/ci/job.sh --ablate "P ..." [--boots N] [--stop-at T] [--accel L]
#                     [--out DIR] [--no-install] [--dry-run]
#   scripts/ci/job.sh --sweep all|"P ..." [--share J/N] [--stop-at T] [--accel L]
#                     [--out DIR] [--no-install] [--dry-run]
#   scripts/ci/job.sh --packages arch|ubuntu
#
#   --entries "N ..."  only these merge-test entries (default: its whole list)
#   --rounds R         merge-test rounds, one after the other (default 1)
#   --smp "N ..."      each round runs the merge test once at each of these
#                      processor counts, -s N, one after the other; an entry
#                      that names its own count keeps it (default: one run at
#                      the merge test's own count, four).  At one processor
#                      lines can be one boot (#776), so a round is counted
#                      from merge-test-x86_64.sh -C at each count (#1030)
#   --stop-at T        stop at T, in seconds since the epoch: the merge test or
#                      ablate.sh is sent SIGTERM, stops the boot it is running
#                      and says so, and the job writes its record, where it
#                      stopped included (#951).  The workflow gives the time
#                      its step's limit leaves room for.  A SIGTERM sent to
#                      the job does the same, at once: a cancelled run's
#   --ablate "P ..."   an A/B instead of the merge test, with these patches of
#                      ablations/, named without the directory or ".patch"
#   --boots N          with --ablate, boots per arm and accelerator (default 1)
#   --sweep all|"P ..."  each of these patches once instead of the merge test,
#                      the ablated arm alone; all is every ablation of
#                      ablations/ with an Expect: line, the ones a test catches
#   --share J/N        with --sweep, only the J-th of every N patches: the
#                      share of job J of N (default 1/1)
#   --accel L          tcg, kvm or tcg,kvm (default: tcg, and kvm as well when
#                      /dev/kvm can be opened; with --sweep, tcg, and a
#                      patch's own Accel: line where it has one)
#   --out DIR          rows, logs and the job's record (default ./ci-out)
#   --no-install       use the tools already here, outside a container
#   --dry-run          print the plan; install, build and boot nothing
#   --packages D       print, on one line, the packages the job needs by their
#                      names in D, arch or ubuntu, and do nothing else (#960)
#
# The tree is the one this script is in.  GITHUB_RUN_ID and JOB_INDEX name the
# run and the job in every row, GITHUB_RUN_ATTEMPT which attempt of that run it
# is, which job.txt says (#975), CAMPAIGN_KIND what started the run -- nightly,
# push or workflow_dispatch, which campaign.yml passes and job.txt says
# (#961) -- and UROS_BUILD_DIR is honoured as by the harness.  OUT/boots.csv
# gets one row per boot, its times in UTC; the logs of every WRONG boot are
# copied to OUT/failed/rN/, and those of a boot stopped -- at the time limit, or
# by a SIGTERM from outside -- to OUT/stopped/rN/; OUT/job.txt says what the job
# ran on and with which tools, how many boots it planned, and how it ended.
# With --ablate, OUT/ablate.csv gets the rows instead, one per boot of either
# arm, and every boot's log stays in OUT/ablate/, where ablate.sh works, and a
# Script:'s files beside it; with --sweep the same, one row per patch's boot,
# and what ablate.sh said of each patch in OUT/sweep/NAME.out.
# The first job of a merge test keeps the profile builds' logs in
# OUT/profile-builds/.
#
# Exit status: 0 every boot as it should be -- with --ablate, every ablated boot
# caught and every fixed boot passed; with --sweep, every patch caught · 1 at
# least one boot WRONG, not caught or failed · 2 the command line is wrong, or a
# patch does not apply -- with the merge test, any patch of ablations/ -- a
# boot of the fixed tree matched a patch's Expect (#1094), a self-test's
# string says a failure in words of its own (#839) or a summary says no WRONG
# when fewer arms passed than were asked (#1106), or, in the
# merge test's first job, a kernel with the profile on did not build without a
# warning · 3 the job could not boot, or could not read its boots, or
# scripts/self-test-words.py could not answer: the packages, the configure or
# the build failed, the build had a warning, a round or the A/B did not report
# every boot it was meant to, the job was stopped, at --stop-at's time or by a
# SIGTERM, a boot's log was not where the merge test puts it, or a boot's row
# had a comma inside a field and was not written.
set -u
# The container has no locale but C, and a run outside it reads the same words:
# under another locale the compilers translate the very `warning:' the build's
# count greps for.
export LC_ALL=C

REPO=$(cd "$(dirname "$0")/../.." && pwd)
MT=$REPO/scripts/merge-test-x86_64.sh
PRESET=$REPO/uros/cmake/presets/x86_64.cmake
HEADER=date,time,run_id,job,round,tree,cpu_model,mhz,accel,entry,smp,opt,verdict,log
AB_HEADER=date,time,run_id,job,tree,cpu_model,mhz,patches,arm,boot,accel,run,harness_status,verdict,log
RUN_ID=${GITHUB_RUN_ID:-local}
ATTEMPT=${GITHUB_RUN_ATTEMPT:-}
JOB=${JOB_INDEX:-0}
KIND=${CAMPAIGN_KIND:-}

# What the build and the boots call that the image may not have.  gcc,
# binutils, cmake and ninja build; make builds musl, whose own build it is
# (#414); bison and flex make migcom; python runs the
# build's own checks and xfile-verify.py; git names the tree; grub, e2fsprogs
# and util-linux are make-disk-x86_64.sh's grub-mkimage, mke2fs, debugfs and
# sfdisk; iproute2 is merge-test's look at port 1234, gdb walks the threads of
# a run cut short with the stub on, and lib32-glibc and lib32-gcc-libs let the
# host tests build for -m32 as well.  No psmisc: it was there for
# run-x86_64.sh's killall, and the harness kills nothing by name since #618.
#
# #960: each by its name in Arch Linux, which this script installs in the
# container, and in Ubuntu, which campaign.yml installs on the runner for its
# `ubuntu' mode, as --packages prints them: one row a tool, so that neither
# list can gain or lose one the other has.  campaign.yml had a list of its own,
# with nothing for lib32-glibc and lib32-gcc-libs: past fwrite_hook.c, the
# Ubuntu jobs of 18/11 would have stopped on the -m32 host tests.  In Ubuntu
# both come with gcc-multilib.  BUILD.md asks for the same lists.
#
# 🔴 #960: and sfdisk is util-linux's in Arch and fdisk's in Ubuntu, where
# util-linux holds none.  GitHub's runner image has fdisk installed, so its
# jobs never missed it; an Ubuntu installed from the list did, and stopped at
# make-disk-x86_64.sh's "sfdisk not found" (20/11, in a chroot of 26.04.1).
#
# #987: and what the scripts a Script: line runs ask for beside those.
# grub-mkrescue makes its image with xorriso, libisoburn's in Arch, and the
# image's EFI partition with mformat, mtools': boot-log-disk-x86_64.sh and
# ddb-common.sh, through the build's uros_iso, need it, and three ablations
# were not run in any sweep.  diffutils is cmp and diff, which ablate.sh and
# harness-lifecycle-check.sh call: Arch's container holds neither.
PACKAGE_TABLE='
gcc		gcc
binutils	binutils
cmake		cmake
ninja		ninja-build
make		make
bison		bison
flex		flex
python		python3
git		git
qemu-system-x86	qemu-system-x86
grub		grub-common,grub-pc-bin
e2fsprogs	e2fsprogs
util-linux	util-linux,fdisk
iproute2	iproute2
gdb		gdb
lib32-glibc	gcc-multilib
lib32-gcc-libs	gcc-multilib
diffutils	diffutils
libisoburn	xorriso
mtools		mtools
'
# One column of the table, arch or ubuntu, on one line, each name once and in
# the table's order.  A row that is not two names fails it, rather than
# dropping a tool from both lists unsaid.
packages() {	# arch|ubuntu
	local col
	case "$1" in
	arch)	col=1 ;;
	ubuntu)	col=2 ;;
	*)	return 2 ;;
	esac
	awk -v c=$col '
		NF == 0 { next }
		NF != 2 { bad = 1; exit }
		{ n = split($c, p, ","); for (i = 1; i <= n; i++) if (!seen[p[i]]++) out = out (out == "" ? "" : " ") p[i] }
		END { if (bad || out == "") exit 1; print out }' <<< "$PACKAGE_TABLE"
}

# #951: once job.txt is begun, a job that ends here says why in it as well, in
# a "failed:" line: the job's summary on GitHub is that file, and without the
# line pull-results.sh took a job whose build had failed -- the Ubuntu jobs of
# 18/11 -- for one cut off before it could write its summary.  Its files are
# named there as the artifact holds them, under OUT.  Before job.txt is begun
# there is no file of this job's to write in, and OUT may hold an older job's.
JOBTXT=""
die() {
	echo "job: $2" >&2
	[ -z "$JOBTXT" ] || echo "failed:   ${2//"$OUT/"/}" >> "$JOBTXT"
	exit "$1"
}

ARCH_PACKAGES=$(packages arch) || die 2 "the package table has a row that is not two names, an Arch Linux one and an Ubuntu one"
read -r -a PACKAGES <<< "$ARCH_PACKAGES"

# A time in seconds since the epoch, as job.txt says it (#951).
when() {
	date -u -d "@$1" '+%F %T UTC'
}

ENTRIES=""
ROUNDS=1
SMPS=""
ROUNDS_SET=0
ABLATE=""
BOOTS=1
BOOTS_SET=0
SWEEP=""
SHARE=1/1
SHARE_SET=0
ACCEL=auto
OUT=ci-out
INSTALL=1
DRY=0
STOP_AT=""
while [ $# -gt 0 ]; do
	case "$1" in
	--entries|--rounds|--smp|--accel|--out|--ablate|--boots|--sweep|--share|--stop-at)
		[ $# -ge 2 ] || die 2 "$1 needs a value"
		case "$1" in
		--entries)	ENTRIES=$2 ;;
		--rounds)	ROUNDS=$2; ROUNDS_SET=1 ;;
		--smp)		SMPS=$2 ;;
		--stop-at)	STOP_AT=$2 ;;
		--ablate)	ABLATE=$2 ;;
		--boots)	BOOTS=$2; BOOTS_SET=1 ;;
		--sweep)	SWEEP=$2 ;;
		--share)	SHARE=$2; SHARE_SET=1 ;;
		--accel)	ACCEL=$2 ;;
		--out)		OUT=$2 ;;
		esac
		shift 2 ;;
	--no-install)	INSTALL=0; shift ;;
	--dry-run)	DRY=1; shift ;;
	--packages)
		[ $# -ge 2 ] || die 2 "$1 needs a value"
		case "$2" in
		arch|ubuntu)	packages "$2" || die 2 "the package table has a row that is not two names" ;;
		*)		die 2 "--packages takes arch or ubuntu, not '$2'" ;;
		esac
		exit 0 ;;
	-h|--help)	sed -n '/^# Usage:/,/^# it\.$/p' "$0"; exit 0 ;;
	*)		die 2 "unknown argument '$1' (--help says what it takes)" ;;
	esac
done

case "$ROUNDS" in
''|*[!0-9]*|0)	die 2 "--rounds takes a number of rounds, not '$ROUNDS'" ;;
esac
# #951: a time, for the rounds, the A/B or the sweep alike.
case "$STOP_AT" in
*[!0-9]*)	die 2 "--stop-at takes a time in seconds since the epoch, not '$STOP_AT'" ;;
esac
read -r -a WANT <<< "$(tr ',\n\t' '   ' <<< "$ENTRIES")"
for e in "${WANT[@]}"; do
	case "$e" in
	*[!0-9]*)	die 2 "--entries takes entry numbers, not '$e'" ;;
	esac
done
ENTRIES="${WANT[*]}"
# #1030: the processor counts of the merge test's runs, each a number of its own.
read -r -a SMP_LIST <<< "$(tr ',\n\t' '   ' <<< "$SMPS")"
for n in "${SMP_LIST[@]}"; do
	case "$n" in
	''|0*|*[!0-9]*)	die 2 "--smp takes processor counts, not '$n'" ;;
	esac
done
[ ${#SMP_LIST[@]} = 0 ] || [ -z "$ABLATE$SWEEP" ] ||
	die 2 "--smp chooses the merge test's processor counts, and --ablate and --sweep boot what each patch's Run: line says: leave --smp out"
# The patches of an A/B, by name, out of this tree's ablations/ and nowhere
# else: the name comes from a workflow input, and a path would reach outside.
PATCHES=()
if [ -n "$ABLATE" ]; then
	[ $ROUNDS_SET = 0 ] && [ -z "$ENTRIES" ] ||
		die 2 "--entries and --rounds choose the merge test's boots, and --ablate boots what its patches' Run: line says: give one or the other"
	case "$BOOTS" in
	''|*[!0-9]*|0)	die 2 "--boots takes a number of boots, not '$BOOTS'" ;;
	esac
	read -r -a NAMES <<< "$(tr ',\n\t' '   ' <<< "$ABLATE")"
	for n in "${NAMES[@]}"; do
		case "$n" in
		.*|*[!A-Za-z0-9._-]*)	die 2 "--ablate takes the names of patches in ablations/, not '$n'" ;;
		esac
		n=${n%.patch}
		[ -f "$REPO/ablations/$n.patch" ] || die 2 "this tree has no ablations/$n.patch"
		PATCHES+=("$REPO/ablations/$n.patch")
	done
	[ ${#PATCHES[@]} -gt 0 ] || die 2 "--ablate names no patch"
elif [ $BOOTS_SET = 1 ]; then
	die 2 "--boots counts the boots of an A/B, and goes with --ablate"
fi
# The patches of a sweep, by name as an A/B's are, or every ablation a test can
# catch -- a Measure: line names a number for a person to read, and a widen
# catches nothing alone -- and of those the J-th of every N, so that the jobs
# of a campaign split one list without any of them being told the others'.
# #975: and `all' leaves out a patch judged on a machine's metal (Machine:),
# which ablate.sh refuses under QEMU: taken, it stopped every sweep at its
# plan.  The plan says how many it left out, and which.  Named by hand, such a
# patch is still asked of ablate.sh, and refused with its line.
# #986: and one asked only on a host of its own (Host: amd, Host: slow), which
# ablate.sh refuses elsewhere: the plan is made on the machine that dispatches
# the campaign, not on the runner the job lands on, and a runner held at 1.6
# GHz is none of GitHub's, nor one that is no guest itself (Host: physical,
# #1184).  Its A/B is ours, on a host that is one.
# #975: and one whose Run: line is written for a person, the i386 ones', whose
# boots no script here makes: ablate.sh refuses the line.
# #975: a job has its step's time and no more, and a patch, its builds most of
# it, took 1.8 to 3.2 minutes of one in the sweeps of 29/11 to 20/12.  With 95
# patches a job none was cut by its limit, with 108 one, with 114 three, and
# their last patches went unasked.  So the plan says how many jobs the patches
# ask for, SWEEP_PER_JOB each at the most, and campaign.yml gives a sweep as many
# when it was dispatched with fewer: the patches grow, and its cron does not.
SWEEP_PER_JOB=${UROS_SWEEP_PER_JOB:-90}
SWEPT=()
METAL=()
HOSTED=()
BYHAND=()
if [ -n "$SWEEP" ]; then
	[ -z "$ABLATE" ] || die 2 "--ablate is one A/B and --sweep every patch once: give one or the other"
	[ $ROUNDS_SET = 0 ] && [ -z "$ENTRIES" ] ||
		die 2 "--entries and --rounds choose the merge test's boots, and --sweep boots what each patch's Run: line says: give one or the other"
	[ $BOOTS_SET = 0 ] || die 2 "--sweep boots each patch once: --boots goes with --ablate"
	case "$SHARE" in
	*/*)	;;
	*)	die 2 "--share takes J/N, two numbers from 1, not '$SHARE'" ;;
	esac
	SJ=${SHARE%%/*}
	SN=${SHARE#*/}
	case "$SJ/$SN" in
	[1-9]*/[1-9]*)	;;
	*)		die 2 "--share takes J/N, two numbers from 1, not '$SHARE'" ;;
	esac
	case "$SJ$SN" in
	*[!0-9]*)	die 2 "--share takes J/N, two numbers from 1, not '$SHARE'" ;;
	esac
	[ "$SJ" -le "$SN" ] || die 2 "--share $SHARE: there is no job $SJ of $SN"
	NAMES=()
	if [ "$SWEEP" = all ]; then
		# Every header read by one awk: a sed and five greps a patch took nine
		# of the seconds of the plan of 24/12 on victus (#1191).
		while read -r what n; do
			case $what in
			metal)	METAL+=("$n") ;;
			hosted)	HOSTED+=("$n") ;;
			byhand)	BYHAND+=("$n") ;;
			asked)	NAMES+=("$n") ;;
			esac
		done < <(LC_ALL=C awk '
			function said() {
				if (kind && expect)
					print machine ? "metal" : host ? "hosted" : person && !script ? "byhand" : "asked", name
			}
			FNR == 1 {
				said()
				name = FILENAME
				sub(/.*\//, "", name)
				sub(/\.patch$/, "", name)
				body = kind = expect = machine = host = person = script = 0
			}
			/^diff --git / { body = 1 }
			body { next }
			/^Kind:[[:space:]]*ablation$/ { kind = 1 }
			/^Expect:/ { expect = 1 }
			/^Machine:/ { machine = 1 }
			/^Host:/ { host = 1 }
			/^Run:[[:space:]]*[^-[:space:]]/ { person = 1 }
			/^(Script|Screen):/ { script = 1 }
			END { said() }' "$REPO"/ablations/*.patch)
	else
		read -r -a NAMES <<< "$(tr ',\n\t' '   ' <<< "$SWEEP")"
	fi
	[ ${#NAMES[@]} -gt 0 ] || die 2 "--sweep names no patch"
	i=0
	for n in "${NAMES[@]}"; do
		case "$n" in
		.*|*[!A-Za-z0-9._-]*)	die 2 "--sweep takes all or the names of patches in ablations/, not '$n'" ;;
		esac
		n=${n%.patch}
		[ -f "$REPO/ablations/$n.patch" ] || die 2 "this tree has no ablations/$n.patch"
		[ $((i % SN + 1)) = "$SJ" ] && SWEPT+=("$REPO/ablations/$n.patch")
		i=$((i + 1))
	done
	[ ${#SWEPT[@]} -gt 0 ] ||
		die 2 "--share $SHARE leaves this job none of the ${#NAMES[@]} patches: fewer jobs than $SN"
	[ "$ACCEL" = auto ] && ACCEL=tcg
elif [ $SHARE_SET = 1 ]; then
	die 2 "--share splits a sweep, and goes with --sweep"
fi
case "$OUT" in
/*)	;;
*)	OUT=$PWD/$OUT ;;
esac
OUT=${OUT%/}
CSV=$OUT/boots.csv
[ -z "$ABLATE$SWEEP" ] || CSV=$OUT/ablate.csv

# The merge test's own list, one boot per line and accelerator.  Empty means its
# ENTRIES block changed shape under this reader, which is a refusal and not a
# plan with nothing in it.  An A/B boots what its patches say instead.
if [ -z "$ABLATE$SWEEP" ]; then
	LIST=$(sed -n '/^ENTRIES="$/,/^"$/{/^[0-9]/p}' "$MT")
	[ -n "$LIST" ] || die 3 "read no entries out of $MT: its ENTRIES block has changed shape, and this script reads it"
	# #755: and its lists agree with grub.cfg -- each entry run or said not
	# run -- asked of the merge test itself, in the plan's dry run too, so a
	# campaign that would leave an entry out stops before it builds.
	"$MT" -L >&2 || die 3 "$MT -L: its lists and grub.cfg do not agree, see above"
	PLAN=$LIST
	if [ -n "$ENTRIES" ]; then
		for e in "${WANT[@]}"; do
			awk -v e="$e" '$1 == e { f = 1 } END { exit !f }' <<< "$LIST" ||
				die 2 "entry $e is not in the merge test's list; merge-test-x86_64.sh says why the entries it leaves out are not run"
		done
		PLAN=$(awk -v want=" $ENTRIES " 'index(want, " " $1 " ")' <<< "$LIST")
	fi
	NLINES=$(wc -l <<< "$PLAN")
fi

# Opened and not only looked at: as root, test -w says yes to a node the
# container's device list refuses, and a qemu that cannot open it turns every
# KVM boot into a refusal to start.
if [ -c /dev/kvm ] && ( exec 3<>/dev/kvm ) 2>/dev/null; then
	KVM="can be opened"
else
	KVM="cannot be opened"
fi
AUTO=0
if [ "$ACCEL" = auto ]; then
	AUTO=1
	ACCEL=tcg
	[ "$KVM" = "can be opened" ] && ACCEL=tcg,kvm
fi
read -r -a A <<< "${ACCEL//,/ }"
HAS_TCG=0
HAS_KVM=0
for a in "${A[@]}"; do
	case "$a" in
	tcg)	HAS_TCG=1 ;;
	kvm)	HAS_KVM=1 ;;
	*)	die 2 "--accel takes tcg and kvm, not '$a'" ;;
	esac
done
case $HAS_TCG$HAS_KVM in
10)	MT_ACC=tcg; ACCS=tcg ;;
01)	MT_ACC=kvm; ACCS=kvm ;;
11)	MT_ACC=both; ACCS="tcg kvm" ;;
*)	die 2 "--accel names no accelerator" ;;
esac
ACCS_SAID=$ACCS
[ $HAS_KVM = 0 ] || [ "$KVM" = "can be opened" ] ||
	die 3 "kvm was asked for and /dev/kvm cannot be opened here"
# A round at the merge test's own count is its lines times the accelerators:
# its -L asks that each line has a boot of its own there.  At a count of
# --smp's the merge test says how many boots it plans (#1030).
declare -A SMP_BOOTS=()
if [ -z "$ABLATE$SWEEP" ]; then
	if [ ${#SMP_LIST[@]} = 0 ]; then
		PER_ROUND=$((NLINES * (HAS_TCG + HAS_KVM)))
	else
		PER_ROUND=0
		for n in "${SMP_LIST[@]}"; do
			c=$("$MT" -C -s "$n" ${ENTRIES:+-e "$ENTRIES"} | sed -n 's/^merge-test: plan: \([0-9][0-9]*\) boots an accelerator at -smp .*/\1/p')
			[ -n "$c" ] || die 3 "$MT -C -s $n did not say how many boots a run makes at -smp $n"
			SMP_BOOTS[$n]=$((c * (HAS_TCG + HAS_KVM)))
			PER_ROUND=$((PER_ROUND + SMP_BOOTS[$n]))
		done
	fi
fi

# The packages before anything reads the tree: git is one of them, and the
# archlinux image has none -- #653's first run stopped on that very line.  The
# keyring first: an image older than the key a package was signed with refuses
# the package, and the archlinux image is rebuilt only now and then.  A dry run
# installs nothing and writes nothing.
if [ $DRY = 0 ]; then
	[ -e "$CSV" ] && die 2 "$CSV already holds a job's rows: give another --out"
	mkdir -p "$OUT" || die 3 "cannot create $OUT"
	if [ $INSTALL = 1 ]; then
		[ "$(id -u)" = 0 ] || die 3 "installing needs root: run this in the container, or with --no-install"
		echo "job: installing the packages ($OUT/install.log)"
		# The x86-64 build also builds host tests for -m32 (pci_bar_test_m32,
		# both ABIs on purpose), so it needs 32-bit glibc and libgcc: they come
		# from [multilib], which the archlinux image leaves commented out.
		sed -i '/^#\[multilib\]$/{s/^#//;n;s/^#//}' /etc/pacman.conf
		if ! { pacman -Sy --noconfirm --needed archlinux-keyring &&
		       pacman -Su --noconfirm --needed "${PACKAGES[@]}"; } > "$OUT/install.log" 2>&1; then
			tail -n 30 "$OUT/install.log"
			die 3 "pacman failed: $OUT/install.log"
		fi
	fi
fi

# The checkout belongs to the runner's user and the container runs as root, and
# git will not read a repository somebody else owns unless it is named safe.
if ! git -C "$REPO" rev-parse -q --verify HEAD >/dev/null 2>&1 &&
   [ "$(stat -c %u "$REPO")" != "$(id -u)" ]; then
	git config --global --add safe.directory "$REPO"
fi
TREE=$(git -C "$REPO" rev-parse --short=8 HEAD 2>/dev/null) ||
	die 3 "git cannot read the checkout at $REPO"
git -C "$REPO" diff --quiet HEAD -- 2>/dev/null || TREE=$TREE-dirty
# Commas would split the column; a model name has none, but nothing promises.
CPU=$(sed -n 's/^model name[[:space:]]*: *//p' /proc/cpuinfo | head -n 1 | tr ',' ' ')
CPU=${CPU:-?}
NPROC=$(nproc)
BUILD=${UROS_BUILD_DIR:-$REPO/uros/build-x86_64}
export UROS_BUILD_DIR=$BUILD

# #986: the boots a plan of ablate.sh counts, as "LEAST MOST": "N in all", or
# "N to M in all" for a patch with Tries:, whose asks boot until one is caught,
# so that a run of it reports any number of boots between the two.
plan_boots() {	# PLAN
	sed -n -e 's/^ablate: plan: .*, \([0-9][0-9]*\) in all$/\1 \1/p' \
		-e 's/^ablate: plan: .*, \([0-9][0-9]*\) to \([0-9][0-9]*\) in all$/\1 \2/p' <<< "$1" | head -n 1
}
boots_said() {	# LEAST MOST
	if [ "$1" = "$2" ]; then echo "$1"; else echo "$1 to $2"; fi
}
in_plan() {	# N LEAST MOST
	[ "$1" -ge "$2" ] && [ "$1" -le "$3" ]
}

# What an A/B will build and boot, said by ablate.sh itself and refused here if
# it would refuse it, before anything is built: on twenty runners, a patch that
# no longer applies is twenty builds for nothing.  Its scratch index goes.
if [ -n "$ABLATE" ]; then
	scratch=$(mktemp -d) || die 3 "cannot create a scratch directory"
	AB_PLAN=$(UROS_ABLATE_DIR=$scratch "$REPO/scripts/ablate.sh" --plan --ab \
		--boots "$BOOTS" --accel "$ACCEL" "${PATCHES[@]}" 2>&1)
	rc=$?
	rm -rf "$scratch"
	if [ $rc != 0 ]; then
		printf '%s\n' "$AB_PLAN" >&2
		[ $rc = 2 ] && die 2 "ablate.sh refuses this A/B"
		die 3 "ablate.sh could not plan this A/B (status $rc)"
	fi
	# What ablate.sh plans, which a patch's Accel: line can narrow to one
	# accelerator (#659); the arithmetic only where the plan does not say.
	AB_WANT=$(plan_boots "$AB_PLAN")
	[ -n "$AB_WANT" ] || AB_WANT="$((BOOTS * (HAS_TCG + HAS_KVM) * 2)) $((BOOTS * (HAS_TCG + HAS_KVM) * 2))"
fi
# Each patch of a sweep planned by ablate.sh in the same way, every refusal said
# before anything is built, and the boots each plan counts kept: they are what
# that patch's rows must come to.
declare -A SW_BOOTS
SW_WANT=0
SW_LEAST=0
SW_PLAN=()
# The accelerators a patch of the sweep boots under: its own Accel: line where
# it has one, since a patch that shows something only under KVM would
# otherwise be refused by a sweep under TCG (593-no-countdown), and the
# sweep's elsewhere.
sweep_accel() {	# patch
	local a
	a=$(sed -n -e '/^diff --git /q' -e 's/^Accel:[[:space:]]*//p' "$1" | head -n 1)
	echo "${a:-$ACCEL}"
}
if [ -n "$SWEEP" ]; then
	scratch=$(mktemp -d) || die 3 "cannot create a scratch directory"
	refused=0
	# #1191: a part of them on each processor, each plan, its status and what
	# is said of it in files named for the patch's place, read below in the
	# sweep's order.  One after another, the 1129 of 24/12 took two minutes of
	# a GitHub runner, at each merge test's start.  A signal ends the parts
	# with this script.
	trap 'kill $(jobs -p) 2>/dev/null; wait; rm -rf "$scratch"' EXIT
	trap 'exit 143' TERM
	trap 'exit 130' INT
	for ((w = 0; w < NPROC; w++)); do
		(
			plan=
			trap '[ -z "$plan" ] || kill "$plan" 2>/dev/null; wait; exit 143' TERM
			for ((k = w; k < ${#SWEPT[@]}; k += NPROC)); do
				p=${SWEPT[k]}
				acc=$(sweep_accel "$p")
				UROS_ABLATE_DIR=$scratch "$REPO/scripts/ablate.sh" --plan --boots 1 \
					--accel "$acc" "$p" > "$scratch/$k.plan" 2>&1 &
				plan=$!
				wait "$plan"
				echo $? > "$scratch/$k.rc"
				n=$(plan_boots "$(cat "$scratch/$k.plan")")
				echo "$n" > "$scratch/$k.boots"
				[ -z "$n" ] || echo "${p##*/}: $(sed -n 's/^ablate: plan: \(.*\) is given: /\1 /p' "$scratch/$k.plan"), $(boots_said $n) boot(s) under $acc" > "$scratch/$k.said"
			done
		) &
	done
	wait
	at=0
	for p in "${SWEPT[@]}"; do
		f=$scratch/$at
		at=$((at + 1))
		read -r rc < "$f.rc"
		if [ "$rc" != 0 ]; then
			sed "s|^|${p##*/}: |" "$f.plan" >&2
			if [ "$rc" != 2 ]; then
				rm -rf "$scratch"
				die 3 "ablate.sh could not plan ${p##*/} (status $rc)"
			fi
			refused=$((refused + 1))
			continue
		fi
		read -r k < "$f.boots"
		if [ -z "$k" ]; then
			rm -rf "$scratch"
			die 3 "ablate.sh's plan of ${p##*/} does not say how many boots it makes"
		fi
		SW_BOOTS[$p]=$k
		read -r kleast kmost <<< "$k"
		SW_LEAST=$((SW_LEAST + kleast))
		SW_WANT=$((SW_WANT + kmost))
		SW_PLAN+=("$(< "$f.said")")
	done
	rm -rf "$scratch"
	trap - EXIT TERM INT
	[ $refused = 0 ] || die 2 "ablate.sh refuses $refused of the ${#SWEPT[@]} patches of this sweep"
	# #975: what its patches boot under, for job.txt, which said "tcg" of a
	# sweep that made 173 of its boots under KVM.
	declare -A SW_ACCS=()
	for p in "${SWEPT[@]}"; do
		acc=$(sweep_accel "$p")
		SW_ACCS[$acc]=$((${SW_ACCS[$acc]:-0} + 1))
	done
	ACCS_SAID=""
	for acc in $(printf '%s\n' "${!SW_ACCS[@]}" | sort); do
		ACCS_SAID="${ACCS_SAID:+$ACCS_SAID; }$acc of ${SW_ACCS[$acc]} patch(es)"
	done
fi

echo "job: tree $TREE, run $RUN_ID, job $JOB; here: $CPU, $NPROC processors, /dev/kvm $KVM"
if [ $INSTALL = 1 ]; then
	echo "job: install: pacman -Sy archlinux-keyring, then pacman -Su --needed ${PACKAGES[*]}"
else
	echo "job: install: nothing (--no-install)"
fi
echo "job: configure: cmake -G Ninja -C $PRESET -S $REPO/uros -B $BUILD"
echo "job: build: ninja -C $BUILD, refused on any 'warning:' line"
# The plan of a job started elsewhere, as the workflow's is, was made on a
# machine whose /dev/kvm may not be that job's.
[ $AUTO = 0 ] || echo "job: accelerators: tcg, and kvm wherever /dev/kvm can be opened; here it $KVM"
if [ -n "$ABLATE" ]; then
	echo "job: an A/B instead of the merge test: scripts/ablate.sh --ab --boots $BOOTS --accel $ACCEL ${PATCHES[*]##*/}"
	sed 's/^/job:   /' <<< "$AB_PLAN"
	echo "job: rows: $CSV; every boot's log: $OUT/ablate/runs/"
elif [ -n "$SWEEP" ]; then
	echo "job: a sweep instead of the merge test: ${#SWEPT[@]} of the ${#NAMES[@]} patches (share $SHARE), each once in an ablate.sh run of its own, the ablated arm alone, $(boots_said $SW_LEAST $SW_WANT) boots under $ACCS but where a patch's Accel: line says otherwise:"
	printf 'job:   %s\n' "${SW_PLAN[@]}"
	echo "job: ${#NAMES[@]} patches ask for $(((${#NAMES[@]} + SWEEP_PER_JOB - 1) / SWEEP_PER_JOB)) job(s), $SWEEP_PER_JOB each at the most (#975)"
	[ ${#METAL[@]} = 0 ] ||
		echo "job: ${#METAL[@]} patch(es) left out of all, as judged on a machine's metal (their Machine:), which ablate.sh refuses under QEMU: ${METAL[*]}"
	[ ${#HOSTED[@]} = 0 ] ||
		echo "job: ${#HOSTED[@]} patch(es) left out of all, as asked only on a host of their own (their Host:), which ablate.sh refuses on any other: ${HOSTED[*]}"
	[ ${#BYHAND[@]} = 0 ] ||
		echo "job: ${#BYHAND[@]} patch(es) left out of all, as run by hand, the i386 ones (their Run:, written for a person), which ablate.sh refuses: ${BYHAND[*]}"
	echo "job: rows: $CSV; every boot's log: $OUT/ablate/runs/; what ablate.sh said of each patch: $OUT/sweep/"
else
	if [ ${#SMP_LIST[@]} = 0 ]; then
		echo "job: $ROUNDS round(s) of $MT -a $MT_ACC -o $OUT/logs/rN${ENTRIES:+ -e \"$ENTRIES\"}"
		echo "job: $PER_ROUND boots a round ($NLINES of the merge test's lines x $ACCS), $((PER_ROUND * ROUNDS)) in all, each at the merge test's -smp unless it names one:"
	else
		# #1030: a run of the merge test at each count, one after the other.
		echo "job: $ROUNDS round(s), each $MT -a $MT_ACC -s N -o $OUT/logs/rN${ENTRIES:+ -e \"$ENTRIES\"} at -s ${SMP_LIST[*]}, one after the other, the count in each boot's log name"
		for n in "${SMP_LIST[@]}"; do
			echo "job:   at -s $n: ${SMP_BOOTS[$n]} boots ($((SMP_BOOTS[$n] / (HAS_TCG + HAS_KVM))) of the merge test's lines' boots x $ACCS, as its -C says)"
		done
		echo "job: $PER_ROUND boots a round, $((PER_ROUND * ROUNDS)) in all, each at the run's -s unless its line names a count:"
	fi
	while read -r e v opt cpus; do
		[ "$opt" = - ] && opt=""
		echo "job:   entry $e${opt:+ (${opt//_/ })}${cpus:+ -smp $cpus}, judged by '$v'"
	done <<< "$PLAN"
	echo "job: rows: $CSV; logs of WRONG boots: $OUT/failed/"
	echo "job: and every patch of ablations/ asked whether it still applies to the tree (scripts/ablate.sh --check)"
	echo "job: and every self-test's string asked whether it says a failure in the words run-x86_64.sh reads, and every summary whether it says WRONG when an arm asked did not pass (scripts/self-test-words.py)"
	echo "job: and every program a bundle starts asked whether it is a server, a test a session tool judges, or a test with a must_report pair (scripts/bundle-pairs.py)"
fi
[ -z "$STOP_AT" ] ||
	echo "job: it stops at $(when "$STOP_AT") (--stop-at $STOP_AT), or when it is sent SIGTERM: the merge test or ablate.sh is sent SIGTERM, and the boot it is running is said to be stopped"
if [ $DRY = 1 ]; then
	echo "job: dry run: nothing installed, built or booted"
	exit 0
fi

# ------------------------------------------------------------------ stopping
#
# #951: the job stops itself, at --stop-at's time or when it is sent SIGTERM.
# GitHub's own limit stops only the step's shell: the container, and this
# script in it, went on booting while the artifact was uploaded, and the job's
# summary was never written.  So the workflow gives the job a time, five
# minutes before the step's limit, and passes on to the container the signal
# the runner sends the step's shell when a run is cancelled; either way the job
# stops what it is doing and writes its record, where it stopped included.
#
# TERMINATED says a SIGTERM came, and CHILD is the job under way -- a build
# step, the merge test, ablate.sh -- to which the trap passes it on.  GRACE is
# how long the merge test or ablate.sh has to end once sent SIGTERM: a boot
# stops in seconds, but a side build or a check of the patches runs to its end
# first.
TERMINATED=""
CHILD=""
GRACE=180
trap 'TERMINATED=TERM; [ -z "$CHILD" ] || kill -TERM "$CHILD" 2>/dev/null' TERM

# A step of the job's own, run as a job waited for, so that the trap runs
# during it (#801): its status, or that of its stop.  It gets SIGINT and
# SIGQUIT back, which an asynchronous command of a shell without job control
# starts with ignored: a Ctrl-C is its own to stop at, as in the foreground.
step() {
	local rc=0
	env --default-signal=INT,QUIT "$@" <&0 &
	CHILD=$!
	[ -z "$TERMINATED" ] || kill -TERM "$CHILD" 2>/dev/null
	wait "$CHILD" || rc=$?
	if [ -n "$TERMINATED" ] && [ $rc -gt 128 ]; then
		rc=0
		wait "$CHILD" || rc=$?
	fi
	CHILD=""
	return $rc
}

# A job sent SIGTERM before its first boot ends here, job.txt saying so.
stopped_before() {	# what it was doing
	local now
	[ -z "$TERMINATED" ] && return 0
	printf -v now '%(%s)T' -1
	echo "stopped:  by SIG$TERMINATED from outside, $(when "$now"), while $1, before its first boot" >> "$OUT/job.txt"
	echo "job: stopped by SIG$TERMINATED from outside, while $1, before its first boot"
	exit 3
}

# A command the job's time or a SIGTERM may stop: a round of the merge test,
# the A/B, a patch of the sweep.  Its output is read a line at a time, from a
# descriptor with its own process behind it, copied to OUT, printed as well
# unless quiet, and each line handed to HOOK.  At --stop-at's time it is sent
# SIGTERM, which a SIGTERM to this script sends it at once; its lines are then
# read to their end, for GRACE s at most before it is killed.  A trapped
# signal does not end a read in bash, which takes the trap and reads on, so
# the read wakes every five seconds: a SIGTERM starts the grace even when no
# line comes.  Sets RC, its status; SENT, when it was sent SIGTERM; WHY, why;
# KILLED, when it had to be killed.
stoppable() {	# out print|quiet hook|"" command...
	local out=$1 print=$2 hook=$3 fd ofd line pending="" rc now left
	shift 3
	SENT="" WHY="" KILLED=""
	exec {fd}< <(exec "$@" 2>&1)
	CHILD=$!
	exec {ofd}> "$out"
	while :; do
		printf -v now '%(%s)T' -1
		if [ -z "$SENT" ] && [ -n "$TERMINATED" ]; then
			SENT=$now
			WHY="by SIG$TERMINATED from outside, $(when "$now")"
		elif [ -z "$SENT" ] && [ -n "$STOP_AT" ] && [ "$now" -ge "$STOP_AT" ]; then
			kill -TERM "$CHILD" 2>/dev/null
			SENT=$now
			WHY="by its time limit, $(when "$STOP_AT")"
		fi
		if [ -n "$SENT" ]; then
			left=$((SENT + GRACE - now))
			if [ "$left" -le 0 ]; then
				kill -KILL "$CHILD" 2>/dev/null
				KILLED="had not ended $GRACE s after SIGTERM, and was killed"
				break
			fi
		elif [ -n "$STOP_AT" ]; then
			left=$((STOP_AT - now))
		else
			left=5
		fi
		[ "$left" -le 5 ] || left=5
		rc=0
		IFS= read -r -t "$left" -u "$fd" line || rc=$?
		# A read that timed out keeps what it had of a line, and the rest
		# comes with the next one.
		if [ $rc -gt 128 ]; then
			pending+=$line
			continue
		fi
		line=$pending$line
		pending=""
		# The end of the output, once a last line without its newline has
		# been read.
		[ $rc = 0 ] || [ -n "$line" ] || break
		[ "$print" = quiet ] || printf '%s\n' "$line"
		printf '%s\n' "$line" >&"$ofd"
		[ -z "$hook" ] || "$hook" "$line"
		[ $rc = 0 ] || break
	done
	exec {fd}<&- {ofd}>&-
	RC=0
	wait "$CHILD" 2>/dev/null || RC=$?
	CHILD=""
	if [ -z "$SENT" ] && [ -n "$TERMINATED" ]; then
		printf -v now '%(%s)T' -1
		SENT=$now
		WHY="by SIG$TERMINATED from outside, $(when "$now")"
	fi
}


# ----------------------------------------------------------------- toolchain
#

# What the rows were produced with, kept beside them: an image that moved under
# the campaign is otherwise a change nobody can date.
{
	echo "tree:     $TREE"
	echo "run:      $RUN_ID, job $JOB${ATTEMPT:+, attempt $ATTEMPT}"
	# #961: the nightly is a dispatch as one started by hand is, and only
	# this line tells pull-results.sh which it was.
	[ -z "$KIND" ] || echo "kind:     $KIND"
	echo "cpu:      $CPU, $NPROC processors"
	echo "kvm:      /dev/kvm $KVM; accelerators: $ACCS_SAID"
	echo "gcc:      $(gcc --version 2>&1 | head -n 1)"
	echo "binutils: $(ld --version 2>&1 | head -n 1)"
	echo "qemu:     $(qemu-system-x86_64 --version 2>&1 | head -n 1)"
	echo "cmake:    $(cmake --version 2>&1 | head -n 1)"
	echo "ninja:    $(ninja --version 2>&1 | head -n 1)"
	echo "grub:     $(grub-mkimage --version 2>&1 | head -n 1)"
	# #951: what the job means to boot, written before it boots anything,
	# so that a job that ends short of it -- stopped at its time limit or by
	# a cancel, or cut off by GitHub -- leaves the number beside the rows it
	# wrote.
	if [ -n "$ABLATE" ]; then
		echo "plan:     $(boots_said $AB_WANT) boots, an A/B of ${PATCHES[*]##*/}"
	elif [ -n "$SWEEP" ]; then
		echo "plan:     $(boots_said $SW_LEAST $SW_WANT) boots, a sweep of ${#SWEPT[@]} patches"
	else
		echo "plan:     $((PER_ROUND * ROUNDS)) boots, $ROUNDS round(s) of $PER_ROUND"
	fi
	[ -z "$STOP_AT" ] || echo "limit:    the job stops at $(when "$STOP_AT") (--stop-at $STOP_AT)"
} > "$OUT/job.txt"
JOBTXT=$OUT/job.txt
sed 's/^/job: /' "$OUT/job.txt"

# --------------------------------------------------------------------- build

FRESH=1
[ -f "$BUILD/build.ninja" ] && FRESH=0
echo "job: configuring ($OUT/configure.log)"
if ! step cmake -G Ninja -C "$PRESET" -S "$REPO/uros" -B "$BUILD" > "$OUT/configure.log" 2>&1; then
	stopped_before "configuring the build"
	tail -n 30 "$OUT/configure.log"
	die 3 "the configure failed: $OUT/configure.log"
fi
stopped_before "configuring the build"
echo "job: building ($OUT/build.log)"
if ! step ninja -C "$BUILD" > "$OUT/build.log" 2>&1; then
	stopped_before "building the tree"
	tail -n 40 "$OUT/build.log"
	die 3 "the build failed: $OUT/build.log"
fi
stopped_before "building the tree"
WARN=$(grep 'warning:' "$OUT/build.log")
if [ -n "$WARN" ]; then
	printf '%s\n' "$WARN" | head -n 40
	die 3 "$(printf '%s\n' "$WARN" | wc -l) warning(s) in the build, which has none at home: $OUT/build.log"
fi
# A count of zero is worth something only if the grep could have matched.
# Until #766 every fresh build printed bison's conflicts on migcom's parser.y
# as a `warning:' line, and a fresh log without it was a log the grep could
# not read.  The grammar has none now, and a healthy build warns about
# nothing, so the control is made on purpose: the compiler the build used
# warns, in this environment, about a variable it never uses, and the grep
# must find that `warning:'; and the log must hold ninja's own lines, so that
# it is the build's output, where any warning would have been printed.
# An incremental build rebuilds only what changed and prints the warnings
# of nothing else, and that is said rather than counted as zero.
if [ $FRESH = 1 ]; then
	CC_USED=$(sed -n 's/^CMAKE_C_COMPILER:[A-Z]*=//p' "$BUILD/CMakeCache.txt")
	[ -n "$CC_USED" ] ||
		die 3 "no CMAKE_C_COMPILER in $BUILD/CMakeCache.txt to make the warning on purpose with: the warning count cannot be trusted"
	printf 'int ci_canary(void) { int unused; return 0; }\n' > "$OUT/canary.c"
	"$CC_USED" -Wall -c -o /dev/null "$OUT/canary.c" > "$OUT/canary.log" 2>&1
	grep -q 'canary.c:.*warning:' "$OUT/canary.log" ||
		die 3 "$CC_USED did not warn on purpose in $OUT/canary.log, or not as 'warning:': the warning count cannot be trusted"
	grep -q '^\[[0-9]*/[0-9]*\] ' "$OUT/build.log" ||
		die 3 "a fresh build and no line of ninja's in $OUT/build.log: the warning count cannot be trusted"
	echo "job: build: 0 warnings"
	# #1142: and nobody included a header that the build makes without waiting
	# for it, which this build did not fail by, and another may.
	step python3 "$REPO/scripts/generated-headers-check.py" "$BUILD" > "$OUT/generated-headers.txt" 2>&1 || {
		stopped_before "asking the build for its headers"
		cat "$OUT/generated-headers.txt"
		die 3 "an object does not wait for a header that it includes, or the build could not be asked: $OUT/generated-headers.txt"
	}
	cat "$OUT/generated-headers.txt"
else
	echo "job: build: $BUILD was already configured, so this build was incremental and its 0 warnings cover only what it recompiled"
fi

# --------------------------------------------------------------------- boots

# The clock a boot read, from the conditions block its log ends with: the
# median run-x86_64.sh sampled during the run where it could sample one, and
# otherwise `N cpuinfo', the cpu MHz /proc/cpuinfo gave at the boot's start.
# A runner has no cpufreq, so there it is the second, and on a virtual machine
# that is the rate the hypervisor reports, which nobody measured; the word says
# so in the row instead of passing it off as the first.
clock_of() {	# full-log
	local m
	m=$(sed -n 's/^  clock in run: median \([0-9][0-9]*\)MHz.*/\1/p' "$1" 2>/dev/null | head -n 1)
	if [ -n "$m" ]; then
		echo "$m"
		return
	fi
	m=$(sed -n 's/^  host start: .*cpu=\([0-9][0-9]*\)MHz.*/\1/p' "$1" 2>/dev/null | head -n 1)
	if [ -n "$m" ]; then
		echo "$m cpuinfo"
	else
		echo "?"
	fi
}

# ------------------------------------------------------------------- the A/B
#
# ablate.sh builds both arms from this build's configuration -- UROS_BUILD_DIR,
# exported above, is its main build -- and boots each arm from its own build.
# Its rows become the job's, with the run, the job, the tree and the processor
# a runner's row needs, and are counted: an A/B that stopped short, or changed
# the shape of its rows, would otherwise pass as fewer boots with nothing wrong.
ab_rows() {
	echo "$AB_HEADER" > "$CSV"
	n=0
	if [ -f "$OUT/ablate/ablate.csv" ]; then
		while IFS=, read -r d t _host _base names arm boot a run _clock _power hs verdict log; do
			echo "$d,$t,$RUN_ID,$JOB,$TREE,$CPU,$(clock_of "$log"),$names,$arm,$boot,$a,$run,$hs,$verdict,${log#"$OUT"/}" >> "$CSV"
			n=$((n + 1))
		done < <(tail -n +2 "$OUT/ablate/ablate.csv")
	fi
}

# #951: where ablate.sh said it stopped, when it was sent SIGTERM.
AB_WHERE=""
ab_line() {	# a line of ablate.sh's
	[[ $1 =~ ^ablate:\ stopped\ by\ SIG[A-Z]+\ (.*)$ ]] && AB_WHERE=${BASH_REMATCH[1]}
	return 0
}

if [ -n "$ABLATE" ]; then
	echo "job: the A/B ($OUT/ablate.out)"
	stoppable "$OUT/ablate.out" print ab_line \
		env UROS_ABLATE_DIR="$OUT/ablate" "$REPO/scripts/ablate.sh" --ab --boots "$BOOTS" \
		--accel "$ACCEL" "${PATCHES[@]}"
	rc=$RC
	ab_rows
	want=$AB_WANT
	stop=""
	[ -z "$SENT" ] ||
		stop="$WHY, ${AB_WHERE:-where ablate.sh did not say}${KILLED:+; ablate.sh $KILLED}"
	{
		echo "ablate:   ${PATCHES[*]##*/}, $BOOTS boot(s) per arm and accelerator, $n of $(boots_said $want) boots reported, ablate.sh status $rc"
		grep '^ablate: \(ablated tree caught\|fixed tree passed\)' "$OUT/ablate.out" | sed 's/^ablate: /result:   /'
		# #1010, #1018: and why an A/B could not be asked whole.
		grep '^ablate: .*\(not seen whole\|premise was missing\|not askable\)' "$OUT/ablate.out" | sed 's/^ablate: /result:   /'
		[ -z "$stop" ] || echo "stopped:  $stop"
	} >> "$OUT/job.txt"
	echo "job: the A/B reported $n of $(boots_said $want) boots, ablate.sh status $rc -- tree $TREE, $CPU, $ACCS"
	# A stopped A/B reported the boots it made, the last one stopped or none.
	if [ -n "$stop" ]; then
		echo "job: stopped $stop"
		exit 3
	fi
	case $rc in
	0|1)	in_plan $n $want || die 3 "the A/B reported $n of the $(boots_said $want) boots it was meant to: $OUT/ablate.out"
		exit $rc ;;
	# #1010, #1018: a fixed boot without its premise, or a boot not seen
	# whole, the kernel's log having lost bytes: an A/B that could not be
	# asked whole, no pass, as 1 is, and no fault of the runner's, which 3
	# is.  The sweep reads its 4 so as well.
	4)	in_plan $n $want || die 3 "the A/B reported $n of the $(boots_said $want) boots it was meant to: $OUT/ablate.out"
		exit 1 ;;
	2)	exit 2 ;;
	*)	exit 3 ;;
	esac
fi

# ----------------------------------------------------------------- the sweep
#
# One ablate.sh run per patch, one after the other, each to its end whatever the
# one before said: a patch not caught, or a tree that did not build, is the
# answer for that patch and no reason to leave the others unasked.  The job's
# status is the worst of theirs, and the rows of the patches that ran are
# counted against their plans, as an A/B's are.
sweep_rows() {
	if [ -f "$OUT/ablate/ablate.csv" ]; then
		echo $(($(wc -l < "$OUT/ablate/ablate.csv") - 1))
	else
		echo 0
	fi
}

if [ -n "$SWEEP" ]; then
	mkdir -p "$OUT/sweep" || die 3 "cannot create $OUT/sweep"
	worst=0
	short=()
	# #951: where the sweep stopped, at the time or at a SIGTERM: a patch that
	# would start past either is not started, and one under way is stopped.
	sw_stop=""
	k=0
	for p in "${SWEPT[@]}"; do
		name=${p##*/}
		name=${name%.patch}
		k=$((k + 1))
		printf -v now '%(%s)T' -1
		if [ -n "$TERMINATED" ]; then
			sw_stop="by SIG$TERMINATED from outside, $(when "$now"), before patch $k of ${#SWEPT[@]}, $name"
			break
		elif [ -n "$STOP_AT" ] && [ "$now" -ge "$STOP_AT" ]; then
			sw_stop="by its time limit, $(when "$STOP_AT"), before patch $k of ${#SWEPT[@]}, $name"
			break
		fi
		before=$(sweep_rows)
		AB_WHERE=""
		stoppable "$OUT/sweep/$name.out" quiet ab_line \
			env UROS_ABLATE_DIR="$OUT/ablate" "$REPO/scripts/ablate.sh" --boots 1 \
			--accel "$(sweep_accel "$p")" "$p"
		added=$(($(sweep_rows) - before))
		if [ -n "$SENT" ]; then
			sw_stop="$WHY, at patch $k of ${#SWEPT[@]}, $name: ${AB_WHERE:-where ablate.sh did not say}${KILLED:+; ablate.sh $KILLED}"
			echo "job: $name: stopped $WHY"
			echo "sweep:    $name: stopped $WHY" >> "$OUT/job.txt"
			break
		fi
		# #975: read from what ablate.sh printed of each boot too, since its
		# status is the same for a miss and for a fixed boot that failed, and
		# for a tree that did not build and a boot that could not be made.
		say=""
		read -r rc say < <("$REPO/scripts/ci/sweep-verdict.sh" "$RC" "$OUT/sweep/$name.out")
		[ -n "$say" ] || { rc=3; say="not read: sweep-verdict.sh said nothing of status $RC"; }
		# A patch that ran to its end reported every boot its plan counted.
		case $rc in
		0|1)	in_plan "$added" ${SW_BOOTS[$p]} ||
				short+=("$name, $added of $(boots_said ${SW_BOOTS[$p]})") ;;
		esac
		echo "job: $name: $say"
		echo "sweep:    $name: $say" >> "$OUT/job.txt"
		[ $rc -gt $worst ] && worst=$rc
	done
	ab_rows
	echo "sweep:    ${#SWEPT[@]} patches of ${#NAMES[@]} (share $SHARE), $n boots reported, the worst status $worst" >> "$OUT/job.txt"
	echo "job: the sweep reported $n boots of ${#SWEPT[@]} patches, the worst status $worst -- tree $TREE, $CPU, $ACCS_SAID"
	if [ -n "$sw_stop" ]; then
		echo "stopped:  $sw_stop" >> "$OUT/job.txt"
		echo "job: stopped $sw_stop"
		exit 3
	fi
	[ ${#short[@]} = 0 ] ||
		die 3 "the sweep has patches that reported other than the boots their plans counted: ${short[*]}: $OUT/sweep/"
	exit $worst
fi

WRONGS=()
UNFOUND=0
MALFORMED=()
HEADER_COMMAS=${HEADER//[^,]/}
# One boot's row.  The verdict is the merge test's words, its kind of judgement
# included.  A WRONG boot's logs are copied where the artifact keeps them, and
# so are a stopped boot's, as far as it got (#951).
STOPPED_BOOT=""
row() {	# round entry accel smp opt result kind path-a-WRONG-line-names
	local r=$1 e=$2 a=$3 n=$4 opt=$5 res=$6 kind=$7 named=$8
	local rdir=$OUT/logs/r$r tag h f keep log mhz x line commas dest
	# The name merge-test-x86_64.sh gives a boot's logs, its boot_name() --
	# one boot's, at the count this script runs it at: its lists_cover(),
	# which -L asks, refuses two lines with one name there (#776).  A WRONG
	# line names its file, and that name wins over this one; a passing line
	# names none, and a log missing under this name is said in the row,
	# never guessed, and fails the job: the names have changed and the clock
	# went unread.
	# The -smp value's commas are underscores there, as in the merge test.
	tag="e$e-$a${n//,/_}${opt:+-${opt##* }}"
	h=$rdir/$tag.log
	if [ -n "$named" ] && [ "$named" != "$h" ]; then
		echo "job: merge-test named $named where this script looked for $h: its log names have changed" >&2
		h=$named
	fi
	f=${h%.log}-full.log
	# #694: the merge test removes a boot's logs before it, so a boot it says
	# was not made -- "did not run, " -- has no full log, and the harness's,
	# which says why, is the log the row names.
	keep=$f
	[[ ! -f $f && $kind == "did not run, "* ]] && keep=$h
	if [ -f "$keep" ]; then
		mhz=$(clock_of "$keep")
		log=${keep#"$OUT"/}
	else
		mhz="?"
		log="missing: ${f#"$OUT"/}"
		UNFOUND=$((UNFOUND + 1))
	fi
	if [ "$res" = WRONG ] || [ "$res" = stopped ]; then
		dest=failed
		[ "$res" = stopped ] && dest=stopped
		mkdir -p "$OUT/$dest/r$r"
		# #1061: and each processor's local APIC beside the walk.
		for x in "$h" "$f" "$f.walk.txt" "$f.lapic.txt"; do
			[ -f "$x" ] && cp -p "$x" "$OUT/$dest/r$r/"
		done
		[ -f "$keep" ] && log=$dest/r$r/${keep##*/}
		if [ "$res" = WRONG ]; then
			WRONGS+=("round $r, entry $e $a -smp $n${opt:+ ($opt)}: $log")
		else
			STOPPED_BOOT="entry $e $a -smp $n${opt:+ ($opt)}, $kind: $log"
		fi
	fi
	line="$(date -u '+%F,%T'),$RUN_ID,$JOB,$r,$TREE,$CPU,$mhz,$a,$e,${n//,/;},${opt//,/ },$res (${kind//,/ }),$log"
	# As many columns as the header: one comma inside a field shifts every
	# column after it, and ci/pull-results.sh then refuses the whole run --
	# as it did when entry 14's log names held its -smp value (#663).
	commas=${line//[^,]/}
	if [ ${#commas} -ne ${#HEADER_COMMAS} ]; then
		echo "job: a row with a comma inside a field, not written: $line" >&2
		MALFORMED+=("$line")
		return
	fi
	echo "$line" >> "$CSV"
}

# The processor count is a whole -smp value where an entry gives one -- entry
# 14's machine with APIC ids 0 and 64 runs at -smp 1,sockets=2,cores=64,
# maxcpus=128 (#663) -- so it is a token, not a number: read as a number, those
# two boots were not counted, every round came out 86 of 88, and every job
# stopped after its first.
# #951: and a boot the merge test stopped when it was sent SIGTERM is said with
# the result "stopped", and the run says where it stopped before its totals.
VERDICT_RE='^merge-test: entry ([0-9]+) (tcg|kvm) -smp ([0-9][^ ]*) (\(([^)]*)\) )?-- (as it should be|WRONG|stopped) \(([^)]*)\)(: (.*))?$'
END_RE='^merge-test: ([0-9]+) wrong$'
STOP_RE='^merge-test: stopped by SIG[A-Z]+ (.*)$'
# #1094: a patch whose Expect a boot of the fixed tree matched, which the merge
# test reads at the end of each run: its ablated arm is caught whatever it
# takes out.  Named once however many rounds say it, and it fails the job
# once its boots are done, as a rotted patch does.
FIXED_RE="^merge-test: ablations: ([A-Za-z0-9._-]+)'s Expect matched the fixed tree's boot of "

# Both kernels with the trap phase profile on, the kernel and nothing else,
# in the first job only (#622).  UROS_SYSCALL_PROFILE is off in the preset, and
# no build turned it on: from #648 to #622 the i386 kernel did not compile with
# it.  scripts/profile-builds.sh says what it built; a kernel that did not build,
# or warned, is named and fails the job once its boots are done, as a rotted
# patch does.  The build trees stay out of OUT, which the artifact keeps.
PROFILE_BAD=0
case $JOB in
1-*)
	pdir=$(mktemp -d) || die 3 "cannot create a scratch directory"
	echo "job: both kernels with UROS_SYSCALL_PROFILE on ($OUT/profile-builds/)"
	# #951: a step, as the build is, read back from its file.
	step "$REPO/scripts/profile-builds.sh" "$pdir" > "$pdir.out" 2>&1
	PROFILE_BAD=$?
	PROFILE_OUT=$(cat "$pdir.out")
	printf '%s\n' "$PROFILE_OUT"
	mkdir -p "$OUT/profile-builds"
	cp "$pdir"/*.log "$OUT/profile-builds/" 2>/dev/null
	rm -rf "$pdir" "$pdir.out"
	sed -n 's/^profile-builds: /profile:  /p' <<< "$PROFILE_OUT" >> "$OUT/job.txt"
	stopped_before "building both kernels with the profile on"
	;;
esac

# Every patch of ablations/ asked whether it still applies to this tree (#643).
# A merge that moves the code under a patch rots it, and #661's merge rotted
# 666-early-not-drawn with nothing to say so until a sweep asked, three days
# later.  A rotted patch is named, and fails the job once its boots are done.
# #769: asked of ablate.sh --check-all, which the merge test asks as well: the
# question a merge is decided on is this one, from the same place.
scratch=$(mktemp -d) || die 3 "cannot create a scratch directory"
step env UROS_ABLATE_DIR="$scratch" "$REPO/scripts/ablate.sh" --check-all > "$scratch.out" 2>&1
CHECK_RC=$?
CHECK=$(cat "$scratch.out")
rm -rf "$scratch" "$scratch.out"
stopped_before "asking whether every patch of ablations/ still applies"
NPATCHES=$(ls "$REPO"/ablations/*.patch | wc -l)
ROTTED=$(sed -n 's/^ablate: [0-9]* of the [0-9]* patches of ablations\/ no longer apply to [^ ]* -- regenerate them: //p' <<< "$CHECK")
if [ $CHECK_RC != 0 ] && [ -z "$ROTTED" ]; then
	printf '%s\n' "$CHECK" | tail -n 20 >&2
	die 3 "ablate.sh --check-all failed (status $CHECK_RC) without naming a patch"
fi
if [ -n "$ROTTED" ]; then
	echo "job: ablations: patches that no longer apply to $TREE -- regenerate them: $ROTTED"
	echo "rotted:   $ROTTED" >> "$OUT/job.txt"
else
	echo "job: ablations: all $NPATCHES patches still apply to $TREE"
	echo "patches:  all $NPATCHES of ablations/ still apply" >> "$OUT/job.txt"
fi

# #839: every self-test's string asked whether it says a failure in the words
# run-x86_64.sh reads, of scripts/self-test-words.py, which the merge test asks
# as well.  A failure said in capitals of its own -- "NOT refused?!" -- stands
# in the log of a boot the merge test calls as it should be: 53 lines of
# x86_64/boot/boot_c.c could.  And every summary, "N of M arms passed",
# asked whether it says WRONG when an arm asked did not pass (#1106): the
# harness waits for that line and does not compare N with M.  A string that
# breaks either rule is named, and fails the job once its boots are done, as a
# rotted patch does.
words=$(mktemp) || die 3 "cannot create a scratch file"
step python3 "$REPO/scripts/self-test-words.py" > "$words" 2>&1
WORDS_RC=$?
WORDS_OUT=$(cat "$words")
rm -f "$words"
stopped_before "asking whether every self-test's string keeps its words"
WORDS_BAD=$(grep -v '^self-test-words: ' <<< "$WORDS_OUT" | grep -c . || true)
case $WORDS_RC in
0)	# #1106's review: both rules, the summaries read and its own forms, or no
	# answer -- a script that lost #1106's rule or a reading of it, or read
	# no summary, says the same 0.
	WORDS_LINE=$(sed -n 's/^self-test-words: \(every string .* (#839), and the [1-9][0-9]* summary line(s) of [1-9][0-9]* file(s) say WRONG .*, and its [1-9][0-9]* own forms answered as they should (#1106)\)$/\1/p' <<< "$WORDS_OUT")
	if [ -z "$WORDS_LINE" ]; then
		printf '%s\n' "$WORDS_OUT" | tail -n 20 >&2
		die 3 "scripts/self-test-words.py answered 0 without both rules, the summaries it read and its own forms (#839, #1106)"
	fi
	echo "job: self-tests: $WORDS_LINE (scripts/self-test-words.py)"
	echo "words:    $WORDS_LINE" >> "$OUT/job.txt" ;;
1)	if [ "$WORDS_BAD" -eq 0 ]; then
		printf '%s\n' "$WORDS_OUT" | tail -n 20 >&2
		die 3 "scripts/self-test-words.py failed (status 1) without naming a string"
	fi
	grep -v '^self-test-words: ' <<< "$WORDS_OUT" | sed 's/^/job: self-tests: /'
	echo "words:    $WORDS_BAD self-test string(s) say a failure in words of their own or a summary says no WRONG when fewer arms passed than were asked (#839, #1106)" >> "$OUT/job.txt" ;;
*)	printf '%s\n' "$WORDS_OUT" | tail -n 20 >&2
	die 3 "scripts/self-test-words.py could not answer (status $WORDS_RC)" ;;
esac

# #1117: every program a bundle starts asked whether it is a server, a test a
# session tool judges, or a test with a must_report pair, of
# scripts/bundle-pairs.py, which the merge test asks as well.  A test with no
# pair that stops dead is passed by omission, as fperr_test's two arms would
# have been.  A program that is none of the three is named, and fails the job
# once its boots are done, as a string that breaks #839's rule does.
pairs=$(mktemp) || die 3 "cannot create a scratch file"
step python3 "$REPO/scripts/bundle-pairs.py" > "$pairs" 2>&1
PAIRS_RC=$?
PAIRS_OUT=$(cat "$pairs")
rm -f "$pairs"
stopped_before "asking whether every program a bundle starts has a pair"
PAIRS_BAD=$(grep -c '^bundle-pairs: .* -- WRONG' <<< "$PAIRS_OUT" || true)
case $PAIRS_RC in
0)	PAIRS_LINE=$(sed -n 's/^bundle-pairs: \(every program of [1-9][0-9]* bundle(s), [1-9][0-9]* in all, .* ([1-9][0-9]* pairs read)\)$/\1/p' <<< "$PAIRS_OUT")
	if [ -z "$PAIRS_LINE" ]; then
		printf '%s\n' "$PAIRS_OUT" | tail -n 20 >&2
		die 3 "scripts/bundle-pairs.py answered 0 without saying what it read (#1117)"
	fi
	echo "job: pairs: $PAIRS_LINE (scripts/bundle-pairs.py)"
	echo "pairs:    $PAIRS_LINE" >> "$OUT/job.txt" ;;
1)	if [ "$PAIRS_BAD" -eq 0 ]; then
		printf '%s\n' "$PAIRS_OUT" | tail -n 20 >&2
		die 3 "scripts/bundle-pairs.py failed (status 1) without naming a program"
	fi
	grep '^bundle-pairs: .* -- WRONG' <<< "$PAIRS_OUT" | sed 's/^/job: pairs: /'
	echo "pairs:    $PAIRS_BAD program(s) a bundle starts have no must_report pair (#1117)" >> "$OUT/job.txt" ;;
*)	printf '%s\n' "$PAIRS_OUT" | tail -n 20 >&2
	die 3 "scripts/bundle-pairs.py could not answer (status $PAIRS_RC)" ;;
esac

echo "$HEADER" > "$CSV"
BOOTS=0
WRONG=0
SHORT=0
DONE_ROUNDS=0
# #951: where the rounds stopped, at the time or at a SIGTERM, for job.txt.
STOPPED=""
# #1094: the patches whose Expect a boot of the fixed tree matched.
declare -A MATCHED=()
# A line of the merge test's: a verdict is a row, written as it arrives, so
# that a stopped job keeps every boot it finished.
round_line() {	# the line
	local -a m
	if [[ $1 =~ $VERDICT_RE ]]; then
		m=("${BASH_REMATCH[@]}")
		row "$r" "${m[1]}" "${m[2]}" "${m[3]}" "${m[5]}" "${m[6]}" "${m[7]}" "${m[9]}"
		got=$((got + 1))
		[ "${m[6]}" = WRONG ] && bad=$((bad + 1))
		[ "${m[6]}" = stopped ] && halted=$((halted + 1))
	elif [[ $1 =~ $END_RE ]]; then
		said=${BASH_REMATCH[1]}
	elif [[ $1 =~ $STOP_RE ]]; then
		where=${BASH_REMATCH[1]}
	elif [[ $1 =~ $FIXED_RE ]]; then
		MATCHED[${BASH_REMATCH[1]}]=1
	fi
	return 0
}
# #1030: a run at each count of --smp in a round, or one at the merge test's own.
RUNS=("${SMP_LIST[@]}")
[ ${#RUNS[@]} -gt 0 ] || RUNS=(-)
for r in $(seq 1 "$ROUNDS"); do
	for n in "${RUNS[@]}"; do
		tag=""
		want=$PER_ROUND
		if [ "$n" != - ]; then
			tag="-s$n"
			want=${SMP_BOOTS[$n]}
		fi
		at=${tag:+ at -s $n}
		# #951: a round that would start past the time, or after a SIGTERM, is
		# not started; nor is a run of it at another count (#1030).
		printf -v now '%(%s)T' -1
		if [ -n "$TERMINATED" ]; then
			STOPPED="by SIG$TERMINATED from outside, $(when "$now"), before round $r$at"
			break 2
		elif [ -n "$STOP_AT" ] && [ "$now" -ge "$STOP_AT" ]; then
			STOPPED="by its time limit, $(when "$STOP_AT"), before round $r$at"
			break 2
		fi
		args=(-a "$MT_ACC" ${tag:+-s "$n"} -o "$OUT/logs/r$r")
		[ -n "$ENTRIES" ] && args+=(-e "$ENTRIES")
		got=0
		bad=0
		halted=0
		said=""
		where=""
		stoppable "$OUT/merge-r$r$tag.out" print round_line "$MT" "${args[@]}"
		BOOTS=$((BOOTS + got - halted))
		WRONG=$((WRONG + bad))
		# #951: a stopped round reported the boots it made, the last one stopped
		# or none, and its total, and said where it stopped; what it did not say
		# is said in job.txt instead.
		if [ -n "$SENT" ]; then
			total=""
			[ -n "$said" ] && [ "$said" -eq "$bad" ] ||
				total="the merge test's own total was ${said:-never printed}, and $bad WRONG were read"
			STOPPED="$WHY, in round $r$at, ${where:-where the merge test did not say}${STOPPED_BOOT:+: $STOPPED_BOOT}${KILLED:+; the merge test $KILLED}${total:+; $total}"
			break 2
		fi
		# The census: a round counts only if it reported every boot it planned
		# and its own total agrees with the lines read.  A merge test that refused
		# to start, died, or changed the shape of its lines would otherwise pass
		# as a short round with nothing wrong in it -- and so would one stopped
		# by a SIGTERM this script did not send.  At a count of --smp's, what it
		# planned is what its -C said (#1030).
		if [ -z "$said" ] || [ "$got" -ne "$want" ] || [ "$said" -ne "$bad" ] || [ $halted != 0 ]; then
			echo "job: round $r$at reported $got of $want boots, $bad WRONG and $halted stopped, and the merge test's own total was ${said:-never printed}: $OUT/merge-r$r$tag.out" >&2
			SHORT=1
			break 2
		fi
	done
	DONE_ROUNDS=$r
done

{
	echo "boots:    $BOOTS in $DONE_ROUNDS of $ROUNDS round(s), $WRONG WRONG"
	for w in "${WRONGS[@]}"; do
		echo "WRONG:    $w"
	done
	[ -z "$STOPPED" ] || echo "stopped:  $STOPPED"
	[ $SHORT = 0 ] || echo "short:    round $((DONE_ROUNDS + 1)) did not report every boot"
	[ $UNFOUND = 0 ] || echo "unfound:  $UNFOUND boot(s) left no log under the name merge-test gives it"
	for m in "${MALFORMED[@]}"; do
		echo "malformed: $m"
	done
	[ ${#MATCHED[@]} = 0 ] || echo "expects:  ${#MATCHED[@]} patch(es) whose Expect a boot of the fixed tree matched: ${!MATCHED[*]} (#1094)"
} >> "$OUT/job.txt"
echo "job: $BOOTS boots in $DONE_ROUNDS of $ROUNDS round(s), $WRONG WRONG -- tree $TREE, $CPU, $ACCS"
for w in "${WRONGS[@]}"; do
	echo "job:   WRONG: $w"
done
[ -z "$STOPPED" ] || echo "job: stopped $STOPPED"
[ $UNFOUND = 0 ] || echo "job: $UNFOUND boot(s) left no log under the name merge-test gives it: see the rows' log column" >&2
[ ${#MALFORMED[@]} = 0 ] || echo "job: ${#MALFORMED[@]} row(s) with a comma inside a field were not written: see job.txt" >&2
[ -z "$ROTTED" ] || echo "job: ablations: no longer apply: $ROTTED" >&2
[ ${#MATCHED[@]} = 0 ] || echo "job: ablations: an Expect a boot of the fixed tree matched, so the ablated arm is caught whatever it takes out: ${!MATCHED[*]} (#1094)" >&2
[ $PROFILE_BAD = 0 ] || echo "job: a kernel with UROS_SYSCALL_PROFILE on did not build without a warning: $OUT/profile-builds/" >&2
[ $WORDS_RC = 0 ] || echo "job: self-tests: $WORDS_BAD string(s) say a failure in words of their own or say no WRONG of fewer arms passed than asked, named above (#839, #1106)" >&2
[ $PAIRS_RC = 0 ] || echo "job: pairs: $PAIRS_BAD program(s) a bundle starts have no must_report pair, named above (#1117)" >&2
[ $WRONG = 0 ] || exit 1
[ $SHORT = 0 ] && [ -z "$STOPPED" ] && [ $UNFOUND = 0 ] && [ ${#MALFORMED[@]} = 0 ] || exit 3
[ -z "$ROTTED" ] && [ ${#MATCHED[@]} = 0 ] && [ $PROFILE_BAD = 0 ] && [ $WORDS_RC = 0 ] && [ $PAIRS_RC = 0 ] || exit 2
exit 0
