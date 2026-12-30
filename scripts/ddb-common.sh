# Shared mechanics for the ddb harnesses (#428).  Sourced, not run, once REPO
# is set.
#
# The callers set LOG (the file QEMU's console is being written to), then
# iso_for_entry() makes the image and boot_iso() starts it: Q is the QEMU
# process id and file descriptor 3 the write end of its input fifo.
#
# ── One build, and one machine at a time (#1120) ──────────────────────────
#
# Every harness here had a qemu line of its own.  The image was made in
# uros/build-x86_64 and ddb-user-address.sh booted UROS_BUILD_DIR's, which
# nothing had made for the entry it asks; the others knew of no other build.
# And none took the lock that every x86-64 run shares, so that one of them and
# a run-x86_64.sh measured each other.  So the build is said here, once;
# iso_for_entry() takes the lock before it makes anything, and the machine, its
# fifo and the lock are given back by end_boot(), which the harness calls when
# it has asked all it had to, and which its end calls however it comes.
BUILD=${UROS_BUILD_DIR:-$REPO/uros/build-x86_64}
. "$(dirname "$0")/run-lock.sh"
Q=
IN=

# boot_iso [QEMU OPTION...]: the image that iso_for_entry() made, its console
# in $LOG, what is written to fd 3 typed at it.
boot_iso() {
	IN=$(mktemp -u /tmp/uros-ddb-in.XXXXXX)
	mkfifo "$IN"
	: > "$LOG"
	qemu-system-x86_64 "$@" -cpu max -smp 4 -cdrom "$BUILD/uros-x86_64.iso" \
		-nographic -serial mon:stdio -no-reboot < "$IN" > "$LOG" 2>&1 &
	Q=$!
	exec 3>"$IN"
}

end_boot() {
	if [ -n "$Q" ]; then
		kill "$Q" 2>/dev/null || true
		wait "$Q" 2>/dev/null || true
	fi
	Q=
	if [ -n "$IN" ]; then
		exec 3>&-
		rm -f "$IN"
	fi
	IN=
	run_lock_give_back
}

# Whether the machine still runs.  One that has gone and has not been waited
# for is a zombie, which kill -0 finds under a shell that does not reap it.
alive() {
	[ -n "$Q" ] || return 1
	_l_st=$(cat "/proc/$Q/stat" 2>/dev/null) || return 1
	_l_st=${_l_st##*) }
	[ "${_l_st%% *}" != Z ]
}

# The machine has gone.  A guest that ends it makes qemu exit 0; any other
# status is qemu's own, one that did not start above all, and says nothing of
# the kernel: the run ends there, 2.
gone() {
	_g_rc=0
	wait "$Q" 2>/dev/null || _g_rc=$?
	Q=
	[ $_g_rc = 0 ] && return 0
	echo "$(basename "$0" .sh): qemu ended by itself, exit $_g_rc, and nothing was asked: $(tr -d '\r' < "$LOG" | head -n 1)"
	exit 2
}

# ── Why count() exists ────────────────────────────────────────────────────
#
# 🔥 `grep -c' EXITS 1 WHEN THE COUNT IS ZERO, and prints the zero anyway.
#
# Every script here runs under `set -e', and every one of them counted lines
# with a plain assignment:
#
#	before=$(grep -ac 'ddb> ' "$LOG")
#
# Under `set -e' an assignment whose command substitution fails kills the
# shell.  So each of these harnesses exited, silently and with a status that
# looks like a caught error, at the exact moment its pattern was ABSENT --
# which is the moment a harness has something to report.  A test that can only
# survive its own passing case is not a test.
#
# ⚠️ `|| true', never `|| echo 0': grep prints the count before it exits, so a
# fallback that echoes a zero appends a SECOND number and the variable becomes
# "0\n0".  That is precisely how run-x86_64.sh broke.
#
# 🔑 One function rather than fifteen corrected call sites: the gotcha is
# converted into a mechanism, so the next script written here cannot
# reintroduce it by forgetting.
count() {
	_c_n=$(grep -ac "$1" "$2" 2>/dev/null || true)
	[ -n "$_c_n" ] || _c_n=0
	printf '%s\n' "$_c_n"
}

# The same count taken over a pipeline instead of a file.  Separate rather
# than clever: a single function that guessed whether it had a filename would
# be one more thing to get wrong, and the pipeline's exit status is grep's, so
# it is the identical trap.
count_stdin() {
	_s_n=$(grep -ac "$1" 2>/dev/null || true)
	[ -n "$_s_n" ] || _s_n=0
	printf '%s\n' "$_s_n"
}

# Wait for PATTERN to appear in $LOG, giving up if the machine dies first.
#
# $1 pattern, $2 tenths of a second to wait (default 900 = ninety seconds).
wait_for() {
	_w_i=0
	_w_max=${2:-900}
	while [ "$_w_i" -lt "$_w_max" ]; do
		grep -aq "$1" "$LOG" && return 0
		alive || { [ -z "$Q" ] || gone; return 1; }
		sleep 0.1
		_w_i=$((_w_i + 1))
	done
	return 1
}

# Send a debugger command and wait for the prompt it produces.
#
# The prompt is counted rather than matched: `ddb> ' is already on the screen
# when the command is sent, so the evidence that it was answered is one MORE
# of them, not the presence of one.
#
# $1 command, $2 tenths of a second to wait (default 200 = twenty seconds).
ask() {
	_a_before=$(count 'ddb> ' "$LOG")
	printf '%s\n' "$1" >&3
	_a_i=0
	_a_max=${2:-200}
	while [ "$_a_i" -lt "$_a_max" ]; do
		[ "$(count 'ddb> ' "$LOG")" -gt "$_a_before" ] && return 0
		sleep 0.1
		_a_i=$((_a_i + 1))
	done
	echo "FAILED: '$1' never answered"
	return 1
}

# Build the image so that it boots the GRUB entry titled $1, and say which.
#
# 🔴 BY ITS TITLE, NOT ITS NUMBER (#750).  These harnesses named their entries
# by number and the numbers moved: ddb-drive.sh built entry 9, which by the
# time #750 ran it was "pmap under concurrency", and the others booted
# whatever the image had last been built for -- entry 0 there, where no
# prompt opens -- so all six said FAILED about a kernel they never asked.  The
# title is what an entry is; its number is only where it sits in grub.cfg.
# The image takes the entry at build time (UROS_X86_64_BOOT_ENTRY, the
# uros_iso target), which is why this builds it.
#
# $1 the title inside "UrMach x86-64 (...)", whole.
iso_for_entry() {
	run_lock_ends_with end_boot
	run_lock_take "$(basename "$0" .sh)" || return 1
	_e_n=$(awk -v want="menuentry \"UrMach x86-64 ($1)\" {" '
		/^menuentry / { if ($0 == want) { print n; exit } n++ }' \
		"$REPO/uros/src/mach_kernel/x86_64/boot/grub.cfg")
	if [ -z "$_e_n" ]; then
		echo "FAILED: grub.cfg has no entry titled \"UrMach x86-64 ($1)\""
		return 1
	fi
	if ! UROS_X86_64_BOOT_ENTRY=$_e_n ninja -C "$BUILD" uros_iso >/dev/null; then
		echo "FAILED: the image for entry $_e_n would not build"
		return 1
	fi
	echo "booting GRUB entry $_e_n, \"UrMach x86-64 ($1)\""
}
