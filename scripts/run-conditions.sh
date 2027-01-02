#!/usr/bin/env sh
#
# run-conditions.sh — what a run was taken under, said once and written down
# (#516).
#
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# Sourced by run-qemu.sh and run-x86_64.sh.  Not executable on its own.
#
# ── Why this is one file and not two ──────────────────────────────────
#
# 🔑 EACH HARNESS RECORDED THE HALF THE OTHER OMITTED, which is how #516 was
# hiding in plain sight on both targets at once:
#
#   run-qemu.sh (i386)  samples the governor, the clock and the power source
#                       (#460) — and never says which accelerator it used on
#                       its default path, which is KVM.
#   run-x86_64.sh       says the accelerator, the board and the memory (#477)
#                       — and never samples the clock at all.
#
# So a comparison across the two targets could not be made honestly from their
# own output, and neither could a comparison between two runs of the same one.
# The rule this serves wants FOUR things to coincide before two numbers may be
# compared: the machine, the accelerator, the clock condition — sampled, not
# assumed from the governor's name — and how the run was driven.  A fifth is
# what else was running.  One of them missing is enough.
#
# ── Why it is written to the LOG and not only to the screen ───────────
#
# 🔴 Both scripts already printed most of this, to stdout, where it is gone the
# moment the terminal scrolls.  Grepping what this project keeps:
#
#	$ grep -ac accelerator ~/uros-tests/515-x86_64-kvm.log   ->  0
#	$ grep -ac accelerator <the same run's stdout>           ->  1
#
# The grep can match; the logs simply never carried it.  So every saved x86-64
# log was, in this issue's own words, a verdict about an unknown machine — and
# a re-judge of an old log could not recover what made it.
#
# ── Why the clock is sampled TWICE ────────────────────────────────────
#
# 🔥 Because it moves, and the movement is deterministic rather than random: a
# build heats the package, so the first boots after one run at a lower clock
# than the later ones.  #560 lost a whole campaign to exactly that — arm A ran
# at 3000 MHz and arm B at 3993, and the difference read as the change under
# test.  The two samples say what the host was doing at the edges of a run.
# Whether the clock moved DURING it is judged from the run's own per-second
# readings (uros_clock_run_moved, #579): cpu0 at the edges is outside the
# run, and the end sample is taken as the clock falls.

# One line: the host's half of the four axes.  The FREQUENCY and not only the
# governor's name — on this laptop `performance' on battery still reported
# 3.99 GHz while `powersave' gave 1.40, so the name alone would have compared
# runs 2.85x apart without noticing (#460).
#
# 🔴 AND THE CEILING, not only where the clock happens to be (#544).  An idle
# machine under `powersave' with scaling_max_freq at 3.0 GHz reports the same
# 1397 MHz as one PINNED at 1.4, and the two are different experiments: the
# first climbs to 3.0 the moment the run loads it, the second cannot.  Without
# the cap, "measured at low clock" and "measured at a clock that was low when I
# looked" print the same line -- which is the same defect this issue is about,
# one layer down: two states, one label.
uros_host_state() {
	_gov=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor \
	       2>/dev/null || echo "?")
	_mhz=$(awk '/cpu MHz/ {printf "%.0f", $4; exit}' /proc/cpuinfo \
	       2>/dev/null || echo "?")
	_capk=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq \
	        2>/dev/null || echo "")
	_mink=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq \
	        2>/dev/null || echo "")
	_drv=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_driver \
	       2>/dev/null || echo "?")

	# 🔑 The two facts that say what `powersave' MEANS on this machine, both
	# read from it rather than looked up by driver name -- see
	# uros_clock_policy, and #564 for what the lookup cost.
	_avail=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_available_governors \
	         2>/dev/null || echo "")
	# ⚠️ A SAMPLE AND NOT A CONCLUSION.  Under a driver that takes the policy
	# itself the governor's name has stopped being the whole of it: two runs
	# at `powersave' with different preferences are two conditions, and
	# nothing else on the line would tell them apart.  What it does to the
	# clock is measured by an x86-64 run, not here (i386 execs qemu and does
	# not measure): on victus balance_power ran
	# at 2096 on battery and 3981 on AC (#579), so the power source is part
	# of the condition too, and the line carries it.
	_epp=$(cat /sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference \
	       2>/dev/null || echo "")
	# Whether boost may carry the core past the ceiling is decided in
	# uros_clock_policy, from this; see the head of it (#579).
	_boost=$(uros_boost_state \
		"$(cat /sys/devices/system/cpu/cpufreq/boost 2>/dev/null)" \
		"$(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null)")

	# The one half of this line that can be wrong while every sample above
	# is right, kept in a function of its own for that reason.
	uros_clock_policy
	_ac="?"
	for _p in /sys/class/power_supply/A*/online; do
		[ -r "$_p" ] && _ac=$(cat "$_p") && break
	done
	case "$_ac" in
	1)	_ac="AC" ;;
	0)	_ac="battery" ;;
	*)	_ac="AC?" ;;
	esac
	echo "governor=$_gov${_epp:+ epp=$_epp} cpu=${_mhz}MHz cap=$_cap" \
	     "effective=$_eff power=$_ac at=$(date +%H:%M:%S)"
}

# uros_boost_state <cpufreq/boost> <intel_pstate/no_turbo> -- 1, 0 or empty.
#
# ⚠️ TWO FILES SAY IT, AND ONE OF THEM BACKWARDS.  cpufreq/boost exists only
# for a driver that implements the core's boost switch; intel_pstate, in both
# of its modes, does not, and keeps its own switch as intel_pstate/no_turbo,
# where 0 means turbo is ON.  Reading only the first left every Intel machine
# without HWP -- whose default is intel_pstate's passive mode, intel_cpufreq,
# a core-driven driver -- with no boost at all on the line (#579, third
# review).  The general file wins where both exist.
uros_boost_state() {
	case "$1" in
	0|1)	echo "$1" ;;
	*)	case "$2" in
		0)	echo 1 ;;
		1)	echo 0 ;;
		*)	echo "" ;;
		esac ;;
	esac
}

# uros_clock_policy — WHICH of the two clocks this machine will actually run
# at, decided from facts already sampled into _drv _gov _avail _mink _capk
# _boost _mhz.  Sets _cap, _top and _eff.
#
# 🔑 Kept apart from the sampling because it is the one half of that line that
# can be wrong while every sample in it is right — #564 printed cpu=3703MHz and
# effective=1108MHz beside each other for a day — and because a decision whose
# inputs are variables can be driven over machines this one is not, which is
# what --self-test at the foot of this file does.
#
# 🔴 THE CEILING IS NOT THE CLOCK, and the governor decides which.
#
# With `acpi-cpufreq' the `powersave' governor is STATIC: it pins the core to
# scaling_min_freq and the ceiling above it means nothing.  Raising
# scaling_max_freq from 1400 to 3000 while leaving that governor in place
# changes the recorded ceiling and not one megahertz of the machine.
#
# That cost a campaign: eleven runs were taken as the "high clock" arm with
#
#     governor=powersave cpu=1397MHz cap=3000MHz
#
# and every fact needed to notice was on that line.  The block reported and did
# not conclude, so the ceiling got read and the governor did not.  A passing run
# took 454-463s in both arms -- identical, which is what settled it, because the
# same work at twice the clock is not the same number of seconds.
#
# 🔴🔴 AND THE SAME WORD NAMES THE OPPOSITE POLICY ON AN ACTIVE DRIVER.  Under
# `intel_pstate' or `amd-pstate-epp' the word `powersave' is not a governor at
# all: the driver takes the policy itself, scales the WHOLE range, and the name
# means an energy bias.  One name on the line, two opposite machines behind it.
#
# ⚠️ WHICH OF THE TWO IS A QUESTION FOR THE MACHINE.  It used to be a list of
# driver names kept here, and #564 is what the list cost: `intel_pstate' was on
# it, `amd-pstate-epp' was not, so every measurement taken on this laptop
# carried effective=1108MHz beside a processor sampled at 3.9 GHz — a false
# clock on the one line that exists so that two runs may be compared at all.
#
# The machine answers in scaling_available_governors.  A driver that takes the
# policy has no governors to list, so the kernel prints a FIXED string there;
# one the core drives lists the governors it has registered instead, which is a
# longer list.  Measured here, byte for byte under
# amd-pstate-epp: `performance powersave' and the newline, nothing else.  So
# the test is that literal rather than a driver name, and a driver nobody here
# has heard of is read correctly the day it turns up.
#
# 🔴 AND NOTHING IN SYSFS SAYS WHETHER BOOST PASSES THE CEILING (#579).  With
# boost on and cpuinfo_max_freq above scaling_max_freq, the same picture has
# been measured both ways:
#
#   pavillion, acpi-cpufreq, `performance', ceiling 3000 = its nominal clock
#                  -> 3992 MHz idle, 3918 with six busy loops: OVER (#544)
#   victus, amd-pstate-epp, `performance', ceiling 3300 = its nominal clock
#                  -> 3268 MHz on all twelve under a full load, UNDER; with
#                     no ceiling (under `powersave', balance_power) the same
#                     load ran at 3693-3793, so boost was there to be had
#   victus, ceiling 1400
#                  -> boots of 20.9 s against 12.0 s at 4280: UNDER
#
# The first version of this reading believed pavillion and printed
# effective=4280MHz for every capped run on victus.  The second asked
# uros_clock_policy's question -- does the driver take the policy -- and
# review refuted that from the kernel's source: amd-pstate in passive or
# guided mode lists every governor, so it reads as the core's, and it writes
# the ceiling into the same CPPC request -epp does.  Intel's acpi-cpufreq
# reaches turbo only through a table entry the ceiling can exclude.  Whether
# boost gets past depends on how each driver meets the hardware, and no file
# here states it.
#
# So the reading no longer concludes where it cannot know:
#
# - Where the core drives the clock and boost is on, the line gives the
#   ceiling and says a clock above it is not excluded -- with no number and
#   whether or not cpuinfo_max_freq stands above the ceiling.  Intel's
#   acpi-cpufreq without CPPC shows cpuinfo_max_freq == scaling_max_freq ==
#   the turbo entry (base + 1 MHz) and still turbos far past it.
# - Under a driver that takes the policy, the ceiling HOLDS -- boost does
#   not pass it -- and the line gives the ceiling as the most the run can
#   get; below it the clock is the driver's, from the bias AND the power
#   source (victus under balance_power, ceiling 4280: 2096 on battery, 3981
#   on AC, 3693-3793 under a 12-thread load).  Measured on victus
#   (amd-pstate-epp, kernel 7.1), and in the kernel's source
#   intel_pstate with HWP writes it into HWP_MAX_PERF.  Two exceptions are
#   known from that source and occur on no machine here: intel_pstate in
#   ACTIVE mode without HWP lets turbo pass a ceiling set inside the turbo
#   range, and amd-pstate-epp before 6.8 never read scaling_max_freq at
#   all.  (Without HWP intel_pstate defaults to PASSIVE mode, intel_cpufreq,
#   which lists governors, reads as the core's and gets the hedge: see
#   uros_boost_state for where its turbo switch is.)
# - Wherever it runs, the ceiling is a claim that cpu= can refute; see below
#   for how coarse that is.
#
# 🔑 What settles it is the clock measured while the run is on the
# processor, and that is not this line's job: see uros_clock_run_line.
uros_clock_policy() {
	case "$_avail" in
	"performance powersave")	_who=driver ;;
	"")				_who=unknown ;;
	*)				_who=core ;;
	esac

	if [ -n "$_capk" ]; then
		_cap="$(( _capk / 1000 ))MHz"
	else
		_cap="?"
	fi
	_top="$_cap"
	if [ "$_who" = core ] && [ "$_boost" = 1 ] && [ -n "$_capk" ]; then
		_top="$_cap (boost on: a clock above it is not excluded, #579)"
	fi
	# 🔴 A processor sampled more than 10% above the ceiling refutes it,
	# whatever the driver.  That is the same threshold as the floor, for
	# the same reason.  It is coarse on purpose, and it only catches a
	# clock far above the ceiling: pavillion's 3992 over 3000 (133%), or a
	# 1400 ceiling under a 3.7 GHz sample.  All-core boost on victus is
	# 12-15% above nominal, and a sample taken outside the load can sit
	# inside the margin while the loaded cores were past it: six of the
	# eight host-end samples under `performance' there, taken as qemu
	# exits, read 3243-3444 around a nominal of 3300.
	if [ -n "$_capk" ] && [ "${_mhz:-?}" -gt 0 ] 2>/dev/null &&
	   [ $(( _mhz * 100 )) -gt $(( _capk / 1000 * 110 )) ]; then
		_top="unsettled: ceiling ${_cap}, processor at ${_mhz}MHz (#579)"
	fi

	case "$_who:$_gov" in
	driver:performance)
		_eff="$_top" ;;
	driver:*)
		_eff="$_top (the driver scales the range, $_gov is its bias)" ;;
	core:performance|core:ondemand|core:conservative|core:schedutil)
		_eff="$_top" ;;
	core:powersave)
		if [ -z "$_mink" ]; then
			_eff="?"
		else
			_floor=$(( _mink / 1000 ))
			# 🔴 A CLAIM THE FIELD BESIDE IT CAN REFUTE.  "pins
			# it to the floor" says the core CANNOT be above the
			# floor, and cpu= says where it is.  #564 printed the
			# two contradicting each other on every line for a
			# day and nothing read them together, so the reading
			# is no longer asserted over a processor standing
			# above it.  The list of driver names has gone; this
			# is what catches whatever takes its place.
			#
			# 10% is uros_clock_run_moved's threshold and for its
			# reason: two real states are far apart (1108 against
			# 3703 here) and two samples of one state are not.
			if [ "${_mhz:-?}" -gt 0 ] 2>/dev/null &&
			   [ $(( _mhz * 100 )) -gt $(( _floor * 110 )) ]; then
				_eff="unsettled: floor ${_floor}MHz, processor at ${_mhz}MHz (#564)"
			else
				_eff="${_floor}MHz (governor pins it to the floor)"
			fi
		fi ;;
	*)
		_eff="$_top (driver $_drv, governor $_gov: unknown policy)" ;;
	esac
}
# uros_other_qemus [pid ...] — every qemu-system-* alive now but the pids
# given, one "pid N: its command line" a line; nothing when there is none.
#
# The fifth axis named at the head of this file -- what else was running --
# for the one kind of program that competes for exactly what a run measures,
# the host's processors, at a guest's pace (#618).  Any architecture's: an
# aarch64 guest someone left running costs a run as much as an x86-64 one.
# Read off /proc, as the clock is: pgrep and killall are procps and psmisc,
# which an image the campaign runs in need not carry.  comm is cut at fifteen
# characters, "qemu-system-x86", which the pattern still meets.
uros_other_qemus() {
	for _d in /proc/[0-9]*; do
		_pid=${_d#/proc/}
		case $(cat "$_d/comm" 2>/dev/null) in
		qemu-system*) ;;
		*) continue ;;
		esac
		_mine=0
		for _p in "$@"; do
			[ "$_p" = "$_pid" ] && _mine=1
		done
		[ "$_mine" = 1 ] && continue
		_cmd=$(tr '\0' ' ' < "$_d/cmdline" 2>/dev/null) || continue
		# #960: printf, as uros_conditions_block does -- dash's echo would
		# read a backslash in a command line as an escape.
		[ -n "$_cmd" ] && printf 'pid %s: %s\n' "$_pid" "${_cmd% }"
	done
	return 0
}

# uros_board_disks [qemu argument ...] — the disk controllers a command line
# puts on the board, each with the disks on it and what drives it, by the name
# of the block server's driver, in the words scripts/disks-attached.sh reads
# (#591):
#
#	virtio-blk-pci with 1 disk (virtio_blk), ich9-ahci with 2 disks (ahci)
#
# or "none".  The verdicts require each one attached, with exactly that many
# disks, once what drives them has started.
#
# 🔑 Read off the arguments qemu is given, not written beside them: a list kept
# by hand next to the -device lines would not ask for a controller added to
# them and left out of it, and nothing would say so.  Only the two kinds that
# there is a driver for are known here, and a controller with no disk
# on it is named without one -- there is nothing on it to read, so nothing to
# require.
uros_board_disks() {
	_out=""
	for _a in "$@"; do
		case $_a in
		virtio-blk-pci|virtio-blk-pci,*)
			_out="$_out${_out:+, }virtio-blk-pci with 1 disk (virtio_blk)" ;;
		ich9-ahci,*id=*)
			_id=${_a#*id=}
			_id=${_id%%,*}
			_n=0
			for _b in "$@"; do
				case $_b in
				ide-hd,*bus="$_id".*) _n=$((_n + 1)) ;;
				esac
			done
			case $_n in
			0) _out="$_out${_out:+, }ich9-ahci with no disk" ;;
			1) _out="$_out${_out:+, }ich9-ahci with 1 disk (ahci)" ;;
			*) _out="$_out${_out:+, }ich9-ahci with $_n disks (ahci)" ;;
			esac ;;
		esac
	done
	echo "${_out:-none}"
}

# uros_board_images [qemu argument ...] -- the images of the disks that
# uros_board_disks counts, one a line, read off the same arguments: the file of
# each -drive that a virtio-blk-pci or an ide-hd names (#1125).
uros_board_images() {
	for _a in "$@"; do
		case $_a in
		virtio-blk-pci,*drive=*|ide-hd,*drive=*) ;;
		*) continue ;;
		esac
		_id=${_a#*drive=}
		_id=${_id%%,*}
		for _b in "$@"; do
			case ",$_b," in
			*",id=$_id,"*) ;;
			*) continue ;;
			esac
			case ",$_b" in
			*,file=*)
				_f=",$_b"
				_f=${_f#*,file=}
				_f=${_f%%,*}
				# blkdebug:RULES:IMAGE is its last part.
				echo "${_f##*:}" ;;
			esac
		done
	done
}

# uros_board_ext2 <scripts directory> [qemu argument ...] -- the conditions
# field of the file systems on those disks: how many partitions hold an ext2,
# as the host reads the images before the boot (#1125).
uros_board_ext2() {
	_dir=$1
	shift
	# shellcheck disable=SC2046
	if _n=$(python3 "$_dir/disk_image.py" ext2-partitions $(uros_board_images "$@") 2>&1); then
		echo "$_n on the board's disks, as the host reads their images (#1125)"
	else
		echo "not counted: disk_image.py said $(printf '%s\n' "$_n" | tail -n 1)"
	fi
}

# ── The tree the image was made from (#587) ───────────────────────────
#
# 🔴 BOTH HARNESSES BUILD BEFORE EVERY BOOT, FROM THE TREE AS IT STANDS, and no
# log said which tree that was.  A campaign that spans an edit, a checkout or a
# rebase mixes two trees and every log of it looks alike; #586's census was run
# for forty minutes with the sources frozen by hand, and had they not been,
# nothing would have shown that the last boots tested a fix the first ones did
# not have.
#
# 🔑 THE TREE IS THE BUILD DIRECTORY'S, NOT THE SCRIPT'S.  A build directory
# compiles the sources it was configured from, CMakeCache.txt's
# CMAKE_HOME_DIRECTORY, and UROS_BUILD_DIR (#485) can name one configured from
# a worktree while the script runs from the main checkout.  So the commit is
# asked of that directory, not of the checkout the script sits in.
#
# ⚠️ Ignored files are not listed, the build directories being among them, so
# a file the build reads and .gitignore hides is not seen here.  #565 is why
# nothing is generated into the source tree any more.
#
# 🔴 EVERY COMMAND BELOW THAT MAY FAIL HAS ITS `||'.  Both harnesses run under
# set -e, and as /bin/sh -- bash in POSIX mode, or dash -- a command
# substitution keeps -e: grep -vc counting no lines exits 1, and the first
# version of uros_tree_line, counting a clean tree's paths that way, ended
# run-x86_64.sh on every clean checkout without a word.  --self-test calls
# these under set -e too.

# uros_tree_of <build dir> -- the top of the tree <build dir> compiles: its
# CMAKE_HOME_DIRECTORY, raised to the top of the git checkout holding it.
# Nothing, and status 1, for a directory that was never configured.
uros_tree_of() {
	_src=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$1/CMakeCache.txt" 2>/dev/null) ||
		_src=
	[ -n "$_src" ] || return 1
	git -C "$_src" rev-parse --show-toplevel 2>/dev/null || echo "$_src"
}

# uros_tree_files <tree> -- what the tree is, beyond what it names: a line
# "HEAD <commit>", then one per path that differs from that commit, staged or
# not, and per untracked file, "<XY> <blob> <path>": git's two status letters,
# the working copy's blob ("-" for a path that is gone) and the path.
# Untracked files count because the build globs directories, so a new source
# file is compiled without being added.  Status 1 outside a git checkout.
#
# 🔴 NOTHING IS WRITTEN TO THE REPOSITORY: hash-object without -w, and status
# with --no-optional-locks.  Without it git status refreshes the index when it
# can take index.lock -- measured, a file touched and the index rewritten --
# and three looks a boot, a campaign long, would race whoever commits.
uros_tree_files() {
	_head=$(git -C "$1" rev-parse HEAD 2>/dev/null) || return 1
	echo "HEAD $_head"
	git --no-optional-locks -C "$1" status --porcelain -z --untracked-files=all \
		--no-renames 2>/dev/null | tr '\0' '\n' |
	while IFS= read -r _l; do
		[ -n "$_l" ] || continue
		_xy=${_l%"${_l#??}"}
		_p=${_l#???}
		if [ -f "$1/$_p" ]; then
			_b=$(git -C "$1" hash-object -- "$_p" 2>/dev/null) || _b="?"
		else
			_b=-
		fi
		echo "$_xy $_b $_p"
	done
}

# uros_tree_line <tree> <uros_tree_files of it> -- the conditions field: the
# tree, its commit and branch, and every path that differs from the commit,
# with a mark of the whole state when any does, so that two runs can be told
# to have built the same sources by more than their commit.
uros_tree_line() {
	_head=$(printf '%s\n' "$2" | sed -n 's/^HEAD //p')
	_br=$(git -C "$1" rev-parse --abbrev-ref HEAD 2>/dev/null) || _br=
	[ "$_br" != HEAD ] || _br="detached"
	_n=$(printf '%s\n' "$2" | awk '!/^HEAD / { n++ } END { print n + 0 }')
	_say="$1 at $(printf '%.8s' "$_head")${_br:+ ($_br)}"
	if [ "$_n" -eq 0 ]; then
		echo "$_say, as committed"
		return
	fi
	# "XY blob path" as "XY path", the status letters without git's blanks;
	# twenty at most, which a checkout or a rebase left half done would
	# exceed by hundreds in every log, and the mark covers them all.
	_paths=$(printf '%s\n' "$2" | grep -v '^HEAD ' |
		awk '{ xy = substr($0, 1, 2); gsub(/ /, "", xy)
		       rest = substr($0, 4); i = index(rest, " ")
		       if (NR <= 20) printf "%s%s %s", (NR > 1 ? ", " : ""), xy, substr(rest, i + 1) }
		     END { if (NR > 20) printf ", and %d more", NR - 20 }')
	_mark=$(printf '%s\n' "$2" | git hash-object --stdin 2>/dev/null) || _mark=
	_s=s
	[ "$_n" -ne 1 ] || _s=
	echo "$_say, with $_n path$_s changed from it: $_paths; sources $(printf '%.12s' "$_mark")"
}

# uros_tree_moved <files then> <files now> -- the paths whose state differs
# between two uros_tree_files of one tree, comma-separated, "the commit" for a
# HEAD that moved, twenty at most as uros_tree_line names them; nothing, and
# status 1, when the two are the same.
uros_tree_moved() {
	[ "$1" = "$2" ] && return 1
	printf '%s\n%s\n' "$1" "$2" | sort | uniq -u |
		sed -e 's/^HEAD .*/the commit/' -e 's/^.. [^ ]* //' | sort -u |
		awk '{ if (NR <= 20) printf "%s%s", (NR > 1 ? ", " : ""), $0 }
		     END { if (NR > 20) printf ", and %d more", NR - 20 }'
}

# ── The three looks, the same for both harnesses ──────────────────────
#
# The tree is looked at before the build reads it, once the image is made,
# and when the run ends -- where the harness is still there to look, which
# run-qemu.sh is not: it execs qemu.  A change before the image was made may
# be in it in either state; a change after it leaves the image the tree the
# block names, and the next run's not.

# uros_tree_open <build dir> <the harness's own checkout> -- the first look,
# before the build.  Sets UROS_TREE_DIR, UROS_TREE_AT_BUILD (empty when no
# state could be taken), UROS_TREE_LINE, and UROS_HARNESS_LINE: the scripts'
# own tree when it is known not to be the image's, which a run against
# UROS_BUILD_DIR from the main checkout is, and empty otherwise.
uros_tree_open() {
	UROS_TREE_DIR=$(uros_tree_of "$1") || UROS_TREE_DIR=
	UROS_TREE_AT_BUILD=
	if [ -z "$UROS_TREE_DIR" ]; then
		UROS_TREE_LINE="not named: $1 has no CMakeCache.txt to say which sources it compiles"
	elif UROS_TREE_AT_BUILD=$(uros_tree_files "$UROS_TREE_DIR"); then
		UROS_TREE_LINE=$(uros_tree_line "$UROS_TREE_DIR" "$UROS_TREE_AT_BUILD")
	else
		UROS_TREE_AT_BUILD=
		UROS_TREE_LINE="$UROS_TREE_DIR, not a git checkout: which state of it was built cannot be named"
	fi
	_hd=$(git -C "$2" rev-parse --show-toplevel 2>/dev/null) || _hd=$2
	UROS_HARNESS_LINE=
	if [ -n "$UROS_TREE_DIR" ] && [ "$_hd" != "$UROS_TREE_DIR" ]; then
		if _hf=$(uros_tree_files "$_hd"); then
			UROS_HARNESS_LINE=$(uros_tree_line "$_hd" "$_hf")
		else
			UROS_HARNESS_LINE="$_hd, not a git checkout"
		fi
	fi
}

# uros_tree_look -- another look at the tree uros_tree_open looked at: its
# state, or nothing when the first look took none or git gives none now.
uros_tree_look() {
	[ -n "$UROS_TREE_AT_BUILD" ] || return 0
	uros_tree_files "$UROS_TREE_DIR" || true
}

# uros_tree_since <look once the image was made> <look when the run ended,
# or "execs"> -- the field "tree since:", what the later looks found, said
# when nothing moved too: printed only for a move, the field would be absent
# both for a tree that held still and for one nobody looked at.
uros_tree_since() {
	if [ -z "$UROS_TREE_AT_BUILD" ]; then
		echo "not looked at again: no state of it was taken"
		return 0
	fi
	if [ -z "$1" ]; then
		echo "not looked at again: git gave no state of it once the image was made"
		return 0
	fi
	if _mb=$(uros_tree_moved "$UROS_TREE_AT_BUILD" "$1"); then
		_s="CHANGED while the image was made, in $_mb"
	else
		_s="unchanged while the image was made"
	fi
	case "$2" in
	execs)	echo "$_s; not looked at once qemu runs (this harness execs qemu)" ;;
	"")	echo "$_s; not looked at when the run ended: git gave no state of it" ;;
	*)	if _mr=$(uros_tree_moved "$1" "$2"); then
			echo "$_s; CHANGED after it, by the end of the run, in $_mr"
		else
			echo "$_s, and when the run ended"
		fi ;;
	esac
}

# uros_tree_warnings <look once the image was made> <look when the run ended,
# or "execs"> -- a line under the block for each move, as the clock's (#560,
# #579): a run whose image may hold either state of a file is not what its
# tree line says, and a run whose tree moved after it is not what the next
# run will boot.  Nothing for a tree that held still.
#
# 🔴 NO PATH IN THEM.  They sit under the block, where the verdicts read every
# word, and a path is anyone's choice: an untracked FAIL-notes.txt would fail a
# run that passed.  The paths are in "tree since:", inside the block, which
# the verdicts leave out.
uros_tree_warnings() {
	[ -n "$UROS_TREE_AT_BUILD" ] && [ -n "$1" ] || return 0
	if uros_tree_moved "$UROS_TREE_AT_BUILD" "$1" > /dev/null; then
		echo "  ⚠️ THE TREE CHANGED WHILE THIS IMAGE WAS MADE — it may hold either state of what \"tree since:\" names"
	fi
	case "$2" in
	execs|"") return 0 ;;
	esac
	if uros_tree_moved "$1" "$2" > /dev/null; then
		echo "  ⚠️ THE TREE CHANGED DURING THIS RUN, after its image was made — the next run will not boot what this one did"
	fi
	return 0
}

# uros_build_flavour <build dir> -- the conditions field of the build's
# flavour (#485): its first word what the build makes, development or release,
# then where that was read.  UROS_KERNEL_FLAVOR, from the cache the build was
# configured with; a cache that names none, or no cache, builds the default,
# development, and the field says so.
#
# 🔑 WRITTEN INTO THE LOG, TO BE READ FROM IT (#1117).  The verdicts read the
# flavour from the cache of the build beside whoever judged, so one log had two
# verdicts on two machines: a release build's boot, judged beside a development
# build, failed on the self-tests a release build does not make.
uros_build_flavour() {
	_fl=$(sed -n 's/^UROS_KERNEL_FLAVOR:[A-Z]*=//p' "$1/CMakeCache.txt" 2>/dev/null) || _fl=
	if [ -n "$_fl" ]; then
		echo "$_fl, UROS_KERNEL_FLAVOR in the build's cache (#485)"
	else
		echo "development, the default: the build's cache names no UROS_KERNEL_FLAVOR (#485)"
	fi
}

# uros_log_flavour <log> -- the flavour its run's conditions say, the first
# word of their field; nothing, and status 1, for a log whose conditions do not
# say it -- one from before #1117, or with no conditions at all (#516) -- of
# which the judge must say where it read the flavour instead.  Within the block
# alone, which is the harness's record: a guest's line is not.
uros_log_flavour() {
	_fl=$(sed -n '/^=== run conditions (#516) ===$/,/^=== end run conditions ===$/s/^  flavour:      \([^ ,:]*\).*/\1/p' \
		"$1" 2>/dev/null | tail -n 1) || _fl=
	[ -n "$_fl" ] || return 1
	echo "$_fl"
}

# uros_conditions_open  — call BEFORE the run.  Remembers the starting host
# state in UROS_HOST_AT_START.
uros_conditions_open() {
	UROS_HOST_AT_START=$(uros_host_state)
	export UROS_HOST_AT_START
}

# uros_conditions_block <target> <accelerator> [ "label: value" ... ]
#
# The whole block on stdout, one fact per line.  The caller decides where it
# goes; both callers send it to the screen and append it to the log.
#
# ⚠️ No word here may be one the verdict greps for.  run-x86_64.sh judges a
# boot by looking for WRONG and FAIL in the log, so a conditions block using
# either would turn every run red.  Its verdict has skipped this block since
# #618, which put other programs' command lines in it, and suite-i386.sh's
# judge since #587, whose tree fields name the files anyone left in the tree.
# The block's own words still keep clear of them: both-accelerators.sh lines
# up every line that says PASS, FAIL, WRONG or panic in two logs.
uros_conditions_block() {
	_target=$1
	_accel=$2
	shift 2

	echo "=== run conditions (#516) ==="
	echo "  target:       $_target"
	echo "  accelerator:  $_accel"
	# A field may hold several lines -- run-x86_64.sh's other qemus, one a
	# line (#618, #960) -- and each is printed as a fact of its own.  printf
	# and not echo: dash's echo reads a backslash in the text as an escape.
	for _f in "$@"; do
		[ -n "$_f" ] || continue
		printf '%s\n' "$_f" | while IFS= read -r _l; do
			printf '  %s\n' "$_l"
		done
	done
	# 🔴 WHICH MACHINE, because a baseline belongs to one and no saved log in
	# this project could say which.  #564 asks whether the other AMD laptop's
	# recorded numbers carry the same false clock line, and every log here can
	# be read for its governor, its ceiling and its accelerator while not one
	# of them names the host that produced it -- so that question has to be
	# answered by remembering instead of by grepping, which is the failure
	# #516 was opened about, one field along.
	echo "  host:         $(hostname -s 2>/dev/null || echo '?')"
	echo "  host start:   ${UROS_HOST_AT_START:-not sampled}"
	# ⚠️ A closing sample only where the harness is still alive to take one.
	# run-qemu.sh ends in `exec qemu', deliberately -- without it that shell
	# stays qemu's parent for the whole run -- so on i386 nothing runs after
	# the machine does.  Said out loud rather than left as a missing line,
	# because a reader comparing two runs needs to know what each recorded;
	# on i386 the clock during the run is not measured either.
	echo "  host end:     ${UROS_HOST_AT_END:-not sampled (this harness execs qemu)}"
	echo "=== end run conditions ==="
}

# uros_clock_run_moved [second ...] -- did the run's clock move, by enough to
# matter?  True when the median of the first half of its readings and that
# of the second half differ by 10% or more.  With fewer than SIX readings it
# claims nothing.
#
# 🔑 A verdict, not a number, because the question a reader has is not "what
# was the clock" but "may I compare this run with another one".  10% because
# two real states are far apart (1.4 and 3.9 GHz here) and one slow or
# boosted second is not a state.
#
# ⚠️ SIX, because a median has to be able to outvote one second.  With four
# or five readings each half holds two, the lower middle of two is their
# minimum, and one slow second of the kind recorded -- 3202 among 39xx,
# 1884 among 2096 -- flags a run of four, and a run of five unless it is the
# middle reading, which is in neither half (#579, seventh review).
# Three per half is the least in which one outlier is outvoted.  A KVM boot
# at a high clock gives four or five readings here (a capped one gives
# more), so it is often not judged -- and the clock line SAYS so: a
# question not asked is a third answer, not a "no" (#563).
#
# ⚠️ It used to compare cpu= at host start with cpu= at host end: cpu0, once
# before make-disk and once after qemu was killed, neither inside the run,
# the end one taken as the clock falls (3771 then 2393 around a run that
# read 3893-3977).  Beside the per-second readings it warned "do not compare"
# for runs whose readings sat within 1.5% of each other (sixth review).
uros_clock_run_moved() {
	_nums=""
	for _t in "$@"; do
		case "$_t" in
		''|*[!0-9]*) ;;
		*) _nums="$_nums $_t" ;;
		esac
	done
	# shellcheck disable=SC2086
	set -- $_nums
	[ $# -ge 6 ] || return 1
	_h=$(( $# / 2 ))
	_a=$(printf '%s\n' "$@" | head -n "$_h" | sort -n | sed -n "$(( (_h + 1) / 2 ))p")
	_b=$(printf '%s\n' "$@" | tail -n "$_h" | sort -n | sed -n "$(( (_h + 1) / 2 ))p")
	_d=$(( _b - _a ))
	[ "$_d" -lt 0 ] && _d=$(( -_d ))
	[ $(( _d * 100 )) -ge $(( _a * 10 )) ]
}

# ── The clock the run ran at, measured while it ran (#579) ────────────────
#
# 🔴 effective= above is DEDUCED, and three issues have now been spent on the
# deduction: #544 (a static governor read as a ramping one), #564 (a driver
# read as the wrong kind) and #579 (boost read as passing a ceiling that
# held).  Each was a plausible rule about cpufreq that was false on some
# machine, and the last one ends by saying what no file here states.  The
# answer to "what clock did this run get" is not in sysfs.  It is in the
# processor, while the run is on it.
#
# So the harness asks the processor once a second while qemu is alive, and
# the conditions block says what it answered.  It asks about the cores that
# are running qemu's threads at that second, not about the machine: a host
# thread in state R is on a core, and /proc/<pid>/task/*/stat names which.
# The reading at a second is the fastest of those cores; the median over the
# run is the clock the run got, and the maximum is how far boost went.
#
# 🔴 AND A READING CAN BE THE POLICY'S NUMBER, NOT THE PROCESSOR'S.  On x86,
# cpuinfo_avg_freq, scaling_cur_freq and /proc/cpuinfo's cpu MHz are all
# arch_freq_get_on_cpu(): APERF/MPERF over the last tick -- and for a core
# whose last tick is older than 20 ms, the policy's number instead
# (policy->cur, or cpu_khz with no cpufreq).  On victus that number is
# 1108930 kHz to the kHz, scaling_min_freq; under acpi-cpufreq it is the
# table entry last asked for, the ceiling under `performance'.  The first
# version read the fastest core of the machine and so took idle cores'
# policy numbers (fourth review); reading only the cores qemu's threads are
# on is not enough either, because a thread just woken onto a core that had
# been idle is in state R before that core ticks -- 2-6% of such readings on
# victus came back as 1108.930 (fifth review).
#
# 🔑 So a reading equal, to the kHz, to a number the policy files state is
# not taken as a measurement.  A ratio of two counters lands on 1397.371,
# 1395.457, 2096.155; the policy's numbers are the ones written in
# cpufreq/*_freq and scaling_available_frequencies.  The acpi-cpufreq file
# cpuinfo_cur_freq is left out: it reads the P-state request, not the
# counters.
#
# ⚠️ WHERE THE FALLBACK IS A NUMBER NO FILE STATES, it cannot be recognised.
# Two such cases are read off the machine and said on the line:
#   - no cpufreq at all: the fallback is cpu_khz, the TSC's nominal clock.
#     Busy cores still read their counters, but a stale one cannot be told
#     from them, so the harness does not measure.
#   - a driver the core drives that has no frequency table (amd-pstate in
#     passive or guided mode -- victus can be switched into it -- and
#     intel_cpufreq): policy->cur is the last frequency set, which can be
#     any kHz.  Under `performance' amd-pstate sets the ceiling itself,
#     which is filtered, but intel_cpufreq sets the ceiling ROUNDED to a
#     P-state (1450000 becomes 1400000), which no file states -- and nothing
#     here tells the two drivers apart without naming them.  So the whole
#     class gets the note, under every governor (uros_clock_fallback_note);
#     the governor used to be consulted, and that silenced intel_cpufreq
#     (#579, final review).  Under `userspace' the file scaling_setspeed does
#     state policy->cur, and uros_clock_policy_khz reads it.
# One is only written here, because no file tells it apart: a driver that
# takes the policy falls back to policy->cur, which is scaling_min_freq under
# `powersave' (victus, measured, and in intel_pstate's source), and under
# `performance' can be a number no file states -- intel_pstate truncates
# scaling_max_freq to a whole ratio.  On no machine here.

# uros_clock_policy_khz [root] -- every frequency the policy files state, in
# kHz, sorted, one line each: the numbers a reading must not be mistaken for.
# root is /sys/devices/system/cpu; --self-test hands it a tree of its own.
# scaling_setspeed is "<unsupported>" except under `userspace', where it is
# policy->cur -- the stale-core fallback itself.
uros_clock_policy_khz() {
	_r=${1:-/sys/devices/system/cpu}
	for _f in "$_r"/cpu[0-9]*/cpufreq/*_freq \
		  "$_r"/cpu[0-9]*/cpufreq/base_frequency \
		  "$_r"/cpu[0-9]*/cpufreq/scaling_setspeed \
		  "$_r"/cpu[0-9]*/cpufreq/scaling_available_frequencies
	do
		case "$_f" in
		*/cpuinfo_avg_freq|*/scaling_cur_freq|*/cpuinfo_cur_freq) continue ;;
		esac
		[ -r "$_f" ] && cat "$_f" 2>/dev/null
	done | tr ' ' '\n' | grep -E '^[0-9]+$' | sort -un
}

# uros_clock_fallback_note <scaling_available_governors> <table: 1 or 0>
# -- the words the clock line carries when a stale core's fallback may not be
# recognised: a driver the core drives (it lists governors) with no frequency
# table falls back to the last frequency it set, which can be a number no
# file states.
uros_clock_fallback_note() {
	case "$1" in
	"performance powersave"|"") return 0 ;;
	esac
	[ "$2" = 1 ] && return 0
	echo "; on this driver a stale core's fallback can be a number no file states, and may be counted"
}

# uros_clock_cpus -- /proc/<pid>/task/*/stat on stdin; prints " c1 c2 ..." ,
# the cores that threads in state R are on.  The comm field may hold spaces
# and parentheses, so everything up to the LAST ") " goes; then the state is
# $1 and field 39, the processor, is $37.
uros_clock_cpus() {
	awk '{ sub(/^.*\) /, ""); if ($1 == "R") printf " %s", $37 }'
}

# uros_clock_pick <cores> <policy kHz, space-separated> -- /proc/cpuinfo on
# stdin; prints, in MHz, the fastest of <cores> whose reading is not one of
# the policy's numbers, or nothing.
uros_clock_pick() {
	awk -v want="$1 " -v pol=" $2 " '
		/^processor/ { p = $3 }
		/^cpu MHz/ {
			khz = int($4 * 1000 + 0.5)
			if (!index(want, " " p " ")) next
			if (index(pol, " " khz " ")) next
			if (khz > m) m = khz
		}
		END { if (m) print int(m / 1000 + 0.5) }'
}

# uros_clock_now <pid> <policy kHz> -- one sample of the live machine: the
# two pieces above on /proc.  Prints nothing when no reading qualifies.
uros_clock_now() {
	_cpus=$(cat /proc/"$1"/task/*/stat 2>/dev/null | uros_clock_cpus)
	[ -n "$_cpus" ] || return 0
	uros_clock_pick "$_cpus" "$2" < /proc/cpuinfo 2>/dev/null
}

# uros_clock_run_line <ceiling MHz, or empty> [second ...]
#
# The summary, from what each second answered -- a number of MHz, or "-" for
# a second with no reading -- so that --self-test can drive it and the log
# keeps every second, not only the ones that answered.
# 🔑 The ceiling is compared with the MEDIAN and not the maximum: one boosted
# second is boost, a run that sat above the ceiling is a ceiling that did not
# hold.  10% for the reason every other threshold in this file uses it.
uros_clock_run_line() {
	_ceil=$1
	shift
	_asked=$#
	_nums=""
	for _t in "$@"; do
		case "$_t" in
		''|*[!0-9]*) ;;
		*) _nums="$_nums $_t" ;;
		esac
	done
	_secs="$_asked seconds"
	[ "$_asked" -eq 1 ] && _secs="1 second"
	if [ "$_asked" -eq 0 ]; then
		echo "not measured: the run ended before the first sample, 1-2 s after qemu started"
		return
	fi
	# shellcheck disable=SC2086
	set -- $_nums
	if [ $# -eq 0 ]; then
		echo "not measured: no reading in $_secs (no qemu thread running, or only the policy's number)"
		return
	fi
	_sorted=$(printf '%s\n' "$@" | sort -n)
	_med=$(printf '%s\n' "$_sorted" | sed -n "$(( ($# + 1) / 2 ))p")
	_max=$(printf '%s\n' "$_sorted" | tail -n 1)
	_line="median ${_med}MHz, max ${_max}MHz, read in $# of $_secs"
	if [ -n "$_ceil" ] && [ $(( _med * 100 )) -gt $(( _ceil * 110 )) ]; then
		_line="$_line -- ABOVE the ${_ceil}MHz ceiling"
	fi
	# Said, because uros_clock_run_moved does not ask below six (#563).
	[ $# -lt 6 ] && _line="$_line; movement not judged under six readings"
	echo "$_line"
}

# ── --self-test: every reading, driven over machines this one is not ──
#
# 🔑 Wired into the build (uros/CMakeLists.txt) instead of left to be typed,
# for #549's reason: three checkers were written to make defects impossible
# and nothing ran any of them.  It boots nothing, touches no hardware and
# costs milliseconds -- it sets the same variables uros_host_state samples
# and reads back the one field they decide.
#
# 🔴 A SAMPLED ROW SAYS SO AND NAMES WHERE IT CAME FROM, and it is not
# invented to please the classifier.  Every other row is a chosen input that
# pins one branch, so that breaking the branch turns a row BAD -- chosen, not
# observed, whatever heading it sits under.  Row 2 of the first table is this
# laptop, byte for
# byte out of sysfs on the day #564 was opened; row 4
# is pavillion, whose eleven runs were taken as the high-clock arm under a
# governor that was pinning them (#544).  A table written to match the code
# tests the code against itself.
#
# 🔑 Row 4 is also the one that settles who is affected, and it settles it by
# MEASUREMENT rather than by naming a driver: on that machine six busy loops
# left the clock at 1397 MHz, which is a thing an active driver's `powersave'
# cannot do.  So the reading it gets here is the reading it always got, and
# nothing recorded there was ever labelled by the false line.
#
# ⚠️ Guarded on $0, because this file is SOURCED: without it run-qemu.sh's own
# first argument would be read as this one's.
case "$0" in
*run-conditions.sh)
	if [ "${1:-}" != --self-test ]; then
		echo "run-conditions.sh is sourced, not run: see the head of it" >&2
		echo "usage: sh run-conditions.sh --self-test" >&2
		exit 2
	fi

	_fails=0
	_total=0
	echo "run-conditions --self-test (#564)"

	# name|_drv|_gov|_avail|_mink|_capk|_boost|_mhz|the effective= it must read
	while IFS='|' read -r _name _drv _gov _avail _mink _capk _boost _mhz _want
	do
		[ -n "$_name" ] || continue
		case "$_name" in \#*) continue ;; esac
		_total=$(( _total + 1 ))
		_eff=
		uros_clock_policy
		if [ "$_eff" = "$_want" ]; then
			echo "  ok    $_name"
		else
			echo "  BAD   $_name"
			echo "        wanted <<$_want>>"
			echo "        read   <<$_eff>>"
			_fails=$(( _fails + 1 ))
		fi
	done <<'EOF'
# an ACTIVE driver: `powersave' is the whole range with a bias
intel_pstate, powersave|intel_pstate|powersave|performance powersave|400000|3900000||1200|3900MHz (the driver scales the range, powersave is its bias)
amd-pstate-epp, powersave (victus, #564)|amd-pstate-epp|powersave|performance powersave|1108930|4280985|1|3703|4280MHz (the driver scales the range, powersave is its bias)
intel_pstate, performance|intel_pstate|performance|performance powersave|400000|3900000||3900|3900MHz
# a PASSIVE one: the core runs a governor and `powersave' is static
pavillion, powersave pinned (#544)|acpi-cpufreq|powersave|conservative ondemand userspace powersave performance schedutil |1400000|3000000|1|1397|1400MHz (governor pins it to the floor)
acpi-cpufreq, ondemand, at rest|acpi-cpufreq|ondemand|conservative ondemand userspace powersave performance schedutil |1400000|3000000|1|2100|3000MHz (boost on: a clock above it is not excluded, #579)
amd-pstate passive, powersave|amd-pstate|powersave|conservative ondemand userspace powersave performance schedutil |1108930|4280985|1|1108|1108MHz (governor pins it to the floor)
# #579: boost and the ceiling, sampled -- pavillion from 246c11ce, victus from
# ~/uros-tests/579-campioni.txt
pavillion, performance, boost over its ceiling (#544)|acpi-cpufreq|performance|conservative ondemand userspace powersave performance schedutil |1400000|3000000|1|3993|unsettled: ceiling 3000MHz, processor at 3993MHz (#579)
victus capped at 1400, the run #579 was opened on|amd-pstate-epp|powersave|performance powersave|1108930|1400000|1|1397|1400MHz (the driver scales the range, powersave is its bias)
victus capped at its nominal 3300, performance|amd-pstate-epp|performance|performance powersave|1108930|3300000|1|3265|3300MHz
# probes, from the kernel's source: passive amd-pstate meets the ceiling the way
# -epp does yet reads as the core's; Intel's acpi-cpufreq without CPPC has its
# ceiling on the turbo entry and turbos past it
amd-pstate passive under a ceiling|amd-pstate|schedutil|conservative ondemand userspace powersave performance schedutil |1108930|1400000|1|1397|1400MHz (boost on: a clock above it is not excluded, #579)
Intel acpi-cpufreq, ceiling on the turbo entry|acpi-cpufreq|ondemand|conservative ondemand userspace powersave performance schedutil |800000|2601000|1|1200|2601MHz (boost on: a clock above it is not excluded, #579)
conservative gets the same words|acpi-cpufreq|conservative|conservative ondemand userspace powersave performance schedutil |1400000|3000000|1|2100|3000MHz (boost on: a clock above it is not excluded, #579)
Intel without HWP: intel_cpufreq, turbo on by no_turbo=0|intel_cpufreq|schedutil|conservative ondemand userspace powersave performance schedutil |800000|3000000|1|2990|3000MHz (boost on: a clock above it is not excluded, #579)
boost on and no ceiling to read|acpi-cpufreq|ondemand|conservative ondemand userspace powersave performance schedutil |1400000||1|2100|?
# probes: no boost to speak of -- switched off, or no boost file at all
acpi-cpufreq, boost off|acpi-cpufreq|ondemand|conservative ondemand userspace powersave performance schedutil |1400000|3000000|0|2990|3000MHz
acpi-cpufreq, no boost file|acpi-cpufreq|ondemand|conservative ondemand userspace powersave performance schedutil |1400000|3000000||2990|3000MHz
# probes: the ceiling is a claim wherever it is read, and 10% is its margin
the processor stands above a driver's ceiling|amd-pstate-epp|powersave|performance powersave|1108930|1400000|1|3703|unsettled: ceiling 1400MHz, processor at 3703MHz (#579) (the driver scales the range, powersave is its bias)
above the ceiling with boost off|acpi-cpufreq|performance|conservative ondemand userspace powersave performance schedutil |1400000|3000000|0|3993|unsettled: ceiling 3000MHz, processor at 3993MHz (#579)
above the ceiling under userspace|acpi-cpufreq|userspace|conservative ondemand userspace powersave performance schedutil |1400000|3000000|1|3993|unsettled: ceiling 3000MHz, processor at 3993MHz (#579) (driver acpi-cpufreq, governor userspace: unknown policy)
above the ceiling where no governors are listed|acpi-cpufreq|performance||1400000|3000000|1|3993|unsettled: ceiling 3000MHz, processor at 3993MHz (#579) (driver acpi-cpufreq, governor performance: unknown policy)
exactly 10% over the ceiling|amd-pstate-epp|performance|performance powersave|1108930|1400000|1|1540|1400MHz
just past 10% over the ceiling|amd-pstate-epp|performance|performance powersave|1108930|1400000|1|1541|unsettled: ceiling 1400MHz, processor at 1541MHz (#579)
no ceiling to hold the sample against|amd-pstate-epp|performance|performance powersave|1108930||1|3000|?
no sample to hold against the ceiling|amd-pstate-epp|performance|performance powersave|1108930|1400000|1|?|1400MHz
# 🔑 the row that refutes repairing this by name: intel_pstate in passive mode
# calls itself intel_cpufreq, and there `powersave' really does pin
intel_cpufreq, powersave|intel_cpufreq|powersave|conservative ondemand userspace powersave performance schedutil |800000|4000000||798|800MHz (governor pins it to the floor)
# the literal and not a prefix of it
a list that starts with those two words|acpi-cpufreq|powersave|performance powersave schedutil |1400000|3000000|1|1397|1400MHz (governor pins it to the floor)
# the floor is a claim, and the field beside it can refute the claim
the processor stands above its own floor|acpi-cpufreq|powersave|conservative ondemand powersave performance schedutil |1108930|4280985|1|3703|unsettled: floor 1108MHz, processor at 3703MHz (#564)
exactly 10% over the floor is still pinned|acpi-cpufreq|powersave|conservative ondemand powersave performance schedutil |1400000|3000000|1|1540|1400MHz (governor pins it to the floor)
just past 10% over the floor is not|acpi-cpufreq|powersave|conservative ondemand powersave performance schedutil |1400000|3000000|1|1541|unsettled: floor 1400MHz, processor at 1541MHz (#564)
# and what is not known is said instead of guessed
powersave with no floor to read|acpi-cpufreq|powersave|conservative ondemand powersave performance schedutil ||3000000||1400|?
a governor with no policy of its own|acpi-cpufreq|userspace|conservative ondemand userspace powersave performance schedutil |1400000|3000000||1400|3000MHz (driver acpi-cpufreq, governor userspace: unknown policy)
the same, with boost on|acpi-cpufreq|userspace|conservative ondemand userspace powersave performance schedutil |1400000|3000000|1|2100|3000MHz (boost on: a clock above it is not excluded, #579) (driver acpi-cpufreq, governor userspace: unknown policy)
a driver that lists no governors|acpi-cpufreq|performance||1400000|3000000|1|2100|3000MHz (driver acpi-cpufreq, governor performance: unknown policy)
a machine that will not say|?|?|||||?|? (driver ?, governor ?: unknown policy)
EOF

	# The measured clock (#579): name|ceiling MHz|what each second answered|the line it must read
	while IFS='|' read -r _name _ceil _secs _want
	do
		[ -n "$_name" ] || continue
		case "$_name" in \#*) continue ;; esac
		_total=$(( _total + 1 ))
		# shellcheck disable=SC2086
		_got=$(uros_clock_run_line "$_ceil" $_secs)
		if [ "$_got" = "$_want" ]; then
			echo "  ok    $_name"
		else
			echo "  BAD   $_name"
			echo "        wanted <<$_want>>"
			echo "        read   <<$_got>>"
			_fails=$(( _fails + 1 ))
		fi
	done <<'EOF'
# sampled: real runs' "clock by sec:" lines, victus on AC, ~/uros-tests/<log>
ceiling 1400 (579-politica-soffitto-1400-172406)|1400|1397 1397 1397 1396 1397 1397 1397 1397 1397 1397 1397 1397 1397 1397 -|median 1397MHz, max 1397MHz, read in 14 of 15 seconds
performance (579-politica-performance-172555)|4280|3940 3967 3926 3983 3946 - - -|median 3946MHz, max 3983MHz, read in 5 of 8 seconds; movement not judged under six readings
powersave, balance_power (579-politica-balance-power-172926)|4280|3893 3985 3927 3981 3998 - - -|median 3981MHz, max 3998MHz, read in 5 of 8 seconds; movement not judged under six readings
# probes
pavillion's two readings (idle 3992, six busy 3918) over its 3000 ceiling|3000|3918 3992|median 3918MHz, max 3992MHz, read in 2 of 2 seconds -- ABOVE the 3000MHz ceiling; movement not judged under six readings
one second of boost is boost, not a ceiling that failed|1400|1397 1397 3700|median 1397MHz, max 3700MHz, read in 3 of 3 seconds; movement not judged under six readings
exactly 10% over, by the median|1400|1540|median 1540MHz, max 1540MHz, read in 1 of 1 second; movement not judged under six readings
just past 10%, by the median|1400|1541|median 1541MHz, max 1541MHz, read in 1 of 1 second -- ABOVE the 1400MHz ceiling; movement not judged under six readings
an even count takes the lower middle|4280|1000 2000 3000 4000|median 2000MHz, max 4000MHz, read in 4 of 4 seconds; movement not judged under six readings
sorted by value, not by text|4280|900 3268 1200|median 1200MHz, max 3268MHz, read in 3 of 3 seconds; movement not judged under six readings
seconds with no reading count as asked, not as samples|4280|- 2096 - 2171 2096|median 2096MHz, max 2171MHz, read in 3 of 5 seconds; movement not judged under six readings
no ceiling, samples still summarised||3268 3269|median 3268MHz, max 3269MHz, read in 2 of 2 seconds; movement not judged under six readings
six readings are judged, so nothing is said about it|4280|3000 3000 3000 3993 3993 3993|median 3000MHz, max 3993MHz, read in 6 of 6 seconds
the run over before the first sample|1400||not measured: the run ended before the first sample, 1-2 s after qemu started
one second asked, no reading|1400|-|not measured: no reading in 1 second (no qemu thread running, or only the policy's number)
seven seconds asked, no reading|1400|- - - - - - -|not measured: no reading in 7 seconds (no qemu thread running, or only the policy's number)
EOF

	# The sampler (#579): name|threads comm@state@core;...|cores core:MHz,...|policy kHz|MHz it must pick
	# Each thread becomes a real /proc/<pid>/task/<tid>/stat line: fields 4-37
	# hold 104-137, field 38 (exit_signal) 17 and field 40 (rt_priority) 0.  A
	# reader one field early lands on core 17, which no row has; one field
	# late lands on core 0, which rows hold as a decoy with another clock.
	# Each core becomes a real /proc/cpuinfo pair.
	while IFS='|' read -r _name _threads _cores _pol _want
	do
		[ -n "$_name" ] || continue
		case "$_name" in \#*) continue ;; esac
		_total=$(( _total + 1 ))
		_stat=$(printf '%s\n' "$_threads" | tr ';' '\n' | awk -F@ 'NF == 3 {
			printf "%d (%s) %s", NR, $1, $2
			for (f = 4; f <= 37; f++) printf " %d", 100 + f
			printf " 17 %s", $3
			for (f = 40; f <= 52; f++) printf " 0"
			printf "\n" }')
		_info=$(printf '%s\n' "$_cores" | tr ',' '\n' | awk -F: 'NF == 2 {
			printf "processor\t: %s\nvendor_id\t: AuthenticAMD\ncpu MHz\t\t: %s\n\n", $1, $2 }')
		_got=$(printf '%s\n' "$_info" |
		       uros_clock_pick "$(printf '%s\n' "$_stat" | uros_clock_cpus)" "$_pol")
		if [ "$_got" = "$_want" ]; then
			echo "  ok    $_name"
		else
			echo "  BAD   $_name"
			echo "        wanted <<$_want>>"
			echo "        read   <<$_got>>"
			_fails=$(( _fails + 1 ))
		fi
	done <<'EOF'
# probes (cores 7 and 11 read as the prototype on victus read them; the decoys are chosen)
two running threads, their cores only|sh@R@7;sh@R@11|0:1676.000,7:2096.155,11:2096.143,5:3867.412|1108930 1400000 4280985|2096
a sleeping thread's core is not the run's|qemu-system-x86@S@3;CPU 0/KVM@R@5|3:3993.000,5:1397.412|1108930 1400000 4280985|1397
a comm with spaces and parentheses|qemu (a) b) c@R@5|5:1397.412,0:3000.001|1108930|1397
core 1 is not core 11|CPU 1/KVM@R@11|1:3900.123,11:1500.456|1108930|1500
the fastest of two, listed first|CPU 0/KVM@R@5;CPU 1/KVM@R@7|5:3867.000,7:1397.412|1108930|3867
the fastest of two, listed last|CPU 0/KVM@R@7;CPU 1/KVM@R@5|7:1397.412,5:3867.000|1108930|3867
a thread blocked in D is not running|worker@D@2;CPU 0/KVM@R@5|2:3900.000,5:1397.412,0:2500.000|1108930|1397
a stopped or dead thread is not running|worker@T@2;other@Z@3;CPU 0/KVM@R@5|2:3900.000,3:3800.000,5:1397.412|1108930|1397
the policy's number is not a reading|CPU 0/KVM@R@3;CPU 1/KVM@R@4|3:1108.930,4:1397.300|1108930 1400000 4280985|1397
only the policy's number: no reading|CPU 0/KVM@R@3|3:1108.930|1108930 1400000 4280985|
one kHz off the policy's number is a reading|CPU 0/KVM@R@3|3:1108.931|1108930 1400000 4280985|1109
a reading inside a longer policy number is a reading|CPU 0/KVM@R@3|3:400.000|1108930 1400000 4280985|400
MHz are rounded, not cut|CPU 0/KVM@R@3|3:1397.612|1108930 1400000 4280985|1398
a policy number floating point would cut a kHz short|CPU 0/KVM@R@3|3:2048.006|2048006|
a table entry is a policy number too (acpi-cpufreq)|CPU 0/KVM@R@2|2:3000.000|1400000 2100000 3000000 4000000|
no thread running: no reading|qemu-system-x86@S@2;CPU 0/KVM@S@6|2:3900.000,6:3901.000|1108930|
EOF

	# The boost switch (#579): name|cpufreq/boost|intel_pstate/no_turbo|reads
	while IFS='|' read -r _name _b _nt _want
	do
		[ -n "$_name" ] || continue
		case "$_name" in \#*) continue ;; esac
		_total=$(( _total + 1 ))
		_got=$(uros_boost_state "$_b" "$_nt")
		if [ "$_got" = "$_want" ]; then
			echo "  ok    $_name"
		else
			echo "  BAD   $_name"
			echo "        wanted <<$_want>>"
			echo "        read   <<$_got>>"
			_fails=$(( _fails + 1 ))
		fi
	done <<'EOF'
victus: the general switch, on|1||1
the general switch, off|0||0
intel_pstate: no general switch, no_turbo=0 is turbo ON||0|1
intel_pstate: no general switch, no_turbo=1 is turbo off||1|0
both present, the general one wins|0|0|0
neither file: not known|||
EOF

	# Did the clock move (#579): name|what each second answered|yes or no
	while IFS='|' read -r _name _secs _want
	do
		[ -n "$_name" ] || continue
		case "$_name" in \#*) continue ;; esac
		_total=$(( _total + 1 ))
		# shellcheck disable=SC2086
		if uros_clock_run_moved $_secs; then _got=yes; else _got=no; fi
		if [ "$_got" = "$_want" ]; then
			echo "  ok    $_name"
		else
			echo "  BAD   $_name"
			echo "        wanted <<$_want>>"
			echo "        read   <<$_got>>"
			_fails=$(( _fails + 1 ))
		fi
	done <<'EOF'
# sampled: 579-politica-performance-172555, which the old test called moved
performance on AC, steady within 1.5%|3940 3967 3926 3983 3946 - - -|no
# sampled, and five readings: not judged (579-politica-balance-power-172926)
balance_power on AC, five readings|3893 3985 3927 3981 3998 - - -|no
# probes
four or five readings with one slow second: not judged|3893 3202 3918 3943 3927|no
four readings, one slow second: not judged|3893 3202 3918 3943|no
the #560 shape: 3000 then 3993|3000 3000 3000 3993 3993 3993|yes
and back down|3993 3993 3993 3000 3000 3000|yes
# sampled: 579-misurato-thread-performance-164122's clock samples
one slow second is not a move|3893 3893 3918 3918 3202 3943 3952|no
# probes
exactly 10% is a move|1000 1000 1000 1100 1100 1100|yes
just under 10% is not|1000 1000 1000 1099 1099 1099|no
seconds with no reading are not readings|1000 - 1000 - 1000 1100 - 1100 1100|yes
three readings: nothing claimed|1000 5000 9000|no
ten readings: the median of five, two slow seconds outvoted|3900 3200 3900 3200 3900 3900 3900 3900 3900 3900|no
eight readings: an even half takes its lower middle|1000 1000 1000 1000 1000 1000 1100 1100|no
seven readings: the middle one belongs to neither half|1000 1000 1000 1000 1000 1100 1100|yes
ten readings: two slow seconds in the second half outvoted|3900 3900 3900 3900 3900 3900 3200 3900 3200 3900|no
ten readings: halves split at the middle, not at three|1000 1000 1000 1000 1000 1100 1100 1100 1000 1000|yes
seven readings: the middle one is not the first half's either|1000 1100 1100 1000 1100 1100 1100|no
eight readings: the first half's lower middle too|1000 1000 1200 1200 1000 1000 1000 1000|no
below 1000 MHz the sort is numeric, not by text|700 800 1000 800 800 800|no
and in the second half|800 800 800 700 800 1000|no
and in the second half, with 900 among 1000s|1000 1000 1000 900 1000 1100|no
five readings: nothing claimed however far apart|1000 1000 5000 9000 9000|no
a slow second in each half is outvoted|3900 3200 3900 3900 3900 3200|no
halves out of order still give their median|3900 3200 3950 3900 3905 3200|no
one fast second in the first half is outvoted|4500 3900 3900 3900 3900 3900|no
one fast second in the second half is outvoted|3900 3900 3900 3900 3900 4500|no
a second half out of order, a slow second in its middle|3900 3900 3900 3905 3200 3950|no
EOF

	# The fallback note (#579): name|scaling_available_governors|table 1/0|note
	while IFS='|' read -r _name _avail _table _want
	do
		[ -n "$_name" ] || continue
		case "$_name" in \#*) continue ;; esac
		_total=$(( _total + 1 ))
		_got=$(uros_clock_fallback_note "$_avail" "$_table")
		if [ "$_got" = "$_want" ]; then
			echo "  ok    $_name"
		else
			echo "  BAD   $_name"
			echo "        wanted <<$_want>>"
			echo "        read   <<$_got>>"
			_fails=$(( _fails + 1 ))
		fi
	done <<'EOF'
victus, amd-pstate-epp: its fallback is scaling_min_freq|performance powersave|0|
acpi-cpufreq: its fallback is a table entry|conservative ondemand userspace powersave performance schedutil|1|
amd-pstate passive, intel_cpufreq: no table|conservative ondemand userspace powersave performance schedutil|0|; on this driver a stale core's fallback can be a number no file states, and may be counted
a list that starts with those two words is the core's|performance powersave schedutil|0|; on this driver a stale core's fallback can be a number no file states, and may be counted
no governors to read|||
EOF

	# The policy numbers (#579): two sysfs trees written here and read back.
	# 🔑 Made rather than described, because uros_clock_policy_khz's subject
	# is which FILES count, and only files can show a glob, an exclusion or a
	# sort gone wrong.
	_tree=$(mktemp -d "${TMPDIR:-/tmp}/run-conditions.XXXXXX") || _tree=
	if [ -z "$_tree" ] || [ ! -d "$_tree" ]; then
		echo "run-conditions --self-test: cannot make a scratch directory under ${TMPDIR:-/tmp}; the policy-number rows were not run" >&2
		exit 2
	fi
	mkdir -p "$_tree/a/cpu0/cpufreq" "$_tree/a/cpu11/cpufreq" "$_tree/b/cpu0/cpufreq" \
		 "$_tree/b/cpu11/cpufreq"
	_w() { printf '%s\n' "$2" > "$_tree/$1"; }
	# a: victus's cpu0 as sysfs has it, the two counters among them, and an
	# eleventh core whose ceiling only it states
	_w a/cpu0/cpufreq/scaling_min_freq 1108930
	_w a/cpu0/cpufreq/scaling_max_freq 1400000
	_w a/cpu0/cpufreq/cpuinfo_min_freq 412625
	_w a/cpu0/cpufreq/cpuinfo_max_freq 4280985
	_w a/cpu0/cpufreq/amd_pstate_max_freq 4280985
	_w a/cpu0/cpufreq/amd_pstate_lowest_nonlinear_freq 1108930
	_w a/cpu0/cpufreq/cpuinfo_avg_freq 1397371
	_w a/cpu0/cpufreq/scaling_cur_freq 1397425
	_w a/cpu0/cpufreq/scaling_setspeed '<unsupported>'
	_w a/cpu11/cpufreq/scaling_max_freq 2900000
	# b: acpi-cpufreq's table, and the request it reads as its current clock
	_w b/cpu0/cpufreq/scaling_available_frequencies '3000000 2100000 1400000 '
	_w b/cpu0/cpufreq/scaling_min_freq 1400000
	_w b/cpu0/cpufreq/scaling_max_freq 3000000
	_w b/cpu0/cpufreq/cpuinfo_max_freq 4000000
	_w b/cpu0/cpufreq/cpuinfo_cur_freq 2345678
	_w b/cpu0/cpufreq/base_frequency 2600000
	_w b/cpu0/cpufreq/scaling_setspeed 2345000
	_w b/cpu11/cpufreq/scaling_setspeed 1850000
	while IFS='|' read -r _name _root _want
	do
		[ -n "$_name" ] || continue
		case "$_name" in \#*) continue ;; esac
		_total=$(( _total + 1 ))
		_got=$(uros_clock_policy_khz "$_tree/$_root" | tr '\n' ' ')
		if [ "$_got" = "$_want" ]; then
			echo "  ok    $_name"
		else
			echo "  BAD   $_name"
			echo "        wanted <<$_want>>"
			echo "        read   <<$_got>>"
			_fails=$(( _fails + 1 ))
		fi
	done <<'EOF'
victus: the policy's numbers, not its counters, every core, in order|a|412625 1108930 1400000 2900000 4280985 
under userspace: the table, base_frequency, every core's scaling_setspeed, not the request|b|1400000 1850000 2100000 2345000 2600000 3000000 4000000 
no cpufreq at all|none|
EOF

	# The tree the image was made from (#587): a repository made here, put
	# in the states a working tree is found in, and read back.  Made and not
	# described, for the policy numbers' reason: the subject is what git says
	# about files.  The commit and the blobs are asked of git here, the sources
	# mark is left out of the comparison: what a row pins is which paths are
	# said, and how.
	_tt() {	# <row> <wanted> <read>
		_total=$(( _total + 1 ))
		if [ "$3" = "$2" ]; then
			echo "  ok    $1"
		else
			echo "  BAD   $1"
			echo "        wanted <<$2>>"
			echo "        read   <<$3>>"
			_fails=$(( _fails + 1 ))
		fi
	}
	if ! command -v git > /dev/null 2>&1; then
		echo "  --    the tree rows (#587): no git here -- NOT ASKED"
	else
		_r=$_tree/repo
		_g() {
			git -C "$_r" -c user.name=self-test -c user.email=self-test@localhost \
				-c commit.gpgsign=false -c core.hooksPath=/dev/null "$@"
		}
		mkdir -p "$_r/uros/sub" "$_tree/build"
		git init -q "$_r" && _g checkout -q -b selftest
		echo one > "$_r/uros/kept.c"
		echo two > "$_r/uros/gone.c"
		_g add -A && _g commit -q -m one
		echo "CMAKE_HOME_DIRECTORY:INTERNAL=$_r/uros" > "$_tree/build/CMakeCache.txt"
		_c=$(_g rev-parse HEAD)
		_tt "the tree is the one the build directory was configured from, at its top" \
			"$_r" "$(uros_tree_of "$_tree/build")"
		_tt "a directory never configured names no tree, and says so" \
			"status 1, nothing" "$(_o=$(uros_tree_of "$_tree"); echo "status $?, ${_o:-nothing}")"
		_f0=$(uros_tree_files "$_r")
		_tt "a tree as committed" \
			"$_r at $(printf '%.8s' "$_c") (selftest), as committed" "$(uros_tree_line "$_r" "$_f0")"
		# Under set -e, as both harnesses call them: a function that
		# trips it leaves its row empty.
		_tt "under set -e, as the harnesses run: a clean tree is named" \
			"$_r at $(printf '%.8s' "$_c") (selftest), as committed" \
			"$(set -e; uros_tree_open "$_tree/build" "$_r"; echo "$UROS_TREE_LINE")"
		_tt "under set -e: the looks, the field and no warning, on a clean tree" \
			"unchanged while the image was made, and when the run ended|" \
			"$(set -e; uros_tree_open "$_tree/build" "$_r"; _i=$(uros_tree_look)
			   _e=$(uros_tree_look); echo "$(uros_tree_since "$_i" "$_e")|$(uros_tree_warnings "$_i" "$_e")")"
		_tt "under set -e: a directory never configured" \
			"not named: $_tree has no CMakeCache.txt to say which sources it compiles" \
			"$(set -e; uros_tree_open "$_tree" "$_r"; echo "$UROS_TREE_LINE")"
		# Nothing written: a touched file leaves the index's record of it
		# stale, and a git status free to take index.lock rewrites the
		# index.  The control is that git status, after the look: where it
		# is not seen writing either, the row cannot ask, and says so.
		touch "$_r/uros/kept.c"
		: > "$_tree/ref"
		uros_tree_files "$_r" > /dev/null
		_w1=$(find "$_r/.git/index" -newer "$_tree/ref")
		git -C "$_r" status --porcelain > /dev/null
		_w2=$(find "$_r/.git/index" -newer "$_tree/ref")
		if [ -z "$_w2" ]; then
			echo "  --    a look writes nothing: git status is not seen writing here either -- NOT ASKED"
		else
			_tt "a look writes nothing to the repository, where git status does" "" "$_w1"
		fi
		echo changed >> "$_r/uros/kept.c"
		rm "$_r/uros/gone.c"
		echo staged > "$_r/uros/st.c"
		_g add uros/st.c
		echo new > "$_r/uros/sub/new.c"
		_f1=$(uros_tree_files "$_r")
		_tt "each path that differs: changed, gone, staged, untracked in a new directory" \
			"HEAD $_c
 D - uros/gone.c
 M $(_g hash-object uros/kept.c) uros/kept.c
A  $(_g hash-object uros/st.c) uros/st.c
?? $(_g hash-object uros/sub/new.c) uros/sub/new.c" "$_f1"
		_tt "the line names them, with git's letters and a mark of the whole state" \
			"$_r at $(printf '%.8s' "$_c") (selftest), with 4 paths changed from it: D uros/gone.c, M uros/kept.c, A uros/st.c, ?? uros/sub/new.c; sources <mark>" \
			"$(uros_tree_line "$_r" "$_f1" | sed 's/; sources [0-9a-f]\{12\}$/; sources <mark>/')"
		_tt "under set -e: the same tree, the same line" \
			"$_r at $(printf '%.8s' "$_c") (selftest), with 4 paths changed from it: D uros/gone.c, M uros/kept.c, A uros/st.c, ?? uros/sub/new.c; sources <mark>" \
			"$(set -e; uros_tree_open "$_tree/build" "$_r"
			   echo "$UROS_TREE_LINE" | sed 's/; sources [0-9a-f]\{12\}$/; sources <mark>/')"
		_tt "a tree that did not move is not said to have moved" \
			"status 1, nothing" "$(_o=$(uros_tree_moved "$_f1" "$_f1"); echo "status $?, ${_o:-nothing}")"
		echo again >> "$_r/uros/sub/new.c"
		_f2=$(uros_tree_files "$_r")
		_tt "a second edit to a path already changed is a move" \
			"uros/sub/new.c" "$(uros_tree_moved "$_f1" "$_f2")"
		_g add -A && _g commit -q -m two
		_f3=$(uros_tree_files "$_r")
		_tt "a commit made during the run: the commit, and every path it took in" \
			"the commit, uros/gone.c, uros/kept.c, uros/st.c, uros/sub/new.c" "$(uros_tree_moved "$_f2" "$_f3")"
		mkdir "$_r/uros/many"
		_i=1
		_named=
		_moved=
		while [ "$_i" -le 25 ]; do
			_p=uros/many/f$(printf '%02d' "$_i").c
			echo "$_i" > "$_r/$_p"
			if [ "$_i" -le 20 ]; then
				_named="$_named${_named:+, }?? $_p"
				_moved="$_moved${_moved:+, }$_p"
			fi
			_i=$(( _i + 1 ))
		done
		_f4=$(uros_tree_files "$_r")
		_tt "twenty paths named at most, and how many more" \
			"$_r at $(printf '%.8s' "$(_g rev-parse HEAD)") (selftest), with 25 paths changed from it: $_named, and 5 more; sources <mark>" \
			"$(uros_tree_line "$_r" "$_f4" | sed 's/; sources [0-9a-f]\{12\}$/; sources <mark>/')"
		_tt "and twenty moved at most" \
			"$_moved, and 5 more" "$(uros_tree_moved "$_f3" "$_f4")"
		rm -r "$_r/uros/many"
		_g checkout -q --detach
		_tt "a detached checkout says so" \
			"$_r at $(printf '%.8s' "$(_g rev-parse HEAD)") (detached), as committed" \
			"$(uros_tree_line "$_r" "$(uros_tree_files "$_r")")"
		_tt "outside a git checkout there are no files to list" \
			"status 1" "$(uros_tree_files "$_tree/build" > /dev/null; echo "status $?")"

		# The three looks: uros_tree_open on the repository above, then
		# the two later looks as chosen listings -- what since and
		# warnings compare is text.
		uros_tree_open "$_tree/build" "$_r"
		_tt "the harness in the image's own tree is not named apart" \
			"" "$UROS_HARNESS_LINE"
		uros_tree_open "$_tree/build" "$_tree/build"
		_tt "a harness from elsewhere is named, with what it is" \
			"$_tree/build, not a git checkout" "$UROS_HARNESS_LINE"
		_a=$UROS_TREE_AT_BUILD
		_b="$_a
?? 0123 uros/during-build.c"
		_e="$_b
?? 4567 uros/after-image.c"
		_tt "still while the image was made and after it" \
			"unchanged while the image was made, and when the run ended" \
			"$(uros_tree_since "$_a" "$_a")"
		_tt "a harness that execs qemu says it could not look again" \
			"unchanged while the image was made; not looked at once qemu runs (this harness execs qemu)" \
			"$(uros_tree_since "$_a" execs)"
		_tt "moved while the image was made and after it, each said apart" \
			"CHANGED while the image was made, in uros/during-build.c; CHANGED after it, by the end of the run, in uros/after-image.c" \
			"$(uros_tree_since "$_b" "$_e")"
		_tt "no look at the end" \
			"unchanged while the image was made; not looked at when the run ended: git gave no state of it" \
			"$(uros_tree_since "$_a" "")"
		_tt "no look once the image was made" \
			"not looked at again: git gave no state of it once the image was made" \
			"$(uros_tree_since "" "$_a")"
		_tt "a warning for each move, the build's first, and no path in either" \
			"  ⚠️ THE TREE CHANGED WHILE THIS IMAGE WAS MADE — it may hold either state of what \"tree since:\" names
  ⚠️ THE TREE CHANGED DURING THIS RUN, after its image was made — the next run will not boot what this one did" \
			"$(uros_tree_warnings "$_b" "$_e")"
		_tt "no warning for a tree that held still" \
			"" "$(uros_tree_warnings "$_a" "$_a")"
		_tt "under exec, the build's warning alone" \
			"  ⚠️ THE TREE CHANGED WHILE THIS IMAGE WAS MADE — it may hold either state of what \"tree since:\" names" \
			"$(uros_tree_warnings "$_b" execs)"
		UROS_TREE_AT_BUILD=
		_tt "no first look: nothing after it is claimed" \
			"not looked at again: no state of it was taken" \
			"$(uros_tree_since "$_a" "$_a")"
		_tt "no first look: no warning either" \
			"" "$(uros_tree_warnings "$_b" "$_e")"
	fi
	# The images of the disks on the board (#1125), and the ext2 on them.
	_tt "each disk's image, whatever the order, and no CD, no unnamed drive" \
		"/a/boot.img /a/one.img /a/bad.img" \
		"$(uros_board_images -cdrom /a/cd.iso \
			-drive file=/a/boot.img,if=none,id=v0,format=raw \
			-device virtio-blk-pci,drive=v0 \
			-device ich9-ahci,id=ahci0 \
			-drive id=d0,file=/a/one.img,if=none \
			-device ide-hd,drive=d0,bus=ahci0.0 \
			-drive file=blkdebug:/a/rules.conf:/a/bad.img,if=none,id=d1 \
			-device ide-hd,bus=ahci0.1,drive=d1 \
			-drive file=/a/cd.img,if=none,id=c0 \
			-device ide-cd,drive=c0,bus=ahci0.2 | paste -sd ' ' -)"
	# The build's flavour (#1117): caches and logs written here and read
	# back, for uros_build_flavour's subject is a file and uros_log_flavour's
	# which lines of a log count.
	mkdir -p "$_tree/fl-release" "$_tree/fl-development" "$_tree/fl-unnamed" "$_tree/fl-none"
	echo 'UROS_KERNEL_FLAVOR:STRING=release' > "$_tree/fl-release/CMakeCache.txt"
	echo 'UROS_KERNEL_FLAVOR:STRING=development' > "$_tree/fl-development/CMakeCache.txt"
	echo 'CMAKE_BUILD_TYPE:STRING=Release' > "$_tree/fl-unnamed/CMakeCache.txt"
	_tt "a release build's cache: release, and where it was read" \
		"release, UROS_KERNEL_FLAVOR in the build's cache (#485)" \
		"$(uros_build_flavour "$_tree/fl-release")"
	_tt "a development build's cache: development" \
		"development, UROS_KERNEL_FLAVOR in the build's cache (#485)" \
		"$(uros_build_flavour "$_tree/fl-development")"
	_tt "a cache that names no flavour: the default, said to be one" \
		"development, the default: the build's cache names no UROS_KERNEL_FLAVOR (#485)" \
		"$(uros_build_flavour "$_tree/fl-unnamed")"
	_tt "no cache at all: the same" \
		"development, the default: the build's cache names no UROS_KERNEL_FLAVOR (#485)" \
		"$(uros_build_flavour "$_tree/fl-none")"
	printf '%s\n' 'state_test: PASS' '=== run conditions (#516) ===' '  target:       x86-64' \
		"  flavour:      $(uros_build_flavour "$_tree/fl-release")" \
		'=== end run conditions ===' > "$_tree/fl-said.log"
	printf '%s\n' '  flavour:      release, a line of the guest and not the record' \
		'=== run conditions (#516) ===' '  target:       x86-64' \
		'=== end run conditions ===' > "$_tree/fl-guest.log"
	printf '%s\n' '=== run conditions (#516) ===' '  target:       x86-64' \
		'=== end run conditions ===' > "$_tree/fl-old.log"
	_tt "conditions that say it: its first word" \
		"release" "$(uros_log_flavour "$_tree/fl-said.log" || true)"
	_tt "the same field outside the block is no record" \
		"" "$(uros_log_flavour "$_tree/fl-guest.log" || true)"
	_tt "conditions from before #1117: nothing, and status 1" \
		"1" "$(uros_log_flavour "$_tree/fl-old.log" > /dev/null || echo $?)"
	rm -rf "$_tree"

	if [ "$_fails" -gt 0 ]; then
		echo "run-conditions --self-test: $_fails of $_total read otherwise"
		exit 1
	fi
	echo "run-conditions --self-test: all $_total read as expected"
	exit 0
	;;
esac
