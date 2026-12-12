#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# ablations-in-slots.sh -- many ablations at once, each in slots of its own
# (#1130).
#
# ablate.sh boots the two arms of an ablation side by side when it is given two
# slots (UROS_ABLATE_SLOTS).  This boots several ablations at once, each given
# a pair of slots out of the processors it may use, and starts the next as soon
# as an earlier one gives its processors back.  A boot here is read for a line,
# never for a time.
#
# Processors are taken a physical core at a time, both hyperthreads of a core
# together, and of one kind for both arms of an ablation: on a machine with
# performance and efficiency cores (/sys/devices/cpu_core/cpus and
# /sys/devices/cpu_atom/cpus) the two arms are both on one kind, so that the
# two trees race on cores alike.  Performance cores are given first.  An arm
# gets as many cores as its run's -smp asks (--per-arm auto) or as --per-arm
# says, and the whole of an ablation's ablate.sh, its builds too, is pinned to
# its two slots' processors, so that its compiles do not take the processors
# another ablation boots on.
#
# An ablation whose boots are not run-x86_64.sh's -- a Screen: or Script:
# patch, or one with Measure: -- as ablate.sh's plan says, or one asking more
# cores than any kind of the machine has, is booted after the others, alone,
# with the machine to itself.
#
# Usage: ablations-in-slots.sh [--cores LIST] [--per-arm N|auto] [--jobs N]
#                              [--boots N] [--accel LIST] --out DIR SPEC...
#   SPEC        NAME[@REFERENCE][%BOOTS]: ablations/NAME.patch, over the
#               reference build REFERENCE (default UROS_ABLATE_REF_BUILD),
#               with BOOTS boots per accelerator and arm (default --boots);
#               NAME may be a patch's path, ending in .patch, and its output is
#               then named after the file
#   --cores     the processors it may use, as taskset reads a list (default
#               every processor online)
#   --per-arm   physical cores per arm (default auto: the run's -smp, or 1)
#   --jobs      ablations at once at most (default as many as fit)
#   --boots     boots per accelerator and arm (default 2)
#   --accel     accelerators (default tcg,kvm)
#   --out DIR   NAME.out for each ablation; one line each on standard output
#
# Exit status: 0 every ablation's ablate.sh exited 0 · 1 one did not · 2 the
# command line, or no processor to give · 130 stopped by a signal, the ablate.sh
# in flight stopped and the others not begun.
set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
CORES="" PERARM=auto JOBS=0 BOOTS=2 ACCEL=tcg,kvm OUT=""
usage() {
	sed -n '/^# Usage:/,/^# Exit status/p' "$0" | sed '$d; s/^# \{0,1\}//' >&2
	exit 2
}
while [ $# -gt 0 ]; do
	case $1 in
	--cores)	CORES=${2:-}; shift 2 ;;
	--per-arm)	PERARM=${2:-}; shift 2 ;;
	--jobs)		JOBS=${2:-}; shift 2 ;;
	--boots)	BOOTS=${2:-}; shift 2 ;;
	--accel)	ACCEL=${2:-}; shift 2 ;;
	--out)		OUT=${2:-}; shift 2 ;;
	--)		shift; break ;;
	-*)		usage ;;
	*)		break ;;
	esac
done
[ -n "$OUT" ] && [ $# -gt 0 ] || usage
[[ $PERARM =~ ^(auto|[1-9][0-9]*)$ ]] || usage
[[ $JOBS =~ ^[0-9]+$ ]] && [[ $BOOTS =~ ^[1-9][0-9]*$ ]] || usage
mkdir -p "$OUT"
say() { echo "ablations-in-slots: $*"; }

# ── The processors, by physical core and by kind ─────────────────────────
expand() {	# LIST: one processor a line
	local part
	for part in ${1//,/ }; do
		case $part in
		*-*)	seq "${part%-*}" "${part#*-}" ;;
		*)	echo "$part" ;;
		esac
	done
}
ONLINE=$(expand "$(cat /sys/devices/system/cpu/online)")
if [ -n "$CORES" ]; then
	ASKED=$(expand "$CORES")
else
	ASKED=$ONLINE
fi
ALLOWED=$(grep -Fxf <(echo "$ONLINE") <(echo "$ASKED") | sort -nu)
[ -n "$ALLOWED" ] || { say "no processor online among --cores $CORES"; exit 2; }
PCPUS=$([ -r /sys/devices/cpu_core/cpus ] && expand "$(cat /sys/devices/cpu_core/cpus)")
ECPUS=$([ -r /sys/devices/cpu_atom/cpus ] && expand "$(cat /sys/devices/cpu_atom/cpus)")
kind_of() {	# CPU: p, e, or c on a machine of one kind
	if grep -qx "$1" <<< "$PCPUS"; then echo p
	elif grep -qx "$1" <<< "$ECPUS"; then echo e
	else echo c
	fi
}
# A core: its processors among those allowed, joined by commas.
declare -A FREE=() TOTAL=()
seen=" "
for c in $ALLOWED; do
	case $seen in *" $c "*) continue ;; esac
	sib=$(cat "/sys/devices/system/cpu/cpu$c/topology/thread_siblings_list" 2>/dev/null || echo "$c")
	core=$(grep -Fxf <(echo "$ALLOWED") <(expand "$sib") | sort -n | paste -sd, -)
	for s in ${core//,/ }; do seen="$seen$s "; done
	k=$(kind_of "$c")
	FREE[$k]="${FREE[$k]:-}${FREE[$k]:+ }$core"
	TOTAL[$k]=$(( ${TOTAL[$k]:-0} + 1 ))
done
for k in p e c; do
	[ -z "${TOTAL[$k]:-}" ] || say "kind $k: ${TOTAL[$k]} core(s): ${FREE[$k]}"
done

# ── The ablations: which boot in slots, and how many cores an arm wants ──
NAMES=() PATCHES=() REFS=() NBS=() NEEDS=() SLOTTED=() ALONE=()
for spec in "$@"; do
	name=${spec%%[@%]*}
	case $name in
	*.patch)	patch=$name
			case $patch in /*) ;; *) patch=$PWD/$patch ;; esac
			name=$(basename "$patch" .patch) ;;
	*)		patch=ablations/$name.patch ;;
	esac
	ref=${UROS_ABLATE_REF_BUILD:-}
	case $spec in *@*) ref=${spec#*@}; ref=${ref%%%*} ;; esac
	nb=$BOOTS
	case $spec in *%*) nb=${spec##*%} ;; esac
	i=${#NAMES[@]}
	NAMES+=("$name") PATCHES+=("$patch") REFS+=("$ref") NBS+=("$nb")
	plan=$(cd "$REPO" && UROS_ABLATE_REF_BUILD="$ref" UROS_ABLATE_SLOTS="probe-a:0 probe-b:0" \
		scripts/ablate.sh --plan --ab --boots "$nb" --accel "$ACCEL" "$patch" 2>&1)
	smp=$(sed -n 's/^ablate: plan: run-x86_64.sh is given: .*-smp \([0-9][0-9]*\).*/\1/p' <<< "$plan" | head -n 1)
	need=$PERARM
	[ "$need" != auto ] || need=${smp:-1}
	NEEDS+=("$need")
	fits=""
	for k in p e c; do
		[ $(( 2 * need )) -le "${TOTAL[$k]:-0}" ] && fits=1
	done
	if grep -q '^ablate: plan: the arms of each pair boot side by side' <<< "$plan" && [ -n "$fits" ]; then
		SLOTTED+=("$i")
	else
		why=$(sed -n 's/^ablate: plan: the slots given are not used: \(.*\) (#1130)$/\1/p' <<< "$plan")
		[ -n "$why" ] || [ -n "$fits" ] || why="$need core(s) an arm, more than half of any kind"
		[ -n "$why" ] || why=$(tail -n 1 <<< "$plan")
		ALONE+=("$i")
		say "$name: alone, after the others -- $why"
	fi
done

# ── Side by side ─────────────────────────────────────────────────────────
declare -A JOB_IDX=() JOB_KIND=() JOB_CORES=() JOB_START=()
RESULTS=()
worst=0
take() {	# KIND N: the first N free cores of KIND, taken, in TAKEN -- not in a
	# substitution, whose subshell would take them from a copy of the pool
	local k=$1 n=$2 list
	read -r -a list <<< "${FREE[$k]:-}"
	TAKEN="${list[*]:0:n}"
	FREE[$k]="${list[*]:n}"
}
report() {	# IDX RC SECONDS WHERE
	local i=$1 rc=$2 secs=$3 where=$4 out="$OUT/${NAMES[$1]}.out"
	[ "$rc" = 0 ] || worst=1
	RESULTS+=("${NAMES[i]}: rc=$rc $(grep -a -E 'caught [0-9]+ of|passed [0-9]+ of|NO LONGER|does not|refus|stopped by' "$out" | tr '\n' ' ')($where, ${secs} s)")
	say "${RESULTS[${#RESULTS[@]}-1]}"
}
# A stop -- SIGTERM, SIGINT or SIGHUP -- is passed on to every ablate.sh in
# flight, each of which stops where it is (#951), and no other is begun: the
# loop below waits for those in flight, the ones alone are not started, and
# the run exits 130 once it has said so.  The trap killed the jobs and went
# on, and the loop of the ones alone, each in the foreground, ran its trap
# only once that ablate.sh had ended by itself, and began the next (11/12, a
# giro stopped on OMEGA went on to two more ablations).
STOP=""
trap 'STOP=1; kill -TERM $(jobs -p) 2>/dev/null' TERM INT HUP
pending=("${SLOTTED[@]}")
running=0
while [ ${#pending[@]} -gt 0 ] || [ $running -gt 0 ]; do
	[ -z "$STOP" ] || pending=()
	left=()
	for i in "${pending[@]}"; do
		if [ "$JOBS" != 0 ] && [ $running -ge "$JOBS" ]; then
			left+=("$i")
			continue
		fi
		need=${NEEDS[i]}
		placed=""
		for k in p e c; do
			read -r -a free <<< "${FREE[$k]:-}"
			[ ${#free[@]} -ge $(( 2 * need )) ] || continue
			take "$k" "$need"
			a=$TAKEN
			take "$k" "$need"
			b=$TAKEN
			ca=${a// /,} cb=${b// /,}
			(cd "$REPO" && exec taskset -c "$ca,$cb" env UROS_ABLATE_SLOTS="s${i}a:$ca s${i}b:$cb" \
				UROS_ABLATE_REF_BUILD="${REFS[i]}" scripts/ablate.sh --ab --boots "${NBS[i]}" --accel "$ACCEL" \
				"${PATCHES[i]}") > "$OUT/${NAMES[i]}.out" 2>&1 < /dev/null &
			JOB_IDX[$!]=$i JOB_KIND[$!]=$k JOB_CORES[$!]="$a $b" JOB_START[$!]=$SECONDS
			running=$((running + 1))
			say "${NAMES[i]}: started on $k cores, arms on $ca and $cb"
			placed=1
			break
		done
		[ -n "$placed" ] || left+=("$i")
	done
	pending=("${left[@]}")
	if [ $running -gt 0 ]; then
		pid=""
		wait -n -p pid
		rc=$?
		[ -n "$pid" ] || continue
		i=${JOB_IDX[$pid]}
		k=${JOB_KIND[$pid]}
		FREE[$k]="${FREE[$k]:-}${FREE[$k]:+ }${JOB_CORES[$pid]}"
		running=$((running - 1))
		report "$i" "$rc" $((SECONDS - JOB_START[$pid])) "side by side on $k cores ${JOB_CORES[$pid]// /,}"
	fi
done

# ── Alone ────────────────────────────────────────────────────────────────
# Each a job waited for, so that a stop's trap runs during it; its status is
# then the next wait's.
for i in "${ALONE[@]}"; do
	[ -z "$STOP" ] || break
	start=$SECONDS
	(cd "$REPO" && exec env UROS_ABLATE_REF_BUILD="${REFS[i]}" scripts/ablate.sh --ab --boots "${NBS[i]}" \
		--accel "$ACCEL" "${PATCHES[i]}") > "$OUT/${NAMES[i]}.out" 2>&1 < /dev/null &
	job=$!
	wait "$job"
	rc=$?
	if [ -n "$STOP" ] && [ $rc -gt 128 ]; then
		wait "$job"
		rc=$?
	fi
	report "$i" "$rc" $((SECONDS - start)) "alone"
done
if [ -n "$STOP" ]; then
	say "stopped by a signal: ${#RESULTS[@]} of ${#NAMES[@]} ablation(s) said, the others not begun, in ${SECONDS} s"
	exit 130
fi
say "${#RESULTS[@]} ablation(s), $(( ${#SLOTTED[@]} )) side by side and ${#ALONE[@]} alone, in ${SECONDS} s"
exit $worst
