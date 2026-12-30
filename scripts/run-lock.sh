# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# run-lock.sh -- the lock every x86-64 run shares, for the shell tools that
# boot a machine beside run-x86_64.sh (#1120), as run_lock.py has it for the
# Python ones and says why (#618).  Sourced, not run.
#
# It is a directory, made by mkdir and removed by rmdir.  It is taken before
# anything of the run is made, and given back only while it is still the one
# that this run made: one removed by hand and taken again is another run's.
#
#	run_lock_take WHO || exit 2	this run's lock, or 1 after saying as WHO
#					that another run has it
#	run_lock_give_back		once the run's qemu has gone; nothing
#					where no lock was taken
#
# The caller gives it back from a trap on EXIT, set before it takes it, with
# HUP, INT and TERM ending the script so that the trap runs:
# run_lock_ends_with FUNCTION sets both.

RUN_LOCK=/tmp/uros-x86_64-run.lock
RUN_LOCK_ID=
RUN_LOCK_WHO=

_run_lock_id() {
	LC_ALL=C stat -c '%d:%i:%.9Z' "$RUN_LOCK" 2>/dev/null || true
}

run_lock_take() {	# WHO
	RUN_LOCK_WHO=$1
	if ! mkdir "$RUN_LOCK" 2>/dev/null; then
		echo "$1: another x86-64 run is in flight ($RUN_LOCK) — refusing to interleave" >&2
		return 1
	fi
	RUN_LOCK_ID=$(_run_lock_id)
	# #1130: and no run in a slot beside it -- asked once the lock is held, as
	# run-x86_64.sh asks, so that the two kinds of run never both go.
	for _rl_slot in "$RUN_LOCK".slot-*; do
		[ -d "$_rl_slot" ] || continue
		run_lock_give_back
		echo "$1: a run in a slot is in flight ($_rl_slot) — refusing to take the machine" >&2
		return 1
	done
	return 0
}

run_lock_give_back() {
	[ -n "$RUN_LOCK_ID" ] || return 0
	if [ "$(_run_lock_id)" = "$RUN_LOCK_ID" ]; then
		rmdir "$RUN_LOCK" 2>/dev/null || true
	else
		echo "$RUN_LOCK_WHO: the lock was not this run's any more when it ended ($RUN_LOCK): left as it is" >&2
	fi
	RUN_LOCK_ID=
	return 0
}

# FUNCTION, which stops the run's qemu and calls run_lock_give_back(), at the
# script's end however it comes.  With the three signals ignored in there: a
# second one, as systemctl sends, would end the script half-way (#801).
run_lock_ends_with() {	# FUNCTION
	# shellcheck disable=SC2064
	trap "trap '' HUP INT TERM; $1" EXIT
	trap 'exit 129' HUP
	trap 'exit 130' INT
	trap 'exit 143' TERM
}
