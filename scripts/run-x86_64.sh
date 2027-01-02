#!/bin/sh
# UrMach x86-64 dev loop (#406+): rebuild the kernel, write the boot disk, boot
# it in QEMU, and say whether the run was good.
#
# The image is ELF64 loaded by GRUB via multiboot2 — qemu's -kernel multiboot1
# loader rejects ELF64, so something has to carry GRUB.  It used to be a rescue
# ISO on -cdrom, with a separate data disk beside it; it is now the disk
# itself, which is the whole of what QEMU is handed (#520).
#
# Usage: run-x86_64.sh [--iommu intel|amd|intel-eim|amd-xt|amd-xt-notrans] [--hpet fsb] [--entry N] [--kvm|--tcg] [--socket1-cpu] [--no-pit] [--q35] [--high-bar] [seconds] [qemu args...]
#   run-x86_64.sh
#   run-x86_64.sh 30 -smp 4
#   run-x86_64.sh 20 -cpu max -m 2G
#   run-x86_64.sh --iommu intel --entry 14 200      its engine isolating devices
#   run-x86_64.sh --iommu intel --entry 81 200      the same board, iommu=off
#
# Exit status: 0 the run passed · 1 the KERNEL failed · 2 this script refused
# to start (another run is in flight, a command line it cannot use, a build that
# failed) · 3 QEMU never ran, or ran and produced nothing — which says something
# about the CALLER and nothing about the kernel · 4 NOT SEEN WHOLE: the run
# reached its end with nothing unexplained in what arrived, and the kernel's
# log lost bytes on the way to the wire, so what they held was never read and
# the run neither passed nor failed (#1018).
#
# 🔑 Three and one are different findings and must not share a status, for the
# same reason they must not share a sentence.  A rejected command line used to
# come out as "the run was cut short, so the tests after that point did not
# run" -- a statement about a boot that never happened -- and it was believed
# six times in one session (#517).
#
# The pass-through exists for a reason: running qemu by hand to add a flag
# skips writing the disk, and the disk is what boots — every binary in the run
# is inside it. That mistake costs a debugging session chasing a kernel that
# was fixed twenty minutes earlier — so there is no reason to ever invoke qemu
# directly.
#
# ---------------------------------------------------------------- #451
# This script used to print the interesting lines and exit with grep's
# status. 130 self-tests, and no way to fail: reading the lines and forming
# an impression was the whole verification, and what that verified was that
# the boot reached the end.
#
# It had already cost something. The kernel measures its own LAPIC timer,
# decides the answer is wrong, and says so — in the same voice as the 128
# lines that passed, so nobody counted it. Same shape as #448, where the
# coverage map named a test that had never existed: a measurement that is
# taken and never read.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)

# 🔴 THE SAME OVERRIDE make-disk-x86_64.sh HAS, AND IT WAS MISSING HERE (#566).
#
# This line read `BUILD=$REPO/uros/build-x86_64', hard-coded, while the script
# it calls to make the image honours UROS_BUILD_DIR.  So a run against another
# build tree built that tree's disk image and then booted THIS one's, silently
# and with an exit status of 0.
#
# It cost two ablations.  #566 removed the RCU grace period, measured no
# change, and published "the grace period is innocent"; then removed the IPI
# acknowledgement wait, measured no change, and published the same about that.
# Neither kernel was ever started.  What gave it away was a sampler that kept
# finding the processor inside the function the ablation had just deleted.
#
# 🔑 #485 named this exact shape -- AN OVERRIDE HONOURED BY HALF A PIPELINE IS
# WORSE THAN NONE -- because the half that ignores it does not fail, it answers
# about the wrong thing.
BUILD=${UROS_BUILD_DIR:-$REPO/uros/build-x86_64}
# #1005: the build's flavour (#485), read off its cache.  The self-tests a
# server makes inside itself are a development build's, and a release one has
# none (decided with the user on 29/11): the lines that ask for them are not
# asked of a release build.  No cache, as a build made by hand may have, is
# taken for the default, development.  #1117: this is the build this run
# boots, and the run's conditions say its flavour; the verdict reads the
# flavour from the log, and this only for a log whose conditions do not say
# it, saying so.  #1018: "|| true", or under set -e the
# assignment of a substitution that failed ends the script with sed's 2 and
# nothing said: --judge of a log on a machine with no build there did, on 30/11.
FLAVOR=$(sed -n 's/^UROS_KERNEL_FLAVOR:[A-Z]*=//p' "$BUILD/CMakeCache.txt" 2>/dev/null || true)
LOG=${UROS_X86_64_LOG:-$HOME/uros-tests/run-x86_64.log}
# #1130: a slot -- this run beside others, its qemu on cores of its own.
# UROS_X86_64_SLOT names the slot and UROS_X86_64_CORES gives its processors,
# as taskset reads a list.  For a run whose verdict is a line and not a time:
# an ablation's boot.  Without them the run has the machine to itself, as
# every run had before.
SLOT=${UROS_X86_64_SLOT:-}
SLOT_CORES=${UROS_X86_64_CORES:-}
# The line that separates the guest's output from qemu's own messages, which
# are kept apart while the guest runs and appended after it (#613).
QEMU_STDERR_HEADER="=== qemu's own messages (its stderr, kept apart while the guest ran, #613) ==="

# What the run was taken under, written into the LOG rather than only shouted
# at the terminal (#516).  Shared with run-qemu.sh, because each of the two
# harnesses used to record the half the other omitted.
. "$(dirname "$0")/run-conditions.sh"

# ------------------------------------------------------------------ verdict
#
# Split out so it can judge a log it did not produce:
#
#	run-x86_64.sh --judge <log>
#
# which is how the passing arm gets exercised at all. Every real run of this
# kernel currently trips the timer line, so without this the "exits zero
# otherwise" half of the contract would never once have executed -- and a
# verdict that has only ever said no is not a verdict that has been tested.
# It is also useful on its own: an old log can be re-judged when the list of
# known exceptions changes, instead of re-running the boot.
#
# Known-emulator exceptions. Named, with the reason, and COUNTED in the
# output rather than skipped: a verdict that fails on every run is worth
# exactly as much as one that never fails — both get ignored — and a silent
# skip is how a real regression hides behind a known one.
#
# The one entry: a machine that did not let the TSC be calibrated (#508).
#
# 🔴 THE EXCUSE USED TO GIVE THE WRONG REASON.  It matched every line that
# began "timestamp counter measured against the 8254" and said "known QEMU
# artifact (TSC not invariant, #318)" -- but the line had long stopped saying
# WRONG about invariance; it said WRONG only when the calibration refused.  So
# a real refusal was excused for a reason it did not have, and any other WRONG
# a later version of that line might print would have been excused with it.
#
# Now it matches the refusal and nothing else: no ruler produced a median,
# after four attempts each (#508), or -- in a log from before #508 -- the old
# two runs disagreed.  It is excused rather than failed because every consumer
# of tsc_hz() then says NOT ASKED, which is the right answer to a machine
# whose clock would not be measured (#586); and it is COUNTED, below, because
# a calibration that failed is still an event somebody should see.
KNOWN='no ruler produced a median\|WRONG, the runs disagree or the ruler never counted'

# 🔑 THE THIRD WORD (#563).
#
# A self-test has three possible outcomes and this harness knew two.  Beside
# "it passed" and "it is WRONG" there is "the question could not be asked" —
# the processor has no SMAP, the machine has no 8254, the TSC never calibrated,
# no second processor is running — and a kernel that says so is not a kernel
# that failed.  Reported in the same breath as WRONG, such a line either fails
# a boot that was fine or, once someone tires of it, teaches everyone to ignore
# the word that matters.
#
# ⚠️ It is COUNTED for the same reason the line above it is: a question that
# stopped being asked, and that nobody notices stopped being asked, is a test
# that has quietly left the suite.  The number is the only thing standing
# between "not applicable here" and "not applicable anywhere, since March".
#
# ⚠️ And it is deliberately NOT in the BAD pattern below: `NOT ASKED' contains
# neither WRONG nor FAIL, so it falls out of that grep on its own.
NOT_ASKED='NOT ASKED'

# #599: and a fourth, for the same reason: "UNKNOWN -- the engine may have
# dropped the refusal" (device_master.defs' verdict for a count that stood
# while `lost' moved).  Not a failure and not a pass: the question was asked
# and the machine could not answer it.  Counted and listed, or a boot whose
# refusals went missing is green with no mention of it (found in review).
UNKNOWN_VERDICT='\] UNKNOWN —'

# There are two kinds of run now, and they end differently (#458).
#
# The `-D' run ends in the double-fault self-test, which breaks the stack
# deliberately so the fault lands on its own IST.  `no handler — halted' is
# its success terminator, not a crash, and checking that it arrived is what
# catches a truncated run -- which produces fewer lines and no failures at
# all, and reads as a pass under any naive "grep for problems" check.
#
# The ordinary run enters the machine-independent kernel, and there
# `no handler' means exactly what it says.  A trap with no handler is how a
# kernel that has never run announces the first thing it got wrong.
#
# ⚠️ This distinction is not decoration.  The first boot into setup_main
# faulted in ipc_hash_init and this script called it PASSED, because the
# terminator it was looking for had arrived -- from a page fault instead of
# from the test that used to produce it.  A verdict that says yes to the run
# it was written to judge, and yes to a run it has never seen, is not a
# verdict.
TERMINATOR='no handler'
MI_ENTRY='entering setup_main'

# Which run announces that `no handler' is where it meant to stop (#426).
#
# ⚠️ The distinction above was drawn and then used in ONE direction: a run that
# reached setup_main and then trapped was judged, and a run that trapped BEFORE
# setup_main fell through the else and was reported as passed -- because the
# terminator it was looking for had arrived, from a trap instead of from the
# test that produces it.  Which is the same sentence the comment above warns
# about, in a branch it did not cover.
#
# It cost a run: an unexpected debug exception halted the machine in the middle
# of the machine-dependent self-tests, the log ended `no handler — halted', and
# the verdict said `passed: reached the end, nothing unexplained' over 82 of the
# 155 lines a good boot prints.
#
# Read from the LOG and not from --entry, so that --judge on an old log reaches
# the same verdict as the run that produced it.
DOUBLE_FAULT='breaking the stack on purpose'

# Where the machine-independent kernel currently stops, and why that is not a
# failure: it reaches bootstrap_create() and finds no userland bundle, because
# nothing loads one for this target yet (#422).  Named here so it is EXCUSED
# rather than ignored -- the day a bundle is loaded, this line disappears from
# the log and the check below starts asking for the next thing instead of
# silently continuing to pass.
EXPECTED_END='No bootstrap code loaded with the kernel'

# 🔴 A PANIC, IN EITHER OF ITS TWO SHAPES (#624).
#
# `panic(cpu' is the first line, and the one line of a panic that is NOT sure to
# arrive whole: another processor's output can land inside it ("thread_ipnfanic(cpu
# 1): Debugoger..." on OMEGA, entry 22).  Every processor's `cpu N backtrace
# (addr2line ...)' header comes after it, from x86_64_backtrace_after(), which only
# the two ways of dying call -- halt_cpu()'s panic branch and the fatal trap report
# -- and each is printed under the backtrace lock, so it arrives whole.  Either
# shape is a panic.
PANIC_RE='panic\(cpu|cpu [0-9]+ backtrace \(addr2line'
# Defined here, above verdict() and the --judge path that calls it before the
# rest of this file has run.

# ── The run's ends (#408) ───────────────────────────────────────────────────
#
# Defined here, above verdict() as PANIC_RE is, for #1117: the verdict asks
# a log it judges whether the run reached one of them, and --judge calls it
# before the rest of this file has run.  The run's own loop waits for them.
#
# ⚠️ The terminators are exhaustive on purpose, and each one is a real end:
# the ordinary boot stops at bootstrap_create (#422), the double-fault boot
# halts, and each test boot prints its own verdict.  A run whose end is not on
# this list falls through to the deadline and is reported as CUT SHORT rather
# than judged -- silence about a run nobody watched to the end is the failure
# this whole file exists to stop.
# ⚠️ A BUNDLE BOOT ENDS HERE TOO, AND FOR A WHILE IT DID NOT (#489).
#
# `No bootstrap code loaded with the kernel' below is the end of a boot that
# found no userland to run, and the comment on EXPECTED_END says what happens
# the day one appears: this list "starts asking for the next thing".  #422
# brought that day, the line stopped being printed, and the next thing was not
# added -- so every bundle boot did all of its work, went idle, and was killed
# by the watchdog and reported as a failure.  A verdict that says no to a run
# that did everything asked of it teaches its reader to stop reading it.
#
# cow_test ends the run, because it is the LAST ENTRY IN THE BUNDLE.
#
# ❌ This was `fault_test' for a day, and getting it wrong is the useful part.
# The choice was made by reading one boot's log, where `fault_test: 3 of 3'
# happened to appear three lines after `cow_test: 3 of 3' -- and that is the
# order two concurrent tasks FINISHED in on that particular run, not the order
# the bundle starts them.  Adding pthread_test in front changed the timing,
# fault_test finished first, DONE_RE fired, and act_test and cow_test were cut
# off mid-run -- reported as `passed', which is precisely the failure this file
# exists to prevent (#425).
#
# 🔑 The marker must be the last thing the bundle STARTS, which is a property
# of bootstrap.conf and does not move with timing.  An interleaving is not an
# order.
#
# 🔑 And the rule about the two lists: EVERY test in must_report, which fails a
# run for staying silent, and only the last-started one here, which ends it.
# act_test was in neither until #425 -- it could stop dead and be passed by
# omission -- which is what a list nobody re-reads does.
#
# ⚠️⚠️ AND THE BENCH-ONLY BUNDLE ENDS HERE TOO, WHICH IS #489 COMING BACK.
#
# UROS_BUNDLE_BENCH_ONLY builds a bundle of name_server + ipc_bench, so
# cow_test never runs; with no line of its own below, nothing matched such a
# boot and every one was reported "FAILED: never reached an end this script
# recognises", INCLUDING the ones that did all of their work.  ipc_bench closes
# by design with bootstrap_completed() and `for(;;) thread_switch(DEPRESS)' --
# it does not exit -- so the watchdog ended those runs, always: the whole
# budget of seconds on every boot of every campaign, and an hour of #558's hunt
# spent reading that verdict as a wedge.
#
# ❌ This comment said the marker COULD NOT BE ADDED, because in the full
# bundle ipc_bench might finish before cow_test and cut the run short.  That is
# wrong, and the rule six paragraphs up is what makes it wrong: the marker must
# be the last thing the bundle STARTS, and ipc_bench always is.
# servers/bootstrap/CMakeLists.txt appends ${_IPC_BENCH_LINE} at the END of the
# full bundle's conf, and the bench-only conf is `name_server' then
# `ipc_bench'.  There is no bundle in which this line is printed by an entry
# that is not the last one -- and in a bundle without the benchmark it is never
# printed at all.
#
# 🔑 Nor can it hide a crash, and that was checked rather than argued: in all
# three of the #531 panic logs to hand, `panic(cpu' is present and this line is
# absent.  A boot that panics dies INSIDE the benchmark and ends on the
# terminator it already had.  What the marker does cut is the quiet_census
# output of the idle loop, which is what such a boot prints after its work --
# the same output that made the idle loop look like a wedge.
#
# ⚠️ What this does NOT fix: UROS_BUNDLE_IPC_BENCH, the full bundle plus the
# benchmark, still ends on cow_test -- which fires first and kills ipc_bench
# where it stands.  That option's own comment names the work; this is not it.
# #1108: fb_test's count ends entry 76's run, fb.conf's last line -- and no
# other list of the bundle has fb_test, so it can end no run early: it left the
# default list when gpu_server came in, whether gpu_server is built or not.
# ⚠️ THE THIRD WORD BELONGS HERE TOO, AND PER TEST (#563).
#
# These are the lines that mean "the run has produced its last output, stop
# waiting".  A test that declines the question ends the run exactly as surely
# as one that answers it, so each arm that can decline names `NOT ASKED' beside
# its own PASS — and NOT as a bare alternative, which would let the FIRST test
# to decline, hundreds of lines early, be read as the end of the boot.
DONE_RE='boot_probe: the 64-bit boot image is running|No bootstrap code loaded with the kernel|no handler|cow_test: [0-9]+ of [0-9]+ arms passed|chora_test: [0-9]+ of [0-9]+ arms passed|fb_test: [0-9]+ of [0-9]+ arms passed|(ahci|virtio_blk)_probe@[0-9a-f:.]+: [0-9]+ of [0-9]+ questions of its disks passed|virtio_net_probe@[0-9a-f:.]+: [0-9]+ of [0-9]+ questions of the card passed|time_test: [0-9]+ of [0-9]+ arms passed|flipc_test: [0-9]+ of [0-9]+ arms passed|blkq_test: [0-9]+ of [0-9]+ arms passed|volume_test: [0-9]+ of [0-9]+ arms passed|xfile_unkept: [0-9]+ of [0-9]+ arms passed|xfile_large: [0-9]+ of [0-9]+ arms passed|driver_killed_test: [0-9]+ of [0-9]+ arms passed|dma_stop_test: [0-9]+ of [0-9]+ arms passed|display_test: [0-9]+ of [0-9]+ arms passed|gpu_test: [0-9]+ of [0-9]+ arms passed|gpustat: ended|=== Benchmark complete ===|Assertion failed|panic\(cpu'

# 🔴 A KERNEL SELF-TEST'S SUMMARY ENDS ONLY A BOOT WHOSE LAST THING IT IS
# (#1065).
#
# These are the ends of entries 5 to 8, which carry no bundle: their test is
# the last thing they do.  state_test runs in every boot, though, and in a boot
# with a bundle its summary of a failure, `state_test: 1 of 54 checks failed',
# came before any test of the bundle had started.  all_reported, with no test
# started, had nothing to wait for, and the run ended five seconds in: every
# test of the bundle unsaid, and the verdict adding failures the cut itself
# made, a disk controller never attached (786-xstate-bv-unmarked, in the sweeps
# of 22/11, 29/11 and 02/12).  A failing preempt_test, fpu_stress or ast_test
# in such a boot would end it the same way.
#
# Which boots carry a bundle is grub.cfg's to say: the copy
# make-disk-x86_64.sh writes into the image, read for the entry it writes into
# entry.cfg, with the same default.  An entry that loads /boot/bootstrap ends at
# its bundle's end, at a panic or at its budgets, whatever a kernel test
# printed before; any other takes these as its end as well.
KERNEL_TEST_DONE_RE='preempt_test: (PASS|WRONG|NOT ASKED)|fpu_stress: halting the machine|fpu_stress: ([0-9]+ of|NOT ASKED)|state_test: ([0-9]+ of|NOT ASKED)|ast_test: (PASS|WRONG|NOT ASKED)'
# Whether grub.cfg's entry $1 loads /boot/bootstrap -- the copy in this tree,
# which make-disk-x86_64.sh writes into the image, entries appended only.
# The live run asks it of the entry it boots, and the verdict of the entry a
# judged log's conditions name (#1117).
entry_has_bundle() {
	[ "$(awk -v want="$1" '
		/^menuentry/ { n++ }
		n - 1 == want && $1 == "module2" && $2 == "/boot/bootstrap" { found = 1 }
		END { print found ? 1 : 0 }' "$REPO/uros/src/mach_kernel/x86_64/boot/grub.cfg")" = 1 ]
}

# 🔑 A BOOT THAT RESTARTS ITSELF ENDS AT THE RESTART (#373).  With -b the
# kernel resets the machine after the quiet census, on reset_after='s deadline
# or five seconds after a panic, and says so first: `reset: -b: the machine
# restarts ...' while it starts, `panic: -b: restarting the machine ...' on the
# way down.  From that line on, neither a done line nor a panic is the end --
# the restart is, which with -no-reboot is qemu leaving by itself, the zone's
# check of what Linux will read among its last lines.  Ended at the done line,
# as every other boot is, entry 42 was cut off fifteen seconds before its
# deadline, and entry 44 inside the five seconds after its panic, where the log
# had stopped growing.  The quiet budget and the wall cap still bound it.
RESTART_RE='reset: -b: the machine restarts|panic: -b: restarting the machine'

# 🔑 A BOOT THAT STAYS UP ON REQUEST ENDS WHERE IT SAYS SO (#1117).  -S parks
# the boot once the kernel's own tests are done, before any program of a
# bundle starts, and the machine idles for good -- for an operator to break in
# (#428) -- saying so in this line first.  Nothing it prints after it is
# progress: clock_event's windows and the TSC watchdog's lines are idle
# chatter.  So its run ends at its quiet budget, and since the run's end was
# asked (2d619be3, 07/12) every such run was said cut short: the fixed arms of
# entry 12's ablations failed every boot (the comment of 13/12 on #1117).  A
# quiet budget that runs out after this line is the end of such a boot; one
# that runs out before it is a boot that stopped short of staying up, and
# stays a failure, as does the hard cap.  🔴 And only of a boot that does not
# restart: entries 43 and 52 stay up with -S AND restart with -b, which says
# so in RESTART_RE's line, and such a boot ends at its restart and nowhere
# else -- one that went quiet after its stay is a reset that did not happen.
STAY_RE='startup: staying up on request \(-S\)'

# 🔑 A BOOT IS NOT OVER BEFORE THE CENSUS HAS SAID ITS COUNTS ONCE (#1115).  A
# defect of what it counts -- a stack kept, a glyph drawn in an interrupt, a
# thread that waited for the idle loop's printing -- is said in its report and
# nowhere else, and the report comes when cpu 0 has been idle for a second in
# all, before ring 3 whatever the kernel's own checks leave of it
# (quiet_first_report()).  When it came after some passes of the idle loop, and
# #738 made those fewer, entry 41 ended before the first: the boot passed, and an
# ablation read from that line was not caught.  Every development boot says
# callout_test's start (#1025), so each is waited for until the census has
# spoken, and judged by it; a boot that stops the machine itself, or dies, says no
# report and is asked for none.  Grep's own expressions, for the pairs below.
CENSUS_OPENS='callout_test: starting'
CENSUS_SAID='quiet_census: passes=\|halting the machine\|the machine restarts\|restarting the machine\|panic(cpu [0-9]'

# #1018: where the kernel's log lost bytes on the way to the wire.  char_server's
# klog forwarder says so where each gap is (#762), and scripts/klog-losses.awk
# lists those lines, numbered as in the log the verdict names -- RAWLOG inside
# verdict(), LOG in the silence's verdict, which never rejoins it.  On 26/11
# eight boots of entry 14 @char under TCG at one processor were read as tests
# that stopped, and four as passes, every one of them having lost bytes: what
# they held was never read, by the scan for unexplained lines or by a pair.
klog_losses() {
	awk -f "$REPO/scripts/klog-losses.awk" "${RAWLOG:-$LOG}"
}
# Said beside a failure that is a line which never arrived, and replacing
# nothing: a loss somewhere does not prove that the line waited for was in it,
# as a line in pieces does not (#578).
klog_loss_context() {
	_losses=$(klog_losses)
	[ -n "$_losses" ] || return 0
	echo "          the kernel's log lost bytes on the way to the wire -- the line"
	echo "          waited for may have been among them (#1018, #762):"
	printf '%s\n' "$_losses" | sed 's/^/            line /'
}

# 🔑 A PAIR ASKED OF EACH INSTANCE APART (#1117).
#
# A pair is asked by grep, its start and its end each anywhere in the log, so a
# pair whose lines name a device was met by any device's end: one chora's
# "drives the device" closed every chora's claim -- with --testdev
# crash_probe's five "did not take the device" closed it on every boot -- and
# the HAL's stop of one driver closed a stop of another.  A chora that claimed
# its device and stopped dead passed beside one that did not.  A keyed pair
# reads which instance a line is of, by KEY, and asks each apart, here and in
# the run's own loop.
#
# keyed_unended MODE KEY START END FILE -- the instances of the pair that FILE
# leaves unended, one a line, with their counts:
#   KEY   a sed BRE with one group, the instance a start or an end line is of:
#         a device by its address.  The text around the group pins it, for
#         the .* before it takes all it can; it holds no |, which delimits it,
#         and the group no blank.  A start line KEY does not read is an
#         instance of its own, "?", that no end meets: a KEY gone out of step
#         with its pattern fails its pair, and does not pass it by reading
#         nothing.
#   MODE  count: each start of an instance has an end of its own -- the HAL
#         starts a chora again on its device, and the chora claims it again
#         and ends again; once: an instance that started has an end -- the HAL
#         says a device at its scan and again once "/" is served, and its
#         pair asks what it decided at the first.
keyed_unended() {
	{
		grep -a "$3" "$5" | sed -e "s|^.*$2.*\$|S \\1|" -e t -e 's|.*|S ?|'
		grep -a "$4" "$5" | sed -n "s|^.*$2.*\$|E \\1|p"
	} | awk -v mode="$1" '
		$1 == "S" { s[$2]++ }
		$1 == "E" { e[$2]++ }
		END {
			for (k in s) {
				need = (mode == "count") ? s[k] : 1
				if (e[k] + 0 < need)
					printf "%s, %d start(s) and %d end(s)\n", k, s[k], e[k] + 0
			}
		}' | sort
}

verdict() {
# 🔑 #757: JUDGED ON THE CONSOLE AS ITS WRITERS WROTE IT.  The kernel no longer
# splices a line: a writer that prints into another writer's open line closes
# it with " <-cut [W]" first, and W's rest comes later behind "[W]-> ".  A
# check that looks for a whole line -- a test's PASS, a must_report pair --
# would miss one cut in two.  So everything below reads the log with those
# lines rejoined (scripts/rejoin-lines.awk), and the log itself keeps the
# marks: they are the record of who broke in where.  RAWLOG is that log, and
# the one named to whoever reads the verdict.
RAWLOG=$LOG
LOG=$RAWLOG.joined
awk -f "$REPO/scripts/rejoin-lines.awk" "$RAWLOG" > "$LOG"

# 🔑 Read out of the LOG and not out of the live variable, so that --judge on a
# log taken weeks ago says what made it.  A log with no conditions block is one
# from before #516, and saying so is the honest answer -- not guessing TCG
# because that is what the default used to be.
VACCEL=$(sed -n 's/^  accelerator:  //p' "$LOG" | head -1)
[ -n "$VACCEL" ] || VACCEL="NOT RECORDED — this log predates #516"
# 🔑 #1117: and the build's flavour, out of the LOG as well.  It was read from
# the cache of the build beside the judge, so one log had two verdicts on two
# machines: ~/uros-tests/1037/x86-release.log, a release build's boot, passed
# live, and judged beside a development build it failed on #1000's pair, a
# self-test a release build does not make.  A run's conditions say it since; a
# log whose conditions do not is judged by the cache beside the judge, as it
# was, and the verdict says so.
if VFLAVOR=$(uros_log_flavour "$LOG"); then
	VFLAVOR_FROM="as its conditions say"
	VFLAVOR_SAID=
elif [ -n "$FLAVOR" ]; then
	VFLAVOR=$FLAVOR
	VFLAVOR_FROM="as that cache says"
	VFLAVOR_SAID="  flavour: $FLAVOR, read from $BUILD's cache: this log's conditions do not say it (#1117), and that build may not be the one its boot was made from"
else
	VFLAVOR=development
	VFLAVOR_FROM=
	VFLAVOR_SAID="  flavour: development, the default: this log's conditions do not say it (#1117), and no cache in $BUILD names one"
fi

# #1117: the lines the machine-dependent boot says, "UrMach x86-64:" each --
# its steps, its maps and the exceptions it expects, which a boot cut short
# says fewer of: it said "self-tests", which they are not, the first verdict's
# word for them (#451).
TESTS=$(grep -ac 'UrMach x86-64:' "$LOG" || true)
EXCUSED=$(grep -a 'WRONG' "$LOG" | grep -ac "$KNOWN" || true)
UNASKED=$(grep -ac "$NOT_ASKED" "$LOG" || true)
UNKNOWNS=$(grep -ac "$UNKNOWN_VERDICT" "$LOG" || true)
# ⚠️ `^panic\(', not `^panic:'.  This kernel prints `panic(cpu 0): ...' --
# kern/debug.c puts the processor number in parentheses -- so the old pattern
# could never match a single panic this kernel has ever produced.  It was
# checked against nothing for as long as nothing panicked (#458).
# ⚠️ `panic(cpu' matches ANYWHERE in the line, not only at the start (#461).
#
# The pattern was anchored, and the day several processors panicked at once
# that anchor was the difference between a verdict and nothing. Three
# application processors failed identically in the same microsecond, their
# reports came out interleaved character by character, and not one line began
# with `panic'. The run was reported as PASSED.
#
# The interleaving itself is fixed -- x86_64/trap/trap.c serialises the report
# now -- but a verdict that only works while the output is tidy is a verdict
# that fails exactly when the machine is in the worst trouble. Unanchored, it
# survives a shredded log.
# ⚠️ `0 FAIL' IS A COUNT OF NONE, and this verdict had never seen one.
#
# ipc_bench prints "protected payload: 3 PASS, 0 FAIL" on a clean run, and
# until #489 no bench-only boot ever reached this function -- every one of them
# ran out the watchdog and was reported as cut short instead.  The first run
# that did reach it came out FAILED, quoting a line that says nothing failed.
#
# 🔑 Excluded by the ZERO and not by the words: "3 PASS, 2 FAIL" still fails,
# and so does the only other FAIL this program can print -- "radix overflow
# test: FAIL", which it prints when it failed and not otherwise.  If the line's
# shape ever changes the exclusion stops applying and this starts complaining
# again, which is the direction an exclusion should fail in.
#
# 🔴 And not in the run's conditions block, which is the harness's record and
# not the guest's output (#618), as garbled-lines.awk already treats it.  It
# quotes the command line of every other qemu alive around the run, and a path
# someone else chose, with FAIL in it, is not this boot failing.  The block's
# own words are kept clear of these by run-conditions.sh; command lines cannot
# be.
BAD=$(sed '/^=== run conditions (#516) ===$/,/^=== end run conditions ===$/d' "$LOG" \
	| grep -aE 'WRONG|FAIL|Assertion failed|^panic[:(]|panic\(cpu|kernel: page fault' \
	| grep -av "$KNOWN" | grep -av "$EXPECTED_END" \
	| grep -avE '[0-9]+ PASS, 0 FAIL' || true)
# #624: a panic whose first line arrived in pieces still leaves its backtraces
# whole.  One of them names it -- once, and only when no whole `panic(cpu' line
# does, so a panic is still one unexplained line and not one per processor.
if ! grep -aq 'panic(cpu' "$LOG"; then
	SHREDDED=$(grep -aE "$PANIC_RE" "$LOG" | grep -av "$EXPECTED_END" | head -1)
	[ -n "$SHREDDED" ] && BAD=$(printf '%s\n%s' "$BAD" \
		"PANIC (#624), its first line in pieces: $SHREDDED" | sed '/^$/d')
fi
# #624: a task the kernel killed because nothing would take its exception.
# exception_no_server() says so in one line, the task is gone, and nothing else
# in the log has to fail for it: in #645's forkrace test without its fix, ten
# children died of EXC_BAD_ACCESS and the run was reported passed.  One test
# kills tasks this way on purpose, act_test's arm 53 (#414), at an address kept
# for it.  Of 3493 logs, the 18 with the line otherwise are ablations and runs
# that failed anyway, so every other one is unexplained.  #1117: [53]'s death
# whole -- EXC_BAD_ACCESS for an address not mapped, at that address and no
# other: it was "code[1]=0x5300000" anywhere in the line, which took any
# exception at it, and any address it begins, 0x53000001 among them.
DEATHS=$(grep -a 'exception_no_server: terminating task' "$LOG" |
	 grep -av 'exception 1, code\[0\]=0x1 code\[1\]=0x5300000\([^0-9a-f]\|$\)' || true)
[ -n "$DEATHS" ] && BAD=$(printf '%s\n%s' "$BAD" "$DEATHS" | sed '/^$/d')
# 🔴 #1061: a timer interrupt the kernel found lost is WRONG -- said as it was
# found, its timer armed again -- except the one 1061-widen-master-tick-lost
# drops on purpose: one line, of the processor the widen's own line names,
# excused and counted with the other exceptions.  A second loss in that boot,
# or one on another processor, stays WRONG.  No anchor at either end and no
# parentheses in the pattern, which grep and awk read alike.
LOST_EXCUSED=0
WIDEN_LOST_CPU=$(sed -n "s/^clock_event: \[widen\] processor \([0-9][0-9]*\)'s timer interrupt at its tick .*/\1/p" "$LOG" | head -n 1)
if [ -n "$WIDEN_LOST_CPU" ]; then
	_lost_re="clock_event: cpu $WIDEN_LOST_CPU.s timer interrupt for its [a-z]* never came, .* -- WRONG .#1061."
	if printf '%s\n' "$BAD" | grep -aq "$_lost_re"; then
		BAD=$(printf '%s\n' "$BAD" |
		      awk -v re="$_lost_re" '!done && $0 ~ re { done = 1; next } { print }')
		LOST_EXCUSED=1
	fi
fi
# #578: a line that carries two programs' output is a failure too, and it is
# named as one -- the wire had two writers inside a line, whatever passed.
GARBLED=$(awk -f "$REPO/scripts/garbled-lines.awk" "$LOG" | sed 's/^/GARBLED (#578): line /')
[ -n "$GARBLED" ] && BAD=$(printf '%s\n%s' "$BAD" "$GARBLED" | sed '/^$/d')
# #802: and so is a line longer than the 256 bytes a task's line reaches the
# wire whole within.  Past them it leaves in two holds of the console, and
# another writer can land between them: a test that printed past the bound
# passed until the boot in which one did.  scripts/long-lines.awk names the
# lines expected past it, and why; any other is said by its number and length.
TOOLONG=$(LC_ALL=C awk -f "$REPO/scripts/long-lines.awk" "$LOG" | sed 's/^/TOO LONG (#802): line /')
[ -n "$TOOLONG" ] && BAD=$(printf '%s\n%s' "$BAD" "$TOOLONG" | sed '/^$/d')
# #757: a dump of the IPC profile whose lines another dump's broke into is a
# failure too -- a reader going by order gives one dump's phases to the other's
# header, and nothing else in the log says so.  Asked of the rejoined log, as
# everything here is, and only of a log that has dumps.
if grep -aq '^syscall_profile trap ' "$LOG"; then
	DUMPS=$(awk -f "$REPO/scripts/profile-dumps-check.awk" "$LOG" | grep -a 'WRONG' || true)
	[ -n "$DUMPS" ] && BAD=$(printf '%s\n%s' "$BAD" "$DUMPS" | sed '/^$/d')
fi
# #849: a boot that -b's own deadline ended.  The kernel says that it "has not
# ended", and the restart after it ends this run as the one after the census
# does: a boot of entry 43 whose idle loop went round inside the census for
# 295 seconds was said passed.  reset_after= asks for a deadline, and there it
# is the end that the boot is for (entry 42): the number tells the two apart,
# and the kernel's own is read off its source.
DEADLINE=$(sed -n 's/^#define[[:space:]]*RESET_AFTER_DEFAULT[[:space:]]*\([0-9]*\)[^0-9]*.*/\1/p' \
	"$REPO/uros/src/mach_kernel/x86_64/cpu/reset.c" 2>/dev/null | head -n 1)
LATE=$(grep -a "^reset: -b: ${DEADLINE:-[0-9]*} seconds since the scheduler started and the boot has not ended" "$LOG" | head -n 1 || true)
[ -n "$LATE" ] && BAD=$(printf '%s\n%s' "$BAD" \
	"NOT ENDED (#849), -b's deadline restarted it: $LATE" | sed '/^$/d')
# #661: a line with a character the screen draws as the replacement, because
# its font has no glyph for it.  That line does not read on the screen as on
# the wire, and on a machine with no serial port the screen is all there is.
# Read off the log, against the font's own table, by fbcons-no-glyph.py.
#
# 🔴 NOT FROM THE KERNEL'S COUNT, which is where this read it first.  The
# kernel counts them, but says the count when the quiet census reports, and a
# line printed after its last report was counted where nobody could read it:
# entry 9's "⚠️", which the bench prints after the census's last word, passed.
#
# 🔴 And its exit status is read, not only what it printed: through a pipe it
# was lost, and a check that could not read the table printed nothing, which
# passed (#661's review).  It says why on the one line it prints.
NOGLYPH_RC=0
NOGLYPH=$(python3 "$REPO/scripts/fbcons-no-glyph.py" "$LOG") || NOGLYPH_RC=$?
if [ "$NOGLYPH_RC" -ne 0 ]; then
	NOGLYPH="NO GLYPH (#661): the check could not run (exit $NOGLYPH_RC): $(printf '%s\n' "$NOGLYPH" | tail -n 1)"
else
	NOGLYPH=$(printf '%s\n' "$NOGLYPH" | sed '/^$/d; s/^/NO GLYPH (#661): line /')
fi
[ -n "$NOGLYPH" ] && BAD=$(printf '%s\n%s' "$BAD" "$NOGLYPH" | sed '/^$/d')
# #964: chora_test [18] updates crash_probe's given-up driver with a new
# build of crash_probe, under its name, whose line at a start says it came
# from an update's bytes.  The HAL starts it at once, and again after each
# death until it gives it up: the update's module at every start after the
# update, which [18]'s line counts, "after N" before it and "after M" at its
# end.  A HAL that started the driver with the module it had, or let the
# update go at a death, passes [18]'s count all the same (the fourth and fifth
# review rounds of 24/11).  The lines are counted against the starts the
# update had, as [18] read them, and what is said is the two numbers (the
# sixth round: counted against a whole row, a WRONG of [18]'s own, with fewer
# starts, had the HAL blamed for a module it never ran).  With no start after
# the update, nothing is said of it but [18]'s WRONG (the seventh round: "ran
# at 0 of the 0" was said of an update that never ran).
UPDATE_RAN=""
if grep -aq 'chora_test: \[18\] .*updated with a new build of it (0)' "$LOG"; then
	l18=$(grep -a 'chora_test: \[18\] ' "$LOG" | head -n 1)
	before=$(printf '%s\n' "$l18" | sed -n 's/.*, after \([0-9][0-9]*\); .*/\1/p')
	after=$(printf '%s\n' "$l18" | sed -n 's/.*updated with a new build of it (0): state -*[0-9]* after \([0-9][0-9]*\) (.*/\1/p')
	ran=$(grep -ac "crash_probe@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]: crash_probe dies at its start, as it is made to, from an update's bytes" "$LOG" || true)
	if [ -z "$before" ] || [ -z "$after" ]; then
		BAD=$(printf '%s\n%s' "$BAD" "UPDATE NOT READ (#964): chora_test [18]'s line gives no starts to count the update's runs against: $l18" | sed '/^$/d')
	elif [ "${ran:-0}" -lt $((after - before)) ]; then
		BAD=$(printf '%s\n%s' "$BAD" "UPDATE NOT RUN (#964): crash_probe's new build ran at ${ran:-0} of the $((after - before)) start(s) after its update, $before to $after" | sed '/^$/d')
	elif [ $((after - before)) -gt 0 ]; then
		UPDATE_RAN="crash_probe's update ran at $ran of the $((after - before)) start(s) after it, $before to $after"
	fi
fi
# #995: a notification bootstrap or the name server did not ask for and did
# not make, said without "from its self-test", is unexplained: one nobody
# expected, which they say where they panicked -- a dead-name request
# cancelled on a server's task port leaves bootstrap deaf to that death (the
# third review round of 24/11).  Each self-test's control, a port-deleted
# notice it does not owe, announced by its name, must be said unmarked under
# that name, and that one line, once, is explained: the mark said of it would
# be the mark said of a notice nobody owed, and a swap of the control's mark
# with the owed notice's, under their names, is read (the fourth round).  A
# second line the same as the control's stays, unexplained; an announcement
# whose name cannot be read is said; and the controls read are said before the
# verdict, whatever it is (the fifth and seventh rounds).  Its port is asked with its name: one name can come back
# on the other port (the sixth round).
CONTROLS_READ=""
UNMARKED=$(grep -a '\(bootstrap\|name_server\): a \(send-once\|port-deleted\|no-senders\|port-destroyed\|dead-name\) notification\(,\| for\|:\)' "$LOG" || true)
for who in bootstrap name_server; do
	ann=$(grep -a "$who: the self-test's control:" "$LOG" | head -n 1)
	[ -n "$ann" ] || continue
	ctl=$(printf '%s\n' "$ann" | sed -n 's/.*: the self-test.s control: a port-deleted notification for \(0x[0-9a-f]*\),.*/\1/p')
	port=$(printf '%s\n' "$ann" | sed -n 's/.*: the self-test.s control: a port-deleted notification for 0x[0-9a-f]*, on \(.*\), which it does not owe.*/\1/p')
	if [ -z "$ctl" ] || [ -z "$port" ]; then
		BAD=$(printf '%s\n%s' "$BAD" "CONTROL (#995): $who's control was announced, and its name or its port could not be read off its announcement: $ann" | sed '/^$/d')
		continue
	fi
	said=$(printf '%s\n' "$UNMARKED" | grep -nF "$who: a port-deleted notification for $ctl, on $port:" | head -n 1 | cut -d: -f1)
	if [ -n "$said" ]; then
		UNMARKED=$(printf '%s\n' "$UNMARKED" | sed "${said}d" | sed '/^$/d')
		CONTROLS_READ="$CONTROLS_READ${CONTROLS_READ:+; }$who's control $ctl said unmarked under its name, on $port"
	else
		BAD=$(printf '%s\n%s' "$BAD" "CONTROL (#995): $who's control, the port-deleted notification for $ctl it does not owe, was not said unmarked under its name, on $port" | sed '/^$/d')
	fi
done
[ -n "$UNMARKED" ] && BAD=$(printf '%s\n%s' "$BAD" "$(printf '%s\n' "$UNMARKED" | sed 's/^/UNASKED NOTIFICATION (#995): /')" | sed '/^$/d')
NBAD=$(test -n "$BAD" && printf '%s\n' "$BAD" | wc -l || echo 0)

echo
echo "=== verdict: $TESTS lines of the machine-dependent boot, under $VACCEL ==="
[ -z "$VFLAVOR_SAID" ] || echo "$VFLAVOR_SAID"
[ "$VFLAVOR" != release ] ||
	echo "  a release build, $VFLAVOR_FROM: nothing only a development build makes is asked of it (#1005, #1037)"
[ "$EXCUSED" -gt 0 ] && echo "  $EXCUSED excused: the TSC could not be calibrated, and its consumers said NOT ASKED (#508, #586)"
[ "$LOST_EXCUSED" -gt 0 ] && echo "  $LOST_EXCUSED excused: processor $WIDEN_LOST_CPU's timer interrupt, which 1061-widen-master-tick-lost dropped, found lost and its timer armed again (#1061)"
if [ "$UNKNOWNS" -gt 0 ]; then
	echo "  $UNKNOWNS UNKNOWN: asked, and the machine could not answer (#599)"
	grep -a "$UNKNOWN_VERDICT" "$LOG" | sed 's/^/    /'
fi
if [ "$UNASKED" -gt 0 ]; then
	echo "  $UNASKED NOT ASKED: this machine could not pose the question (#563)"
	grep -a "$NOT_ASKED" "$LOG" | sed 's/^/    /'
fi

if grep -aq "$MI_ENTRY" "$LOG"; then
	# The machine-dependent self-tests all passed -- setup_main is reached
	# only after them -- so from here the subject is the kernel.
	if grep -aq "$TERMINATOR" "$LOG"; then
		echo "  FAILED: trapped inside the machine-independent kernel with no"
		echo "          handler.  Everything before setup_main passed; what"
		echo "          follows is the first thing this kernel got wrong:"
		awk "/$MI_ENTRY/,0" "$LOG" | sed -n '2,20p' | sed 's/^/    /'
		echo "  log: ${RAWLOG:-$LOG}"
		exit 1
	fi
	# ⚠️ The excuse that used to live here is GONE, and its removal is the
	# point (#422).  It read "stopped at bootstrap_create -- no userland
	# bundle is loaded for this target yet", and a boot that stops there now
	# is a regression, not a known state.  An excuse outliving the condition
	# it excuses is how a harness reports a failure as a pass.
	if grep -aq "$EXPECTED_END" "$LOG"; then
		echo "  FAILED: stopped at bootstrap_create.  A 64-bit boot image"
		echo "          loads and runs since #422 -- this used to be the"
		echo "          expected end and is now a regression."
		echo "  log: ${RAWLOG:-$LOG}"
		exit 1
	fi
	if ! grep -aq 'startup: first thread' "$LOG"; then
		echo "  FAILED: entered setup_main and neither reached the first"
		echo "          thread nor trapped -- it is wedged, which is the case"
		echo "          #428 exists for"
		echo "  log: ${RAWLOG:-$LOG}"
		exit 1
	fi
elif grep -aq "$DOUBLE_FAULT" "$LOG"; then
	# The double-fault self-test, which is terminal by design: it never
	# reaches setup_main and `no handler' is how it succeeds.
	if ! grep -aq "$TERMINATOR" "$LOG"; then
		echo "  FAILED: the run never reached '$TERMINATOR' — it was cut short, so"
		echo "          the tests after that point did not run and cannot have passed"
		echo "  log: ${RAWLOG:-$LOG}"
		exit 1
	fi
elif grep -aq "$TERMINATOR" "$LOG"; then
	echo "  FAILED: halted before entering the machine-independent kernel."
	echo "          A trap with no handler, in a run that is not the"
	echo "          double-fault self-test, is the first thing this kernel"
	echo "          got wrong:"
	grep -an "$TERMINATOR" "$LOG" | head -1 | cut -d: -f1 \
		| while read -r n; do
			sed -n "$((n > 24 ? n - 24 : 1)),${n}p" "$LOG" | sed 's/^/    /'
		done
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
elif head -1 "$LOG" | grep -q '^qemu-system-x86_64: ' ||
     { head -1 "$LOG" | grep -qxF "$QEMU_STDERR_HEADER" &&
       sed -n 2p "$LOG" | grep -q '^qemu-system-x86_64: '; }; then
	# 🔴 A REFUSAL TO START IS NOT A RESULT, and it used to be reported as
	# one.  QEMU rejects a command line by printing one line and exiting,
	# and every check below reads a log that never had a kernel in it --
	# so the verdict came out as "the run was cut short, so the tests after
	# that point did not run", which is a statement about a boot that never
	# happened.  Six times in one session, each one investigated as though
	# the kernel were at fault (#517).
	#
	# 🔑 The two are different findings and must not share a sentence: one
	# says the kernel is wrong, the other says the CALLER is.  The line
	# that was believed for hours came from a shell that does not
	# word-split unquoted expansions, so `-smp 4' reached qemu as a single
	# argument.  Nothing about the kernel was involved.
	echo "  FAILED: qemu refused to start — this says nothing about the"
	echo "          kernel, and the command line is where to look:"
	grep -vxF "$QEMU_STDERR_HEADER" "$LOG" | sed -n '1,3p' | sed 's/^/    /'
	echo "    (arguments passed through: $RUN_ARGS)"
	echo "  log: ${RAWLOG:-$LOG}"
	exit 3
elif [ ! -s "$LOG" ] || head -1 "$LOG" | grep -qxF "$QEMU_STDERR_HEADER"; then
	# Started, said nothing at all -- the guest, that is: qemu's own lines,
	# kept apart since #613, are no output of the kernel's.  A third thing again: not a refusal,
	# because qemu printed no complaint, and not a truncated boot, because
	# there is nothing to truncate.
	echo "  FAILED: qemu started and produced no output whatsoever — the"
	echo "          serial console never carried a byte, so the kernel was"
	echo "          never reached"
	echo "  log: ${RAWLOG:-$LOG}"
	exit 3
else
	echo "  FAILED: the run reached neither setup_main nor an end it announces"
	echo "          — it was cut short, so the tests after that point did not"
	echo "          run and cannot have passed"
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
fi

# Said beside a failure that is a line which never appeared, where the reader
# is looking.
missing_line_context() {
	# #624: a test a panic cut short never reports, and a run that fails
	# here never reaches the list of unexplained lines where the panic is
	# named -- so it is named here, whole or by the backtrace its shredded
	# first line left.
	_panic=$(grep -aE "$PANIC_RE" "$LOG" | grep -av "$EXPECTED_END" | head -1)
	if [ -n "$_panic" ]; then
		echo "          the machine had panicked (#624):"
		echo "            $_panic"
	fi
	# #1117: and a WRONG, which the list of unexplained lines would have shown.
	# A check that fails here exits before that list: a test that said WRONG
	# and then went quiet was said never to have ended, and its WRONG, what
	# failed the boot, was in no line of the verdict.  The lines are the list's
	# own, the panic named above and the lines in pieces named below left out.
	_bad=$(printf '%s\n' "$BAD" | grep -avE "$PANIC_RE" |
	       grep -av -e '^PANIC (#624)' -e '^GARBLED (#578)' | sed '/^$/d')
	if [ -n "$_bad" ]; then
		echo "          and $(printf '%s\n' "$_bad" | wc -l) unexplained (#1117):"
		printf '%s\n' "$_bad" | sed 's/^/            /'
	fi
	# #578: "never did" is also what a line looks like when it arrived in
	# two pieces with another program's output between them.  If the wire
	# has such lines, they are shown here.
	_garbled=$(awk -f "$REPO/scripts/garbled-lines.awk" "$LOG")
	if [ -n "$_garbled" ]; then
		echo "          it may have arrived in pieces -- these lines carry two"
		echo "          programs' output (#578, #544):"
		printf '%s\n' "$_garbled" | sed 's/^/            /'
	fi
	# #1018: or it never reached the wire at all.
	klog_loss_context
}

# 🔴 THE DISK CONTROLLERS ON THE BOARD MUST HAVE ATTACHED (#591).
#
# Nothing asked, and eight boots that lost the AHCI controller were reported
# passed: its driver says `failed', `timed out' and `refused', which the scan
# for WRONG and FAIL does not match; cap_test said its arm "did not run on that
# controller" and went on to ALL TESTS PASSED; and nothing that reads those
# disks had to have run.  What this script put on the board is in the run's
# conditions, so --judge on the log asks the same; disks-attached.sh asks it,
# and says why the requirement is not read off the boot.
#
# ⚠️ Before the tests' own pairs below: ext_server, xfile_test and cap_test's
# disk arms read these disks, and a controller that never attached would be
# reported as whichever of them stopped first.
#
# 🔴 Its exit status is read, as fbcons-no-glyph.py's is (#661): a check that
# could not run must not pass by printing nothing.
DISKS_RC=0
DISKS=$("$REPO/scripts/disks-attached.sh" "$LOG" 2>&1) || DISKS_RC=$?
case $DISKS_RC in
0)	[ -z "$DISKS" ] || printf '%s\n' "$DISKS" ;;
1)	printf '%s\n' "$DISKS"
	missing_line_context
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1 ;;
*)	echo "  FAILED: the disk controllers could not be asked (disks-attached.sh, exit $DISKS_RC):"
	printf '%s\n' "$DISKS" | sed 's/^/    /'
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1 ;;
esac

# 🔴 AND THE HAL MUST HAVE LISTED EVERY PCI FUNCTION ON THE BOARD (#1040).
#
# pci_scan reads a slot's functions past 0 only when function 0 says the
# device has them; a scan that misread that bit would lose them, and nothing
# the boot prints could say so.  qemu's own monitor said what the board has,
# in the run's conditions; pci-listed.sh holds the HAL's lists to it, and its
# exit status is read as disks-attached.sh's is.
PCI_RC=0
PCI=$("$REPO/scripts/pci-listed.sh" "$LOG" 2>&1) || PCI_RC=$?
case $PCI_RC in
0)	[ -z "$PCI" ] || printf '%s\n' "$PCI" ;;
1)	printf '%s\n' "$PCI"
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1 ;;
*)	echo "  FAILED: the HAL's PCI functions could not be held to the board (pci-listed.sh, exit $PCI_RC):"
	printf '%s\n' "$PCI" | sed 's/^/    /'
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1 ;;
esac

# 🔴 AND EVERY PROCESSOR ON THE BOARD MUST HAVE COME UP (#1122).
#
# One that was woken and never reported in is WRONG by the kernel's own line.
# One that the kernel never counted is not: it is a smaller machine to every
# line that comes after, and at two processors each test that needs a second
# one said that it had none to ask with, and the boot passed.
CPUS_RC=0
CPUS=$("$REPO/scripts/cpus-online.sh" "$LOG" 2>&1) || CPUS_RC=$?
case $CPUS_RC in
0)	[ -z "$CPUS" ] || printf '%s\n' "$CPUS" ;;
1)	printf '%s\n' "$CPUS"
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1 ;;
*)	echo "  FAILED: the kernel's processors could not be held to the board (cpus-online.sh, exit $CPUS_RC):"
	printf '%s\n' "$CPUS" | sed 's/^/    /'
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1 ;;
esac

# 🔴 A PROGRAM BOOTSTRAP COULD NOT LOAD (#778).  It says so in one line and
# waits at its prompt for another name (#541), and none of that program's
# pairs ever opens, so nothing else here asks after it.  With stage 2's pair --
# the loads off the boot disk happened -- this is what asks each program
# bootstrap loads to have started: a program's own pairs ask only what it says
# once it has.
if grep -aq 'boot_load_program failed' "$LOG"; then
	echo "  FAILED: bootstrap could not load a program, and stopped at its prompt (#778, #541):"
	grep -a -B1 'boot_load_program failed' "$LOG" | head -n 6 | sed 's/^/    /'
	missing_line_context
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
fi

# A test boot has to reach its own verdict (#461).
#
# Entry 5 is the preemption test, and its failure mode is SILENCE by design:
# without preemption the first thread scheduled runs forever and prints
# nothing. That is only a failure if somebody is asking. Nobody was -- a run
# that announced the test and then stopped dead had every other box ticked
# (it entered setup_main, it reached the first thread, it trapped on nothing)
# and was reported as passed.
#
# So: having started, it must finish. This is the general shape -- a boot that
# exists to answer a question fails when the question goes unanswered.
#
# ── One mechanism, not one arm per test (#408) ─────────────────────────────
#
# This was written for preempt_test and then copied for the thread state
# dispatch, and the third test proved the copying was the bug: fpu_stress
# announced "3 threads on processor 1" on a machine that had dropped to
# battery, ran out of watchdog before its verdict, and was reported as PASSED,
# because nobody had copied the arm a third time. A rule that has to be
# restated for each new test is a rule that is missing for the newest one.
#
# So the list is the thing to add to, and it is one line per test.
must_report() {
	# $1 the line that says it started · $2 the line that says it finished
	# $3 what the silence means · $4 the test's name, where $1's prefix is
	# not one ("UrMach x86-64: ...")
	grep -aq "$1" "$LOG" || return 0
	if grep -aq "$2" "$LOG"; then
		echo "  ${4:-${1%%:*}}: reported"
		return 0
	fi
	echo "  FAILED: '$1' appeared and '$2' never did."
	echo "          $3"
	missing_line_context
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
}

# 🔴 #619: A BOOT SAYS WHETHER ITS DEVICES ARE CONFINED, AND IT IS WHAT ITS BOARD
# AND ITS COMMAND LINE MAKE IT.
#
# Isolation is the default, and a boot that lost it passes every test there is:
# the drivers work as well without it.  The kernel ends its IOMMU part with two
# lines, one of interrupts and one of DMA, and they are asked here of the run's
# own conditions: the engine --iommu put on the board, and iommu= on the entry's
# line of this tree's grub.cfg.  A board with an engine may still say OFF, for a
# reason of its firmware's or of the engine's that the kernel names -- of DMA
# the three that decline translation, which QEMU's engines never give; of
# interrupts any, since under KVM most cannot remap them -- and what may not be
# is an OFF nobody asked for, or an ON of a boot told not to.  Not asked of a
# log without conditions, as the bare metal's, nor of an engine the caller put
# on the board by hand.
entry_iommu_word() {	# entry
	awk -v want="$1" '
		/^menuentry/ { n++ }
		n - 1 == want && $1 == "multiboot2" {
			for (i = 2; i <= NF; i++)
				if ($i ~ /^iommu=/) { print substr($i, 7); exit }
		}' "$REPO/uros/src/mach_kernel/x86_64/boot/grub.cfg"
}
engines_as_asked() {
	_board=$(sed -n 's/^  iommu:        \([a-z0-9-]*\)$/\1/p' "$LOG" | tail -n 1)
	[ -n "$_board" ] || return 0
	grep -aq 'iommu words decoded and encoded' "$LOG" || return 0
	! grep -a '^  command:      ' "$LOG" | grep -q -- '-device [a-z]*-iommu' || return 0
	_entry=$(sed -n 's/^  entry:        \([0-9][0-9]*\)$/\1/p' "$LOG" | tail -n 1)
	_word=$(entry_iommu_word "${_entry:-0}")
	_dma='IS ON — |is off — (the firmware asking|an engine of a pci segment|engines whose largest)'
	_irq='IS ON — |is off — '
	_irq_never='asked for it|no engine remaps here'
	case $_board in
	none)		_dma='is off — this machine has no remapping hardware'
			_irq='is off — no engine remaps here'; _irq_never='' ;;
	amd-xt-notrans)	_dma='is off — an engine translates nothing' ;;
	esac
	case $_board:$_word in
	none:*)		;;
	*:off)		_dma='is off — iommu=off asked for it'
			_irq='is off — iommu= asked for it'; _irq_never='' ;;
	*:interrupts)	_dma='is off — iommu=interrupts asked for it' ;;
	*:dma)		_irq='is off — iommu= asked for it'; _irq_never='' ;;
	esac
	engine_state_said "dma isolation" "$_dma" ""
	engine_state_said "interrupt remapping" "$_irq" "$_irq_never"
}
engine_state_said() {	# what, the EREs it is to be said by, and one of them never
	_said=$(grep -a "UrMach x86-64: $1 " "$LOG" | tail -n 1)
	if printf '%s\n' "$_said" | grep -qE "UrMach x86-64: $1 ($2)" &&
	   { [ -z "$3" ] || ! printf '%s\n' "$_said" | grep -qE "$3"; }; then
		echo "  $1: as the board and the command line make it (#619)"
		return 0
	fi
	echo "  FAILED: $1 is not what this board and this command line make it (#619)."
	echo "          The board's engine: $_board; iommu= on entry ${_entry:-0}'s line: ${_word:-not there}."
	echo "          The kernel said: $(printf '%s' "${_said:-nothing of it}" | cut -c1-200)"
	missing_line_context
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
}

# #1117: must_report of a pair asked of each instance apart --
# must_report_keyed MODE START END KEY WHY NAME, MODE and KEY as keyed_unended
# reads them, WHY and NAME as must_report's.
must_report_keyed() {
	grep -aq "$2" "$LOG" || return 0
	_unended=$(keyed_unended "$1" "$4" "$2" "$3" "$LOG")
	if [ -z "$_unended" ]; then
		echo "  $6: reported, by each instance (#1117)"
		return 0
	fi
	echo "  FAILED: '$2' appeared and '$3' never did, for each of these (#1117):"
	printf '%s\n' "$_unended" | sed 's/^/            /'
	echo "          $5"
	missing_line_context
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
}

# #586: NOT ASKED is an ending too -- without a calibrated TSC neither test can
# be timed, and the kernel says so in the word counted above.  Demanding PASS
# failed a boot for a question the kernel had correctly declined.
# #412, #437: the PCID and global-pages modes are said early, and the probes
# that ask them run at the end of the machine-dependent boot.  A probe dropped
# from the boot, or a boot that stopped before it, said the mode and nothing
# else (the cloud audit of 14/10).
must_report 'UrMach x86-64: PCID ' 'pcid_test: ' \
	'pcid_test prints at least one line on every boot that runs it, NOT ASKED included (#412).' \
	pcid_test
must_report 'UrMach x86-64: global pages ' 'UrMach x86-64: \(a page narrowed after a split\|global pages are off, so a split\|no frame for the global split probe\|the probe.s frame has no entry\|no processor online besides the one that\|the direct map is already 4 KiB\|the probe.s page did not split\)' \
	'The global split probe ends in its summary line or in one of the lines that say why it could not ask (#437).' \
	'global split probe'
# #318: the timebase's source is said as soon as the TSC is measured, in every
# boot and by release kernels too, since it is what the time is read from; and
# tsc_agree, once the processors are in the scheduler, says whether their
# counters agree with the master's, or why it could not ask.
must_report 'UrMach x86-64: timestamp counter measured' 'UrMach x86-64: timebase: on ' \
	'The kernel measured its TSC and never said what its timebase reads the time from: it stopped between the two, or the line was lost (#318).' \
	'the timebase'"'"'s source'
must_report 'startup: [0-9]* processors in the scheduler' 'tsc_agree: \(the counters of [0-9]* processor\|[0-9]* of [0-9]* processor(s) read a counter behind\|NOT ASKED\)' \
	'The kernel put its processors in the scheduler and never said whether their counters agree with the master'"'"'s: tsc_agree did not run, or did not end (#318).' \
	tsc_agree
# #977: the boot's plain-MSI test, on a board with QEMU's edu device (--edu).
# Its one wait, for the device's message, is bounded and said either way; a
# stop after its first line is a stop inside device_md_msi_register() or in
# the device's configuration space.
must_report 'UrMach x86-64: plain MSI: the edu device at ' 'UrMach x86-64: plain MSI: \(given back, \|the edu device at .*WRONG\)' \
	'The plain-MSI test names the device it found, then ends in the line that says what giving it back left, or in a WRONG that says why it could not go on (#977).' \
	'plain MSI test'
# #1117: a pair's end is each line the test can end in once it has started,
# its own failure among them.  must_report exits before the unexplained lines
# are listed, so a pair that waited for PASS alone said a test that ended in
# its own WRONG had never ended -- FAILED, but for a reason that was not so --
# and the WRONG itself was never shown.  With the failure taken here, the pair
# is reported and the list below shows the WRONG as what failed the boot.
# Each end is read in the test's source: its three words (#563), and its
# summary of failures where it has one.  state_test's pair is its second
# half's, -G's, whose PASS is said "through thread_get_state": the flavour
# dispatch before it says PASS too, and is no end of this.  And no count is in
# a pattern: `PASS — 11' took 110 to 119, and `3 threads' a change of
# FPU_STRESS_THREADS for a start that never came.
must_report 'preempt_test: starting' 'preempt_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Its failure mode is silence: a processor never taken from a thread that will not yield prints nothing at all (#459/#461).'
must_report 'fpu_stress: [0-9]* threads on processor' 'fpu_stress: \(PASS\|WRONG\|NOT ASKED\|[0-9]* of [0-9]* threads came back wrong\)' \
	'The threads hold vector state for a second and then report; a boot cut short before that answers nothing (#408).'
must_report 'state_test: the target is parked' 'state_test: \(PASS — [0-9]* checks through thread_get_state\|WRONG\|NOT ASKED\|[0-9]* of [0-9]* checks through the entry points failed\)' \
	'thread_get_state() on a target that never stops waits for it for ever, and waiting for ever looks exactly like a short run (#408).'
must_report 'ast_test: arming AST_APC' 'ast_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'A kernel that takes AST_APC on a ring-0 return panics in the first round; one that hangs instead is the same defect with its quiet face (#463).'
must_report 'ioapic_race: racing' 'ioapic_race: \(PASS\|WRONG\|NOT ASKED\)' \
	'Both sides are bounded and the verdict is printed either way; a run that stops after the start line has stopped inside the race (#599).'
must_report 'msi_race: racing' 'msi_race: \(PASS\|WRONG\|NOT ASKED\)' \
	'Both sides are bounded and the verdict is printed either way; a run that stops after the start line has stopped inside the race (#598).'
must_report 'spl_test: starting' 'spl_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every thread stops on a count or a clock and the verdict is printed either way; a run that stops after the start line has stopped inside the raises, which is the face of #526 that stops a machine (#526).'
must_report 'shootdown_test: \[1\] starting' 'shootdown_test: \[1\] \(PASS\|WRONG\|NOT ASKED\)' \
	'Every remapper stops on a count or a clock and the verdict is printed either way; a run that stops after the start line has stopped inside a shootdown (#638).'
must_report 'shootdown_test: \[2\] starting' 'shootdown_test: \[2\] \(PASS\|WRONG\|NOT ASKED\)' \
	'A cross-call sent to its own sender never returns: it ends the boot with a panic that names it.  A run that stops after the start line without that panic has stopped somewhere else inside the calls (#638).'
must_report 'rcu_tick: starting' 'rcu_tick: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait on either side is bounded and the verdict is printed either way; a run that stops after the start line has stopped inside a read section or in a grace period that does not end (#649).'
must_report 'sprintf_test: starting' 'sprintf_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Both sides make a fixed number of calls and the verdict is printed either way; a run that stops after the start line has stopped inside sprintf(), whose lock one side never gave back (#655).'
must_report 'clear_wait_test: starting' 'clear_wait_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'The rounds are a fixed number and the waker stops on a flag, so the verdict is printed either way; a run that stops after the start line has stopped in a clear that waits for a waker that never finishes, or has panicked in assert_wait() on a wait left behind (#599).'
must_report 'wakee_test: starting' 'wakee_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'The wakee is held for two seconds at most and every other wait is bounded, so the verdict is printed either way; a run that stops after the start stopped in the test.'
must_report 'census_test: starting' 'census_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'The victims end on their own and the walk is one pass under a lock, so the verdict is printed unless the walk does not come back; a run that stops after the start line has faulted or looped inside the census, on a thread freed under it (#657).'
must_report 'census_test: \[storm\] starting' 'census_test: \[storm\] \(PASS\|WRONG\|NOT ASKED\)' \
	'One thread works for a time and another sends calls until a count or two seconds, and the wait for both is bounded; a run that stops after the start line has stopped in a cross-call, or in the census that spoke in the middle of the storm (#805).'
must_report 'census_test: \[naps\] starting' 'census_test: \[naps\] \(PASS\|WRONG\|NOT ASKED\)' \
	'Naps of a tick each until six seconds have gone by, verdict printed either way; a run that stops after the start line has lost a timeout, or was restarted under -b by a census that took the naps for a stop (#805).'
must_report 'census_test: \[hold\] starting' 'census_test: \[hold\] \(PASS\|WRONG\|NOT ASKED\)' \
	'One sleep of six seconds, verdict printed either way; a run that stops after the start line has lost that timeout, or was restarted under -b by a census that was not held (#805).'
must_report 'refused_fault_test: starting' 'refused_fault_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Each probe stores and fetches a fixed number of times and the verdict is printed either way; a run that stops after the start line has a probe spinning on a protection fault that vm_fault keeps answering success to, retried for ever (#750).'
must_report 'mutex_uaf_test: starting' 'mutex_uaf_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'One mutex_unlock() through the release window, verdict printed either way; a run that stops after the start line has the ablated release spinning on an interlock the probe left clear and then held, or faulting inside the freed mutex (#753).'
must_report 'timer_ref_test: starting' 'timer_ref_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait is bounded by the clock'"'"'s ticks and the verdict is printed either way; a run that stops after the start line has stopped in a wait for a sleeper, its timer or the reaper that the ticks did not end (#787).'
must_report 'pset_test: starting' 'pset_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Each of the two set calls is bounded by the clock'"'"'s ticks and the verdict is printed either way; a run that stops after the start line has a call asleep on the thread mutex it holds, and the set'"'"'s lock with it (#787).'
must_report 'kthread_test: starting' 'kthread_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait is bounded by the clock'"'"'s ticks and the verdict is printed either way; a run that stops after the start line has a thread made in the memory of one that ended faulting as the first one'"'"'s creator resumes it (#1073).'
must_report 'assign_test: starting' 'assign_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Each call is made by a thread of its own and waited for five seconds at most, so the verdict is printed either way; a run that stops after the start line has faulted on a thread that ended, or on the link of one, as its set changed (#1073).'
must_report 'rr_resume_test: starting' 'rr_resume_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait is bounded by the clock'"'"'s ticks and the threads stop on a flag this one sets, so the verdict is printed either way; a run that stops after the start line has two round-robin threads that never let this one run again (#787).'
must_report 'turn_test: starting' 'turn_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait is bounded by the clock'"'"'s ticks and the threads leave on a flag this one sets, so the verdict is printed either way; a run that stops after the start line has a spinner that this thread never runs beside, or the scan of the run queues looping on one (#1189).'
must_report 'slice_test: starting' 'slice_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait is bounded by the clock'"'"'s ticks and the two threads leave on a flag this one sets, so the verdict is printed either way; a run that stops after the start line has a spinner whose slice never ends, and this thread asleep for a callout that the clock no longer brings (#1027).'
must_report 'dispatch_test: starting' 'dispatch_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait is bounded by the clock'"'"'s ticks and the verdict is printed either way; a run that stops after the start line has H or L woken and never run (#787).'
must_report 'passover_test: starting' 'passover_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Each round blocks once and the spinner stops on a flag, so the verdict is printed either way; a run that stops after the start line has this thread never given its processor back (#787).'
must_report 'bound_ipi_test: starting' 'bound_ipi_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait is bounded by the clock'"'"'s ticks and the threads stop on a flag, so the verdict is printed either way; a run that stops after the start line has X woken and never run on its processor (#787).'
must_report 'depress_ref_test: starting' 'depress_ref_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait is bounded by the clock'"'"'s ticks and the worker stops on a flag, so the verdict is printed either way; a run that stops after the start line has the worker never let go (#787).'
must_report 'doassign_test: starting' 'doassign_test: \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait is bounded by the clock'"'"'s ticks, so the verdict is printed either way; a run that stops after the start line has thread_doassign() wedged on the set'"'"'s mutex (#787).'
must_report 'delay: starting' 'delay: \(PASS\|WRONG\|NOT ASKED\)' \
	'Each of the three waits ends when its own counter has moved far enough, and the verdict is printed either way; a run that stops after the start line has stopped inside a wait whose counter does not move (#624).'
must_report 'profile_entry: starting' 'profile_entry: \(PASS\|WRONG\|NOT ASKED\)' \
	'The monitor waits twenty seconds at most and the verdict is printed either way, while the userland is still booting; a run that ends after the start line without it has a monitor that never woke, or spinners that never stopped (#622).'
must_report 'boot_probe: the startup handed me argv\[0\]' 'boot_probe: the startup handed me argv\[0\] = boot_probe' \
	'boot_probe prints this line whole, with one mach_print() (#644).  A line that starts and never names it was cut after the prefix by another processor'"'"'s output -- where the GARBLED check does not look, since a cut after a space passes it (#578) -- and the name stands alone further down.'
must_report 'swap_disable: \[1\] starting' 'swap_disable: \[1\] \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait in the arm is bounded and the verdict is printed either way.  A second swap-in of the same stack ends the boot in the assertion of thread_doswapin(); a run that stops after the start line without that panic has stopped inside thread_swap_disable() (#642).'
must_report 'swap_disable: \[2\] starting' 'swap_disable: \[2\] \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait in the arm is bounded and the verdict is printed either way.  A run that stops after the start line has stopped inside the swapper scan or inside thread_swap_disable() (#642).'
must_report 'swap_disable: \[3\] starting' 'swap_disable: \[3\] \(PASS\|WRONG\|NOT ASKED\)' \
	'Every wait in the arm is bounded and the verdict is printed either way.  A run that stops after the start line has stopped inside thread_swap_disable() or the swap-in it waits for (#642).'
# ⚠️ The terminator matches any count, not `3 of 3'.  A run that reported "2 of
# 3" DID finish and its failing arm is already caught as a WRONG line; asking
# here for the passing count as well would report one defect as two, and would
# report a cut-short run and a failed arm as the same thing.  This line asks
# only whether the program reached its own last sentence (#407).
# ⚠️ The arm COUNT is not in these patterns, deliberately.
#
# 🔑 "Already caught as a WRONG line" was true only of an arm that printed one:
# an arm that failed without a line showed as a smaller N, and nothing read N
# (#1106).  Each test's count is of the arms it asked now, and its summary says
# " -- WRONG" itself when fewer passed -- "2 of 3 arms passed -- WRONG" -- which
# the unexplained scan reads like any other; scripts/self-test-words.py names a
# summary that cannot say it.  The terminator still matches the summary's
# start, so a failing run ends the wait as a passing one does.
#
# 🔥 It was: `act_test: [0-9] of 4 arms passed'.  Adding a fifth arm to
# act_test (#474) left the test passing and this harness unable to see that it
# had finished, so a green run reported "180s elapsed and the kernel never
# reached an end this script recognises".  The test and the harness were two
# halves that had to agree and nothing compared them -- which is the defect
# class this project keeps finding, arriving here in its own tooling.
#
# The count was never being CHECKED by these patterns; it was only part of the
# shape they matched.  Whether the arms passed is decided by the unexplained
# scan below, which reads WRONG lines -- the summary's own among them (#1106).
# So dropping it costs nothing and makes the coupling impossible rather than
# merely documented.
must_report 'cow_test: started' 'cow_test: [0-9]* of [0-9]* arms passed' \
	'It forks a task with inherit_memory, which is the first thing on this target ever to call vm_map_fork; a kernel that cannot do it dies inside task_create and prints nothing further (#407).'

must_report 'act_test: started' 'act_test: [0-9]* of [0-9]* arms passed' \
	'It was in NEITHER list until #425 -- not the one that ends the run and not the one that fails it for silence -- so it could start, stop dead, and be reported as a pass by omission.'

must_report '=== sig_test (' '\(=== sig_test: [0-9]* PASS, [0-9]* FAIL ===\|sig_test: proc_server never appeared -- WRONG\)' \
	'It sends signals through proc_server, and ends in its count of passes and failures, whatever the count, or in its WRONG when proc_server never came: the unexplained lines take a count of failures that is not none, and the WRONG, so a failure of its own is shown as one (#496, #1117).' \
	sig_test

must_report 'hello_exec: hello from exec_server' 'hello_exec: AUXV AT_PAGESZ (tag=6) = 0x0000000000001000' \
	'exec_server started it and the initial stack did not say what a page is, in words of this target: a layout of the wrong width reads the tag from one place and the value from another (#421).' \
	hello_exec

# #1123: the parent of a program with no library sees that it ended, and not
# what it had done: proc_server has one status for one that was killed, that
# ended itself and that faulted.  So where musl_test says that such a program
# ended by itself, the program's last line must be there; one that never came
# to run was passed, and nothing said so.
must_report 'musl_test: \[15\] /hello_exec ended by itself' 'hello_exec: AUXV end' \
	'musl_test told /hello_exec to say all it says and to end, and it ended with its last line not said: it faulted, or was ended by somebody else (#1123).' \
	'musl_test [15]'

must_report 'bootfb_test: started' 'bootfb_test: [0-9]* of [0-9]* arms passed' \
	'It asks the HAL which driver it started for the display device, every tenth of a second for ten seconds, and waits for nothing else but the HAL'"'"'s name, so silence is a stop inside the HAL or its answers (#970).  Without a display device it says NOT ASKED and counts 0 of 0.'

must_report 'display_test: started' 'display_test: [0-9]* of [0-9]* arms passed' \
	'It waits ten seconds at most for bootfb'"'"'s control port, then asks it eight times, each a reply or a refusal at once, and waits once more, a second at most, for the session'"'"'s end, so silence is a stop inside bootfb'"'"'s chora, the kernel or cap_server (#970).  It is the last line of bootfb.conf and its count ends the run.  Without a display device it says NOT ASKED and counts 0 of 0.'

must_report 'fbpanic: started' 'fbpanic: .* holds the screen; asking the kernel for its debugger\|fbpanic: NOT ASKED\|fbpanic: .*-- WRONG' \
	'It waits ten seconds at most for bootfb'"'"'s control port, then asks the kernel for its debugger, which panics, so silence is a stop inside bootfb'"'"'s chora or the HAL before it (#499).  Its panic ends the run of fbpanic.conf.'

# #1117: and gpu_server's word on its display, which #1108's check below reads
# the absence of: a session on it, none and why, or no display named.  The run
# did not wait for it, and a boot that reached its end line before gpu_server
# had its session was failed for a session it was about to have.
must_report '=== gpu_server (skeleton' 'gpu_server: \(display: \(.*'"'"'s session, \|no session on \|.* answers .*: not drawn on\|cap_server issued no capability\|the HAL names no display device\)\|the HAL named no display device\|the HAL'"'"'s check-in could not be waited for\)' \
	'gpu_server says what became of the display it looks for -- its session on it, none and why, or no display named -- and #1108'"'"'s check asks the session of a boot whose bootfb drove the display: one that never said it stopped short of its display, waiting for the HAL or for the display'"'"'s driver (#1108, #1117).' \
	gpu_server

must_report 'gpu_test: started' 'gpu_test: [0-9]* of [0-9]* arms passed' \
	'It waits ten seconds at most for gpu_server to check "gpu" in, then asks it twice and writes, and waits on text_sync, which gpu_server answers once all of it is drawn; then it kills the display'"'"'s driver and waits ten seconds at most for the HAL to start it again before its last text_sync, so silence is a stop inside gpu_server, its session on the display'"'"'s driver, the driver itself or the HAL (#970).  It is the last line of gpu.conf and its count ends the run.'

must_report 'gpustat: started, a bench' 'gpustat: ended' \
	'Entry 77 (#204): it waits for cap_server and gpu_server to check in, reads the counters once, then times 20 000 query_stats round trips carrying their token and as many on a handle opened with it, and says it ended -- WRONG when a call failed -- so silence is a stop inside gpu_server or a wait for a server that never came.'

must_report 'chora_test: started' 'chora_test: [0-9]* of [0-9]* arms passed' \
	'It starts chora on the network card twice and waits for each, every wait bounded at 30 s, so silence is a stop inside exec_load(), inside the HAL or inside the kernel it asks about the claim (#963).  It is the last line of chora.conf and its count ends the run.'

# #977: and edu_probe's chora, on QEMU's educational device, in a pair of its
# own: the pair below was met by the network card's chora alone, and the boot
# could end on chora_test's count before edu_probe's last line.  #1117 asks
# every chora by its device, and this pair is asked first, so that a chora on
# edu that never ended is said in edu_probe's words, as 821-refusal-keeps-
# queue-lock expects it said.
must_report_keyed count 'edu_probe@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]: claimed ' 'edu_probe@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]: \(edu_probe drives the device\|.* did not take the device\|.* did not load\)' \
	'@\([0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]\): ' \
	'The chora on the edu device claimed it and never said whether edu_probe took it.  edu_probe waits a second for its interrupt and three for each half of its DMA round trip, and says so either way (#977, #978).' \
	edu_probe

# #1117: asked of each device apart.  A chora on one device claimed it and
# stopped dead passed beside any other chora's end; and the module that did
# not load was asked as "modules/... did not load", which chora has not said
# since it was given its module, and which another chora's end stood in for.
must_report_keyed count '@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]: claimed ' '@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]: \(.* drives the device\|.* did not take the device\|.*, the module it was given, did not load\)' \
	'@\([0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]\): ' \
	'A chora claimed its device and never said whether its module took it.  It says so either way, so a stop here is a module that did not come back from attaching to its device -- a wait for an interrupt with no bound, or a fault (#963).' \
	chora

must_report 'modload_test: started' 'modload_test: [0-9]* of [0-9]* arms passed' \
	'It fetches the modules of two pools from bootstrap and dlopens them, and nothing in it waits, so silence is a stop inside the module pool, inside libdl or inside the code of a module (#973).  chora.conf waits for it before it starts chora_test.'

# #964: the HAL says, for each device it finds, which module of the device's
# pool declares it.  Each pair here is a device's line and the decision that
# line must end in: the network card's chora_probe, which declares QEMU's two
# cards by vendor and device, and edu's edu_probe, on a board with --edu.  A
# HAL that decided otherwise writes the device's line all the same, with
# another ending, and the pair says which.  chora_probe is on the disk and in
# no pool of the bundle: at its scan the HAL finds none for the card, and
# leaves it to others or waits for "/"; once "/" is served it reads the disk's
# pools for the devices that waited, which the second pair asks for the card.
must_report_keyed once 'hal: [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] 8086:\(100e\|10d3\) class 0200[0-9a-f][0-9a-f]: ' 'hal: [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] 8086:\(100e\|10d3\) class 0200[0-9a-f][0-9a-f]: no module of the bundle.s net declares it' \
	'hal: \([0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]\) ' \
	'The HAL named the network card and did not say that no module of the bundle declares it, chora_probe being on the disk alone: its line says what it decided instead (#964).' \
	'the HAL on the network card'
must_report 'hal: "/" is served: the disk.s pools are read' 'hal: [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] 8086:\(100e\|10d3\) class 0200[0-9a-f][0-9a-f]: \(net/chora_probe\.so, on the disk, declares it\|no module of the bundle.s net declares it, and the HAL.s line leaves class 020000\)' \
	'The HAL read the disk.s pools and did not say that chora_probe, on the disk, declares the card, nor had it left the card to others: its line says what it decided instead (#964).' \
	'the HAL on the card, from the disk'
must_report_keyed once 'hal: [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] 1234:11e8 class ' 'hal: [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] 1234:11e8 class [0-9a-f]*: misc/edu_probe\.so declares it' \
	'hal: \([0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]\) ' \
	'The HAL named the edu device and did not say that edu_probe drives it, which declares edu by its vendor and device: its line says what it decided instead (#964).' \
	'the HAL on edu'
# And where the HAL's line leaves the network class to others, the card is left:
# irq_claim_test drives it there, and a chora the HAL started would fight it for
# the claim.  The pair's first line is the HAL's own, said only in those lists.
must_report 'hal: class 0x020000 left to others by its line' 'hal: [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] 8086:\(100e\|10d3\) class 0200[0-9a-f][0-9a-f]: no module of the bundle.s net declares it, and the HAL.s line leaves class 020000' \
	'The HAL was told to leave the network class to others and did not say the card was left: its line says what it decided instead (#964).' \
	'the HAL leaving the card'
# #964: a driver stopped or updated through the HAL, as chora_test [12], [15]
# and [16] ask, ends by the HAL's own hand, and its death is no crash: the HAL
# says so at the death.  A death taken for a crash says instead that the chora
# is started again after a delay -- which for an update starts the new module
# all the same, one start, so that chora_test's count cannot tell it: these
# lines can.  The update's pair names edu_next, since [13]'s start of the card
# and [16]'s of edu write lines of the same shape.
must_report_keyed count 'hal: the chora of [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] is stopped on request' 'hal: the chora of [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] was stopped on request: it is not started again' \
	'hal: the chora of \([0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]\) ' \
	'The HAL ended a chora it was asked to stop and did not say, at its death, that it is not started again: it took the death for a crash, or never heard of it (#964).' \
	'the HAL stopping a driver'
must_report_keyed count 'hal: the driver of [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] is updated on request: misc/edu_next\.so' 'hal: the chora of [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7] is started on request, with misc/edu_next\.so: start' \
	'hal: the [a-z]* of \([0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]\) is ' \
	'The HAL took edu_next to update a driver with and never said it started the driver with it on request: it took the old chora'"'"'s death for a crash, which waits and counts in the row, or never heard of it (#964).' \
	'the HAL updating a driver'
# #964: and a module of a pool no chora could run declares nothing, which the
# HAL says as it reads the pool, as it refuses an update's.  The disk's misc
# holds host_bridge_one_too_long, whose name is one character past the room a
# driver's task name leaves, and which declares the host bridge: every board
# has one, and it waits for the disk's pools, so the HAL reads misc once "/" is
# served.  A HAL that took the module would start a chora on the host bridge
# that died at each start until the HAL gave up.
must_report 'hal: "/" is served: the disk.s pools are read' 'hal: misc/host_bridge_one_too_long\.so on the disk: its name is not letters, digits and _, or is longer than a driver.s task name has room for, so no chora could run it: it declares nothing' \
	'The HAL read the disk'"'"'s pools and did not say that host_bridge_one_too_long, whose name has no room in a driver'"'"'s task name, declares nothing: it took a module no chora can run, or never read the disk'"'"'s misc (#964).' \
	'the HAL refusing a module of a pool'
# And its other half: host_bridge_wrong_ops, in the same pool, has a name with
# room and its operations under another name than its own (the third review
# round of 24/11: no module of a pool was refused for its operations).
must_report 'hal: "/" is served: the disk.s pools are read' 'hal: misc/host_bridge_wrong_ops\.so on the disk: it defines no operations under its name, so no chora could run it: it declares nothing' \
	'The HAL read the disk'"'"'s pools and did not say that host_bridge_wrong_ops, whose operations are under another name than its own, declares nothing: it took a module no chora can run, or never read the disk'"'"'s misc (#964).' \
	'the HAL refusing a module of a pool for its operations'
# #964: and chora_test [17]'s name of 64 bytes, MIG's room, refused before it
# is read, with no room for its terminator: [17] reads the refusal, which a
# name too long for a driver's task answers alike, and the HAL's line alone
# says which refused it.
must_report 'chora_test: \[17\] .*under names no driver' 'hal: a name of 64 bytes, given to update the driver of [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7], has no room for its terminator: refused' \
	'chora_test gave the HAL a name of 64 bytes, and the HAL never said it refused it for its terminator: it read the name past its room, or refused it another way (#964).' \
	'the HAL refusing a name of 64 bytes'
# #964: and what chora_test [18]'s update ran, read with the unexplained lines
# above (UPDATE_RAN), said here, before the verdict, whatever it is.
[ -n "$UPDATE_RAN" ] && echo "  $UPDATE_RAN"

must_report 'notify_forge_test: started' 'notify_forge_test: [0-9]* of [0-9]* arms passed' \
	'It sends the HAL, a token of pipe_server'"'"'s and an endpoint of its own a message with a notification'"'"'s id, and every wait in it is bounded -- two seconds for each answer and for each thing the endpoint says -- so silence is a stop inside one of those servers, or inside the endpoint'"'"'s thread (#981).'

must_report 'flipc_test: started' 'flipc_test: [0-9]* of [0-9]* arms passed' \
	'It asks FLIPC'"'"'s rings by itself, and every wait that could be for good has a deadline, the longest a minute -- but for a thread that it makes and joins, so silence is one that the ring never woke, or a wait on a futex that does not end (#430).'

must_report 'blkq_test: started' 'blkq_test: [0-9]* of [0-9]* arms passed' \
	'It asks chora'"'"'s disks by their queues, and a disk that does not answer is given up on after thirty seconds, so silence is a request that nobody answered, or an answer that woke nobody (#965).'

must_report 'volume_test: started' 'volume_test: [0-9]* of [0-9]* arms passed' \
	'It asks for partitions by name, and a name that does not come is given up on after ten seconds, so silence is a driver that does not answer who opens a volume, or a request that nobody answered (#967).'

must_report 'bootstrap: loading .*/flipc_bench' 'flipc_bench: [0-9]* of [0-9]* ways with the data that was written' \
	'It writes a file and reads it by FLIPC'"'"'s fast path and by Mach, and its wait for the root has a deadline of two minutes, so silence is a request that ext_server never answered, or a ring that woke nobody (#430).' \
	flipc_bench

must_report 'pci_function_test: started' 'pci_function_test: [0-9]* of [0-9]* arms passed' \
	'It asks the HAL for two edu devices, claims one, derives a child it never starts and asks its port, and nothing in it waits but for the HAL'"'"'s name, so silence is a stop inside the HAL, cap_server or the kernel'"'"'s claim (#982).  Without two edu devices it says NOT ASKED and counts 0 of 0.'

must_report 'pci_apart_test: started' 'pci_apart_test: [0-9]* of [0-9]* arms passed' \
	'It asks the HAL for five xHCI controllers (--switch), and where there are not five it says so at once; with them it waits for the HAL'"'"'s name, for its other task'"'"'s and, once told to end, for that one'"'"'s death, so silence is a stop inside the HAL, cap_server or the kernel'"'"'s claims (#1181).' \
	'pci_apart_test'

must_report 'pci_group_test: started' 'pci_group_test: [0-9]* of [0-9]* arms passed' \
	'It asks the HAL for an edu and an xHCI controller behind one bridge (--bridge), and where there are none it says so at once; with them it waits for the HAL'"'"'s name, for its other task'"'"'s, its answer and, once told to end, its death, and at most ten seconds for each transfer of the device, so silence is a stop inside the HAL, cap_server or the kernel'"'"'s claims and domains (#1179).' \
	'pci_group_test'

# #1181: what keeps devices apart is turned on once translation is.
must_report 'UrMach x86-64:   translation IS ON' 'requests between devices: access control turned on in [0-9]* of [0-9]* function' \
	'Translation was turned on and the boot never said that requests between devices are sent up to the engine: the walk of the ports stopped, or was not made (#1181).' \
	'access control between devices'

must_report 'dma_stop_test: started' 'dma_stop_test: [0-9]* of [0-9]* arms passed' \
	'It asks the HAL for QEMU'"'"'s edu (--edu), and where there is not one it says so at once; with it, it waits for the names of its drivers, for the answer of each and for its death, and at most five seconds for each transfer, so silence is a stop inside the HAL, cap_server or the kernel'"'"'s end of a claim (#619).' \
	'dma_stop_test'

must_report 'fb_test: started' 'fb_test: [0-9]* of [0-9]* arms passed' \
	'It asks the HAL for the display device, claims it, asks the kernel for the framebuffer and maps it, fills the screen, prints eight lines, waits 300 ms and reads every pixel back, unmaps it and maps it again; it waits for the HAL'"'"'s name, for ten seconds at most for the name and for the answer of the task beside it, and for two for a line to be on the screen (#1125), so silence is a stop inside the HAL, cap_server or the kernel'"'"'s device master and console (#499).  Without a display device, or with gpu_server registered, it says NOT ASKED and counts 0 of 0.'

# #1024: time_test's count ends entry 78's run, time.conf's last line, and no
# other list has it.
must_report 'time_test: started' 'time_test: [0-9]* of [0-9]* arms passed' \
	'It asks the kernel for its TSC rate, then waits a hundred times on each of nanosleep() and mach_msg()'"'"'s receive timeout, of 1, 10 and 15 ms, back to back: some fourteen seconds at a hundred ticks a second, and every wait is bounded by its timeout, so silence is a wait that never ended (#1024).  Then some five seconds of running and of naps of 16 ms, reading what the kernel charges it (#788).' \
	time_test

must_report 'driver_port_test: started' 'driver_port_test: [0-9]* of [0-9]* arms passed' \
	'It asks the kernel for the driver'"'"'s port and asks seven routines on it, each answered at once, then has bootstrap load it into a task of its own, and waits for nothing but the HAL'"'"'s name, for its device list, so silence is a stop inside the kernel'"'"'s device master, the HAL or bootstrap (#964).'
must_report 'driver_port_test: child: started' 'driver_port_test: child: [0-9]* of [0-9]* arms passed' \
	'The child bootstrap loaded as a driver asks what it was given, each question answered at once, so silence is a stop inside bootstrap'"'"'s answers or the kernel'"'"'s device master (#964).'

must_report 'hello_pie: started' 'hello_pie: [0-9]* of [0-9]* pointers relocated' \
	'exec_server started it and it did not get as far as counting its own pointers.  It prints with nothing but its code and one trap, and takes no address out of its data to do it, so a stop here is not an image left unrelocated -- that it says, as WRONG -- but a task that stopped before its first line or between two (#963).'
must_report 'musl_test: \[52\] /hello_pie ended by itself' 'hello_pie: [0-9]* of [0-9]* pointers relocated' \
	'musl_test waited for /hello_pie to end, which it does once it has said all it says, and it ended with its last line not said: it faulted, or was ended by somebody else (#1123).' \
	'musl_test [52]'

must_report 'musl_test: started' 'musl_test: [0-9]* of [0-9]* arms passed' \
	'A static C program with musl under it, asking for threads, memory, signals and files through the system calls of this target (#414).  It started and did not reach its last line, which is a stop inside the personality or a thread that never came back.'

must_report 'fork_cap_test: started' 'fork_cap_test: [0-9]* of [0-9]* arms passed' \
	'It is granted a capability on its own per-task port, forks, and its child asks for the same and must be refused by cap_server (#945).  Its wait for the child is bounded, so silence is a request of its own that never came back, or a fork that never did.'

must_report 'msg_server_test: started' 'msg_server_test: [0-9]* of [0-9]* arms passed' \
	'It runs the mach_msg_server of libmach in a thread and asks it, after a one-way message, whether it still holds a right it kept (#583).  A loop that lost the right answers WRONG; silence means the loop never answered at all.'

# 🔥 And one of its arms means less than it looks like on this host.
#
# act_test's sixth arm (#411) points a thread at a non-canonical address and
# expects an exception rather than a dead machine.  The hazard it guards is
# Intel's: SYSRET faults at CPL 0 there, on the caller's stack.  AMD faults in
# ring 3, where a fault is ordinary -- so on an AMD model the arm passes with
# the guard in entry.S present OR ablated, which was measured both ways.
#
# The default here is `-cpu max', which takes the vendor from the host.  On an
# AMD host that arm is confirming the outcome and not the guard, and it says so
# in its own line.  To make it a test, name an Intel model:
#
#	run-x86_64.sh 150 -cpu Skylake-Client
#
# With the guard ablated that run dies in a double fault reporting
# `instruction: sysret' with the kernel standing on a ring-3 stack, which is
# the whole of CVE-2012-0217 on one screen.

# ⚠️ Its race arm says NOT ASKED on the default single processor, which is the
# truth: the two claims are serialised by the scheduler there.  What this line
# fails a run for is SILENCE -- a race test that stopped dead mid-round would
# otherwise be passed by omission, which is the act_test lesson (#425).
must_report 'io_claim_race: started' 'io_claim_race: [0-9]* of [0-9]* arms passed' \
	'Two tasks claim one I/O range at the same instant for 400 rounds; a torn table is a kernel that answered two winners, and a test that stops dead mid-round is a wedge nobody would otherwise count (#538).'

# #590: irq_claim_test's two halves, two entries of the bundle -- the line arms
# early, where a halt giving a line back is unmistakable, and the
# message-signalled arms beside the servers they need.  Neither printed a line
# a pair could open on, nothing waited for either, and a half that stopped
# dead passed.  Each says it started now, and its count must follow.
must_report 'irq_claim_test: line arms: started' 'irq_claim_test: [0-9]* of [0-9]* line arms passed' \
	'irq_claim_test claims, rings and gives back an interrupt line six ways; a half that stops dead -- a line that cannot be given back hangs it -- would otherwise pass by omission (#590).' \
	'irq_claim_test (line arms)'
must_report 'irq_claim_test: message-signalled arms: started' 'irq_claim_test: [0-9]* of [0-9]* message-signalled, mapping, operation, revocation and deadline arms passed' \
	'irq_claim_test asks the card it owns for a message-signalled interrupt, maps it, narrows, revokes and lets its claim lapse; a half that stops dead would otherwise pass by omission (#590).' \
	'irq_claim_test (message-signalled arms)'

# #744: ipc_bench, when a bundle carries it (UROS_BUNDLE_IPC_BENCH).  It is the
# last entry, and cow_test's verdict, which comes first, ended the run and
# killed it mid-suite (servers/bootstrap/CMakeLists.txt says so beside the
# option): a measurement taken that way is a table of whichever suites happened
# to finish.  With the pair here the run waits for its last line, as it waits
# for every test that has started; a bundle without it never prints the first.
must_report '=== OSFMK IPC Performance Benchmark ===' '=== Benchmark complete ===' \
	'ipc_bench started and never finished, so whatever it printed is the suites that happened to run before the end (#744).' \
	ipc_bench

# #716: who may mount where, and what libvfs takes from a mount's server.  It
# serves a mount of its own and reads through it, so its silence is a reader
# or a server that stopped -- a wedge in libvfs's FLIPC path included.
must_report 'mount_test: started' 'mount_test: [0-9]* of [0-9]* arms passed' \
	'It reads through libvfs from a mount it serves itself, so a start with no end is a read that never came back, on the Mach path or through FLIPC (#716).'
must_report 'mount_test (die): started' 'mount_test (die): dying' \
	'It mounts and then terminates itself mounted, once the main run says it has seen the mount; a start with no end is a run that never got that far, which leaves the main run'"'"'s [21] to [24] nothing to see (#574).' \
	'mount_test (die)'

must_report 'netname_test: started' 'netname_test: [0-9]* of [0-9]* arms passed' \
	'It is the only client of the name server on this target (#426), so its silence means the RPC surface went quiet rather than that one arm disagreed -- and it runs second in the bundle, before the three programs that fault and kill threads on purpose, precisely so that a failure here cannot be blamed on them.'

# 🔴 #778: WHAT BOOTSTRAP LOADS FROM THE ROOT MUST BE LOADED.  A program that the
# bundle does not hold is read once "/" is served (#968), and every program after it
# in the list waits for that: each pair below opens only on its own first line, so
# a boot whose root never came would lose them all without a word and be passed.
# It was so of the boot disk that bootstrap read before (#697's A/B, four boots of
# four).  The wait is on the same pair, in expected_reports().
must_report 'bootstrap: /mach_servers/[a-z_0-9]* is not in the bundle' 'bootstrap: /mach_servers/[a-z_0-9]* is read from "/"' \
	'Bootstrap waited for the root'"'"'s file system to be served and never read from it the program that the bundle does not hold, so neither that program nor any after it in the list was started, and no pair of theirs ever opened to ask (#778, #968).' \
	"a program from the root"

# #995: bootstrap makes, as it starts, the four notifications it does not ask
# for, on its servers' notification port and on its trusted one, and says
# each as it takes it, as its self-test's.  Each panicked bootstrap, and the
# system with it, so a pair whose second line never came is a notice
# bootstrap did not say: one its service thread never took, one taken another
# way than the fix's, or one it took for a notice it did not make.  And the
# self-test's line itself, once bootstrap loads a server, which it does after
# it: without it the pairs on its notices open on nothing, and ask nothing.
# #1000: bootstrap asks itself, before it starts any server, what a reply of
# nothing costs it, by its size as the kernel says it: the line comes before
# any server is loaded, and its verdict is the line's end.  A release build has
# no such self-test.
# #1024: a development kernel says, once its processors are in the scheduler,
# what one arm of its timer costs and what woke each processor over a second
# with nothing to run -- the time before #1023 changes it.  A release kernel
# measures nothing, and is asked nothing.
if [ "$VFLAVOR" != release ]; then
must_report 'startup: [0-9]* processors in the scheduler' 'time: one arm of the [a-z-]* timer' \
	'The kernel put its processors in the scheduler and never said what one arm of its timer costs: its measurement did not run (#1024).' \
	'the kernel'"'"'s arm of the timer'
must_report 'startup: [0-9]* processors in the scheduler' 'time: \(cpu 0, [0-9.]* s with nothing to run\|the idle window: NOT ASKED\)' \
	'The kernel put its processors in the scheduler and never said what woke its first processor over a second with nothing to run: the window did not run, or did not end (#1024).' \
	'the kernel'"'"'s idle window'
# #318: and clock_walk, the clocks read from every processor one reading at a
# time, says its last line for the monotonic clock, or why it could not ask, or
# that one of its readers never ran, which ends it (#1122).
must_report 'startup: [0-9]* processors in the scheduler' 'clock_walk: \(URMACH_MONOTONIC_CLOCK against each reader.s own counter\|WRONG\|NOT ASKED\)' \
	'The kernel put its processors in the scheduler and never said whether its clocks, read from every processor, held: clock_walk did not run, or did not end (#318).' \
	clock_walk
# #318, #717: and tick_hold, the master held at SPLHI and with interrupts off,
# says its second hold, or why it could not ask.
must_report 'startup: [0-9]* processors in the scheduler' 'tick_hold: \(the master held with interrupts off\|NOT ASKED\)' \
	'The kernel put its processors in the scheduler and never said whether its kept time held through a tick held back: tick_hold did not run, or a hold did not end (#318, #717).' \
	tick_hold
# #1025: and callout_test, a callout on another processor's queue, a wait
# timer's wakeup in the clock's interrupt and the queues at the tick, ends in
# its count of arms.
must_report 'callout_test: starting' 'callout_test: [0-9]* of [0-9]* arms passed' \
	'callout_test started and never said its count of arms: the callout of a round did not run, or a sleep did not end (#1025).' \
	callout_test
# #1026: and idle_tick_test, what a processor with its tick stopped still
# answers for, ends in its count too; and under -s idle_queue_test, a thread
# queued beside a processor that goes idle, says its second half.
must_report 'idle_tick_test: starting' 'idle_tick_test: [0-9]* of [0-9]* arms passed' \
	'idle_tick_test started and never said its count of arms: a sleep did not end, or its callback never ran (#1026).' \
	idle_tick_test
# #849: and idle_print_test, a thread handed to an idle processor that prints.
must_report 'idle_print_test: starting' 'idle_print_test: [0-9]* of [0-9]* arms passed' \
	'idle_print_test started and never said its count of arms: a thread that it handed to an idle processor did not run (#849).' \
	idle_print_test
# #821: and cpm_test, the pages that lie side by side and the map of the free
# ones.
must_report 'cpm_test: starting' 'cpm_test: [0-9]* of [0-9]* arms passed' \
	'cpm_test started and never said its count of arms: a request for pages that lie side by side did not end (#821).' \
	cpm_test
# #1115: and the quiet census, its counts once (CENSUS_SAID, above).
must_report "$CENSUS_OPENS" "$CENSUS_SAID" \
	'The boot ended before the quiet census had said its counts once: what it counts was asked by nobody (#1115).' \
	'the census'"'"'s first report'
# And a boot that a kernel test halts, its console's last figures.  They come
# after the line that such a run ends at, and they are where two lines mixed as
# the ring was turned off are said (#849); the run ended a second after that
# line, whatever was still to come.
must_report 'halting the machine' 'console: over this boot the ring was handed over' \
	'The machine was to halt and its console never said its last figures: it did not get there, or the run ended first (#1115, #849).' \
	'the halt'"'"'s last figures'
must_report 'idle_queue_test: starting' 'idle_queue_test: \[requeue\] ' \
	'idle_queue_test started and never said its [requeue]: a thread that it queued beside a processor going idle did not run (#1026).' \
	idle_queue_test
fi
if [ "$VFLAVOR" != release ]; then
must_report 'bootstrap: loading [^0-9]' 'bootstrap: [0-9]* bootstrap_environment requests to itself' \
	'Bootstrap loaded a server and never said what its replies of nothing cost it: its self-test did not run (#1000).' \
	'bootstrap'"'"'s self-test of empty replies'
fi
# #1005: bootstrap asks its configuration parser for the data-device move
# before it reads the real configuration, which has no -d line: the line
# comes before any server is loaded, and its verdict is the line's end.  A
# release build has no such self-test.
if [ "$VFLAVOR" != release ]; then
must_report 'bootstrap: loading [^0-9]' 'bootstrap: its configuration parser, given three servers the middle one -d, answered' \
	'Bootstrap loaded a server and never said what its configuration parser made of a -d line: its self-test did not run (#1005).' \
	'bootstrap'"'"'s configuration self-test'
fi
# #1037: a release build makes no self-test of notifications, and the pairs
# below open on its line: none is asked of it.
if [ "$VFLAVOR" != release ]; then
must_report 'bootstrap: loading [^0-9]' 'bootstrap: making the four notifications it does not ask for' \
	'Bootstrap loaded a server and never said it made the four notifications it does not ask for: its self-test did not run, and the pairs on its notices asked nothing (#995).' \
	'bootstrap'"'"'s self-test of notifications'
fi
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a send-once notification from its self-test, on its servers. notification port: said, and bootstrap goes on' \
	'Bootstrap let a send-once right to its notification port go unused and never said the notice it brings as its self-test'"'"'s (#995).' \
	'bootstrap and a send-once notice, servers'"'"' port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a port-deleted notification from its self-test for 0x[0-9a-f]*, on its servers. notification port: said, and bootstrap goes on' \
	'Bootstrap let a right with a dead-name request to its notification port on it go and never said the port-deleted notice that cancels the request as its self-test'"'"'s (#995).' \
	'bootstrap and a port-deleted notice, servers'"'"' port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a no-senders notification from its self-test, make-send count [0-9]*, on its servers. notification port: said, and bootstrap goes on' \
	'Bootstrap let the one send right of a port with a no-senders request to its notification port go and never said the notice as its self-test'"'"'s (#995).' \
	'bootstrap and a no-senders notice, servers'"'"' port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a port-destroyed notification from its self-test, on its servers. notification port: the right 0x[0-9a-f]* it brings is no service port.s, so the notice is refused and its message destroyed with the right, and bootstrap goes on' \
	'Bootstrap destroyed a receive right with a port-destroyed request to its notification port on it and never said, as its self-test'"'"'s, the notice that brings the right back (#995).' \
	'bootstrap and a port-destroyed notice, servers'"'"' port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a send-once notification from its self-test, on its trusted notification port: said, and bootstrap goes on' \
	'Bootstrap let a send-once right to its trusted notification port go unused and never said the notice it brings as its self-test'"'"'s (#995).' \
	'bootstrap and a send-once notice, trusted port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a port-deleted notification from its self-test for 0x[0-9a-f]*, on its trusted notification port: said, and bootstrap goes on' \
	'Bootstrap let a right with a dead-name request to its trusted notification port on it go and never said the port-deleted notice that cancels the request as its self-test'"'"'s (#995).' \
	'bootstrap and a port-deleted notice, trusted port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a no-senders notification from its self-test, make-send count [0-9]*, on its trusted notification port: said, and bootstrap goes on' \
	'Bootstrap let the one send right of a port with a no-senders request to its trusted notification port go and never said the notice as its self-test'"'"'s (#995).' \
	'bootstrap and a no-senders notice, trusted port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a port-destroyed notification from its self-test, on its trusted notification port: the right 0x[0-9a-f]* it brings is no service port.s, so the notice is refused and its message destroyed with the right, and bootstrap goes on' \
	'Bootstrap destroyed a receive right with a port-destroyed request to its trusted notification port on it and never said, as its self-test'"'"'s, the notice that brings the right back (#995).' \
	'bootstrap and a port-destroyed notice, trusted port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a dead-name notification from its self-test for 0x[0-9a-f]*, on its trusted notification port, which no service port has: its reference let go (0x0), the name gone, and bootstrap goes on' \
	'Bootstrap destroyed a port of its own, no service port, with a dead-name request on its send right to its trusted notification port, and never said, as its self-test'"'"'s, the notice for the name services[] has no slot for (#995).' \
	'bootstrap and a dead-name notice no service port'"'"'s'
# #995: the third review round of 24/11 -- the effect of each port-destroyed
# refusal, read: a send-once right to the port its notice brings, kept under
# a dead-name request, whose notice comes once the server loop has destroyed
# the right; the dead name no server's task has, on the servers' port; and
# the self-test's control, a notice it does not owe, announced: its unmarked
# line is asked by its name with the unexplained lines, above.
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a dead-name notification from its self-test for 0x[0-9a-f]*, on its servers. notification port: the port its port-destroyed notice brought is destroyed; its references let go (0x0), the name gone, and bootstrap goes on' \
	'Bootstrap refused a port-destroyed notice on its servers'"'"' notification port, and the port it brought never died: the right was kept, not destroyed with the message (#995).' \
	'bootstrap destroying the right a port-destroyed notice brings, servers'"'"' port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a dead-name notification from its self-test for 0x[0-9a-f]*, on its trusted notification port: the port its port-destroyed notice brought is destroyed; its references let go (0x0), the name gone, and bootstrap goes on' \
	'Bootstrap refused a port-destroyed notice on its trusted notification port, and the port it brought never died: the right was kept, not destroyed with the message (#995).' \
	'bootstrap destroying the right a port-destroyed notice brings, trusted port'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a dead-name notification from its self-test for 0x[0-9a-f]*, on its servers. notification port, which no server.s task has: its reference let go (0x0), the name gone, and bootstrap goes on' \
	'Bootstrap destroyed a port of its own with a dead-name request on its send right to its servers'"'"' notification port, and never said the notice for a name no server'"'"'s task has, nor let its reference go (#995).' \
	'bootstrap and a dead-name notice no server'"'"'s'
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: the self-test.s control:' \
	'Bootstrap'"'"'s self-test never made its control, the notice it does not owe, whose unmarked line shows the mark is not said of every notice (#995).' \
	'bootstrap'"'"'s control'
# #995: and the name server, which asks for dead names alone, makes the four
# others on its notification port as it starts, and a dead-name notice for a
# port it does not watch, and says each as its self-test's: each of the four
# panicked it, and the fifth read a record that was not there.  Its line is
# asked once bootstrap loads a server, as bootstrap's is, of a development
# build alone (#1037).
if [ "$VFLAVOR" != release ]; then
must_report 'bootstrap: loading [^0-9]' 'name_server: making the four notifications it does not ask for' \
	'Bootstrap loaded a server and the name server never said it made the notifications it does not ask for: its self-test did not run, and the pairs on its notices asked nothing (#995).' \
	'the name server'"'"'s self-test of notifications'
fi
must_report 'name_server: making the four notifications it does not ask for' 'name_server: a send-once notification from its self-test, on its notification port: said, and the name server goes on' \
	'The name server let a send-once right to its notification port go unused and never said the notice it brings as its self-test'"'"'s (#995).' \
	'the name server and a send-once notice'
must_report 'name_server: making the four notifications it does not ask for' 'name_server: a port-deleted notification from its self-test for 0x[0-9a-f]*, on its notification port: said, and the name server goes on' \
	'The name server let a right with a dead-name request on it go and never said, as its self-test'"'"'s, the port-deleted notice that cancels the request (#995).' \
	'the name server and a port-deleted notice'
must_report 'name_server: making the four notifications it does not ask for' 'name_server: a no-senders notification from its self-test, make-send count [0-9]*, on its notification port: said, and the name server goes on' \
	'The name server let the one send right of a port with a no-senders request go and never said the notice as its self-test'"'"'s (#995).' \
	'the name server and a no-senders notice'
must_report 'name_server: making the four notifications it does not ask for' 'name_server: a port-destroyed notification from its self-test: the right 0x[0-9a-f]* it brings, none it asked for, is refused and destroyed with its message; the name server goes on' \
	'The name server destroyed a receive right with a port-destroyed request on it and never said, as its self-test'"'"'s, the notice that brings the right back (#995).' \
	'the name server and a port-destroyed notice'
must_report 'name_server: making the four notifications it does not ask for' 'name_server: a dead-name notification from its self-test for 0x[0-9a-f]*, which no port it watches has: its reference let go (0x0), the name gone, and the name server goes on' \
	'The name server destroyed a port it does not watch, with a dead-name request on its send right, and never said, as its self-test'"'"'s, the notice for the name no record has (#995).' \
	'the name server and a dead-name notice'
must_report 'name_server: making the four notifications it does not ask for' 'name_server: a dead-name notification from its self-test for 0x[0-9a-f]*: the port its port-destroyed notice brought is destroyed; its references let go (0x0), the name gone, and the name server goes on' \
	'The name server refused a port-destroyed notice, and the port it brought never died: the right was kept, not destroyed with the message (#995).' \
	'the name server destroying the right a port-destroyed notice brings'
must_report 'name_server: making the four notifications it does not ask for' 'name_server: the self-test.s control:' \
	'The name server'"'"'s self-test never made its control, the notice it does not owe (#995).' \
	'the name server'"'"'s control'
# #1157: and the four ways a watcher ends, which the name server makes as it
# starts, after #995's notices: a name's watcher and a mount's that stop
# waiting, each taken off with its name gone; a watcher told after it had
# stopped, its right let go when the send was refused and the notice's
# reference after; and a watcher told, whose request went with its right and
# brings no unasked line.  Without the dead-name request on a watcher's right
# none of the four is said.  Asked of a development build alone, as #995's.
if [ "$VFLAVOR" != release ]; then
must_report 'bootstrap: loading [^0-9]' 'name_server: watching its watchers' \
	'Bootstrap loaded a server and the name server never said it watched its watchers: its self-test did not run, and the pairs on its watchers asked nothing (#1157).' \
	'the name server'"'"'s self-test of watchers'
fi
must_report 'name_server: watching its watchers' 'name_server: the watcher of the name "ns-selftest-1157" from its self-test stopped waiting before it was told: its record taken off, its references let go (0x0), the name gone' \
	'The name server kept a watcher of a name whose port died before it was told, and never said it took it off: the watcher and its right, a dead name, are kept for good (#1157).' \
	'the name server and a name'"'"'s watcher that stopped waiting'
must_report 'name_server: watching its watchers' 'name_server: the watcher of the mount "/ns-selftest-1157" from its self-test stopped waiting before it was told: its record taken off, its references let go (0x0), the name gone' \
	'The name server kept a watcher of a mount whose port died before it was told, and never said it took it off: the watcher and its right, a dead name, are kept for good (#1157).' \
	'the name server and a mount'"'"'s watcher that stopped waiting'
must_report 'name_server: watching its watchers' 'name_server: a watcher from its self-test told after it had stopped waiting: the notice.s reference let go (0x0), the name gone' \
	'The name server told a watcher whose port had died, and never said its name went: a refused send keeps the right, a dead name, for good (#1157).' \
	'the name server and a watcher told after it stopped waiting'
must_report 'name_server: watching its watchers' 'name_server: a watcher from its self-test told: its dead-name request went with its right' \
	'The name server told a watcher and never said the port-deleted notice the move of its right brings: the watcher was not watched, or its notice was taken as one nobody asked for (#1157).' \
	'the name server and a watcher told'
# #995: and bootstrap's own question, before any server is made, of the two
# handlers that find a server by the task a request names: a request naming
# no task finds none (the fifth and sixth review rounds of 24/11).  The pair
# asks for the line whatever they answered; an answer other than a refusal
# says WRONG on it, which the scan above reads with the values.
must_report 'bootstrap: making the four notifications it does not ask for' 'bootstrap: a request naming no task, before any server is made: its arguments 0x[0-9a-f]*, its completion 0x[0-9a-f]*, where 0x4 refuses' \
	'Bootstrap never said what its handlers answer a request naming no task, before any server is made (#995).' \
	'bootstrap and a request naming no task'
# #995: and the controls read, their names and ports, said before the verdict,
# whatever it is (#507, the seventh review round of 24/11).
[ -n "$CONTROLS_READ" ] && echo "  $CONTROLS_READ"

# #620: three lines and three verdicts -- what bootstrap_ports() gives a line
# with no flag, with -D and with -H -D.  The start is said through mach_print,
# which needs no port, so the "none" line whose console never came is a start
# with no end here, not a test that seems never to have run.
must_report 'boot_ports_test: asking bootstrap (none)' 'boot_ports_test: [0-9]* of [0-9]* arms passed (none)' \
	'The line with no flag prints on the console bootstrap_console() gives it, so a start with no end is a task that has no console, or stopped asking bootstrap (#620).'
must_report 'boot_ports_test: asking bootstrap (device)' 'boot_ports_test: [0-9]* of [0-9]* arms passed (device)' \
	'The -D line: the master device port and nothing else, or a task that stopped asking bootstrap for it (#620).'
must_report 'boot_ports_test: asking bootstrap (both)' 'boot_ports_test: [0-9]* of [0-9]* arms passed (both)' \
	'The -H -D line: the master host and device ports, or a task that stopped asking bootstrap for them (#620).'

# #705: the load -t needs.  On a boot without -t it reads the kernel's command
# line and ends; on a -t boot the panic -t asks for ends the run before it can,
# which is entry 53's verdict to judge, not this list's.
must_report 'taskpanic_load: started' 'taskpanic_load: .*no load' \
	'Without -t it reads the kernel'"'"'s command line with the master host port and ends, so a start with no end is a task that could not read the line, or stopped reading it (#705).'

# #762: the klog forwarder says what it lost on the way to the wire.  Both
# pairs are asked only of a build that ablations/762-widen-klog-loss.patch
# made -- char_server in the bundle, the ring flooded past what it holds
# before the forwarder reads it, and one write refused on purpose -- because
# no other boot prints either first line.  The flood's last line is the
# newest in the ring and survives the overrun it causes.
must_report 'klog flood: done' 'char_server: the kernel.s log is missing [0-9]* bytes here -- the ring overran' \
	'The flood ran the ring over before the forwarder read it, and the forwarder said nothing of what it lost (#762).'
must_report 'klog: the first write after the flood is refused on purpose' 'char_server: the kernel.s log is missing up to [0-9]* bytes here -- the tty refused' \
	'A write was refused on purpose, and the forwarder said nothing of what it lost (#762).'

# #765: char_test asks char_server for a character each way and for who owns
# COM1 (#497), on a build with char_server in the bundle -- the merge test's
# char build boots one.  Every way it ends, its early refusals included, ends
# in its count of arms, so a start with no count is a test that stopped asking.
must_report 'char_test: started' 'char_test: [0-9]* of [0-9]* arms passed' \
	'char_test ends in its count of arms, its early refusals too, so a start with none is a test that stopped -- on a tty read, or waiting on char_server (#765).'
# #1009: char_test [4] writes four lines of 4096 bytes, past uart.so's
# transmit ring of 8192, and what came out is the arm: char_server answers a
# write CHR_OK whatever uart.so said of it.  The fourth line's end comes out
# only if no byte of it was dropped, as a writer given up on drops them.
must_report 'char_test: \[4\] write 1 of 4' 'char_test: \[4\] write 4 of 4.*-- the end of the 16384 bytes (#1009)' \
	'char_test [4] wrote four lines past the transmit ring, and the fourth did not come out whole: uart.so dropped bytes of it, or the arm stopped (#1009).'

# ⚠️ The terminator matches either verdict -- `ALL n TESTS PASSED' or `SOME
# TESTS FAILED' -- and deliberately does not demand the count.  This list asks
# whether the program reached its own last sentence; a failing arm already
# prints its own FAIL line and is caught by the pattern above.  Demanding 23
# here would report one defect as two, and would make a run where an arm was
# skipped look identical to a thread library that stopped dead (#425).
must_report 'pthread_test: starting' 'pthread_test: \(ALL [0-9]* TESTS PASSED\|SOME TESTS FAILED\)' \
	'Twenty-three arms of mutexes, condition variables, joins and thread-local storage (#425).  Its silence is a thread library that stopped, which on this target ends the boot rather than failing an arm -- and unlike a failing arm, that has no line of its own.'

# #763: pthread_test prints 300 characters through mach_print, and the kernel
# prints 255 of them with a mark saying where it cut.  Without the mark the line
# is gone and "could not read the string" stands in its place -- the answer
# x86-64 gave a merely long string.
must_report 'pthread_test: starting' '\[mach_print: cut at 255 bytes\]' \
	'A string longer than mach_print carries is cut and said so; its absence is the kernel taking a length for an unreadable address again (#763).'

must_report 'fault_test: started' 'fault_test: [0-9]* of [0-9]* arms passed' \
	'It is the last thing a bundle boot does, so it is also what tells this script the run is over (#489) -- a fault_test that starts and says nothing leaves the machine idling until the watchdog, which used to be reported as the run failing rather than as this test not answering.'

# #1117: fperr_test's two instances, a test since gone (#968) and hello_world were
# in bundles with no pair, which scripts/bundle-pairs.py now finds of any
# program a bundle starts; ci/job.sh and the merge test ask it before they boot.
# fperr_test's arms end on PASS, NOT ASKED or FAIL, its own word for a failure,
# which closes the pair and fails the boot as any FAIL line does.
must_report 'fperr_test: x87 arm starting' 'fperr_test: x87 arm \(PASS\|NOT ASKED\|FAIL\)' \
	'It divides by zero with the x87 exception unmasked and asks whether the fault reaches its own exception port and the faulting routine comes back (#515); an arm that stops dead would otherwise pass by omission.' \
	'fperr_test (x87 arm)'
must_report 'fperr_test: SIMD arm starting' 'fperr_test: SIMD arm \(PASS\|NOT ASKED\|FAIL\)' \
	'The same with SIMD'"'"'s division by zero, whose #XF is a precise fault (#515).' \
	'fperr_test (SIMD arm)'
must_report 'bootstrap: loading .*/hello_world' "bootstrap: '.*/hello_world' task terminated" \
	'bootstrap starts it, and it prints one line and ends.  The line goes to char_server'"'"'s terminal, which most builds have not, so bootstrap'"'"'s two lines are its pair: a hello_world that never ends would otherwise pass by omission.' \
	hello_world

# ⚠️ The terminator matches either verdict, like pthread_test's above.
#
# 🔥 cap_test crossed in #495 and was in NEITHER list for exactly one run,
# which was enough: it started, printed two arms, went into a poll for a block
# device server that this target did not have, and the run ended and called itself
# finished without it.  The verdict named five programs and cap_test was not
# among them -- passed by omission, which is the thing the note above act_test
# says this file exists to prevent, arriving again the next time the bundle
# grew.  🔑 Adding to the bundle and adding to these lists are one change.
must_report 'cap_test: starting' 'cap_test: \(ALL TESTS PASSED\|SOME TESTS FAILED\)' \
	'Its last arms wait for exec_server, proc_server and the root, so its silence is indistinguishable from a run that ended early (#495).'

# 🔑 Added in the same change as the bundle entry, which is the lesson #495
# left here: cap_test went into the bundle and into neither list, and one run
# was enough for it to stop dead and be reported as a pass by omission.
must_report 'dl_test: starting' 'dl_test: [0-9]* of [0-9]* arms passed' \
	'It loads a shared object through libdl and follows pointers the loader relocated (#423).  A wrong relocation is a plausible pointer, so its failure mode is a fault partway through rather than a WRONG line -- which looks exactly like a run that ended early.'

# 🔑 Only the CHECKER instance is judged, and that is the whole arrangement:
# the bundle names this binary twice, and the first one exists to DIE holding
# the DMA region table so the second can find it given back (#513).  A hog that
# reported arms would be reporting on a fixture.
must_report 'dma_reclaim: started' 'dma_reclaim: [0-9]* of [0-9]* arms passed' \
	'It says it started before it waits for the holder to check in and to die, facts waited for with no bound of their own (#1110): silence after that line is a holder that never came or never died, a death the kernel never told it of, or an RPC of its own to the HAL or cap_server that never came back, which its last progress line names.  The slots of a dead task kept by the kernel it says WRONG of, after a bounded wait for room.' \
	'dma_reclaim_test'

# 🔑 Its arm COUNT is not fixed, and that is deliberate (#427).  The sizes are
# checked on any board; the arms about a device above four gigabytes run only
# when one is placed there on purpose -- see the header of the test.  So the
# pattern asks for a verdict and not for a number: a run that reported "9 of 9"
# because the high device was absent is a true statement, and demanding a fixed
# count would turn it into a failure.
must_report 'hal_bar: started' 'hal_bar: [0-9]* of [0-9]* arms passed' \
	'It reads the region records the HAL measured and asks for a rescan.  A HAL that never probed does not fail loudly -- it reports regions of size zero -- so the absence of this verdict means the program did not reach the end, which is a different finding from a wrong size.' \
	'hal_bar_test'

# 🔑 A SERVER, so its last sentence is not a count of arms but the line it
# prints before it starts serving (#498).  `ready' is printed only after the
# mandatory mount of the root succeeded, so it is also the proof that it mounted.
#
# ⚠️ The loop that ENDS the run closes this pair on its death as well, and this
# one does not.  Stopping the wait when it dies keeps a dead ext_server from
# being reported as a wedge by the watchdog; refusing to call that a report is
# what keeps it from being reported as a pass.
# ⚠️ Its own failure lines say `failed' in lower case, which the unexplained
# scan above does not match -- this pair is the only thing judging it.
# #599: the two self-tests ext_server runs before it reads a disk.  Their
# WRONG lines fail the run by themselves; these pairs are what fail it when a
# line never appears -- a self-test that stops printing is not one that passed.
# ⚠️ The patterns take the WRONG form of each line too: matching only the
# passing one made a WRONG answer read as "never did", a second reason that
# was false.
must_report '=== ext2 filesystem server' 'ext2: .*directory records' \
	'ext_server asks the directory-record check about records built to break each rule before it reads a disk (#599).  No line means the check never ran.'
must_report '=== ext2 filesystem server' 'ext2: .*block-I/O cases' \
	'ext_server asks its block-I/O paths about a file whose device answers nothing (#599).  No line means they were never asked.'
must_report 'iommu fault records decoded' 'fault-drain cases on fabricated engines' \
	'The kernel runs its IOMMU fault drains against fabricated engines at every boot (#599).  No line means it was never asked.'

must_report 'iommu fault records decoded' 'fault-log cases' \
	'The kernel asks its per-device refusal count about a scratch table at every boot (#599).  No line means it was never asked.'

must_report '=== ext2 filesystem server' 'ext2: .*page-cache cases' \
	'ext_server asks the page cache about small caches of its own (#599).  No line means it was never asked.'

# #912: ext_server's checks of the root's inode cache and of the inode table's
# writers, before it registers the mount: one line for each question, NOT
# ASKED included -- an ext_server that mounts nothing at / says NOT ASKED of
# both.  Nothing asked for them before, and a check that stopped printing would
# have passed.
must_report '=== ext2 filesystem server' 'ext2: inode cache\( NOT ASKED\|: .*walk\)' \
	'ext_server asks its inode cache about /mach_servers/cow_test walked 2000 times (#912).  No line means it was never asked.'
must_report '=== ext2 filesystem server' 'ext2: inode cache\( NOT ASKED\|: .*\(collisions\|inodes 2, 18\|could not be read in round\)\)' \
	'ext_server asks its inode cache about inodes 2, 18, 34, 50, 66 and 82, which the old hash put in one slot (#912).  No line means they were never asked.'
must_report '=== ext2 filesystem server' 'ext2: inode table\( NOT ASKED\|: .*\(create\|was made and could not be opened\)\)' \
	'ext_server makes a file in / whose inode lands in an inode-table block the page cache holds, and reads it back as a miss of the inode cache reads it (#912).  No line means it was never asked.'
must_report '=== ext2 filesystem server' 'ext2: inode table\( NOT ASKED\|: .*\(a batched flush\|the flushes NOT ASKED\)\)' \
	'ext_server writes into that file so that its inode, the group descriptors and the superblock are flushed as one batch, and reads the inode back (#912).  No line means it was never asked.'
must_report '=== ext2 filesystem server' 'ext2: inode table\( NOT ASKED\|: .*\(a flush of one inode\|the flushes NOT ASKED\)\)' \
	'ext_server writes inside that file'"'"'s block so that its inode alone is flushed, and reads it back (#912).  No line means it was never asked.'

# #921: the CD drive DISK_ARGS puts on ahci0's port 2 is told apart by its
# signature.  A driver that took it for a disk fails the board check as well,
# with three disks for two; this pair is what says why.
must_report 'ahci_disks@[^ ]*: AHCI ' 'ahci_disks@[^ ]*: port 2: no ATA disk, its signature is 0xeb140101' \
	'The AHCI driver reads each port'"'"'s signature once the device is ready, and the empty CD drive on port 2 is an ATAPI device, which it does not drive (#921).  No line means the drive was never told apart: taken for a disk, or never found.' 'ahci'

# #968: the driver of a disk killed while it is in use.
must_report 'driver_killed_test: started' 'driver_killed_test: [0-9]* of [0-9]* arms passed' \
	'Whatever it waits for it gives thirty seconds, so silence is a request that neither the driver that was killed nor the one that came after it answered, and that nobody gave up on.'

# #968: every disk that a driver serves, read back, and its partitions.
must_report 'disk_test: started' 'disk_test: [0-9]* disk(s) of [0-9]* controller(s): [0-9]* of [0-9]* arms passed' \
	'It waits for each driver of the HAL'"'"'s, and for each partition that a table has, thirty seconds and no longer, so silence is a driver that does not answer who asks it, or a read that nobody answered.'

must_report '=== ext2 filesystem server' 'ext2: ready, entering message loop' \
	'It mounts the root and serves it (#498).  Every way out of main() before that line is a failure -- a device it could not open, a capability it was refused, a superblock it could not read -- and each of them ends the task rather than printing a verdict.'

# 🔑 Two roles of one binary, with a prefix each, so that one of them stopping
# dead cannot be covered by the other one finishing (#498).  Either may decline
# -- the reader when the other target has written nothing, either one when
# /mnt/disk2 is not attached -- and that is its last sentence too (#563).
must_report 'xfile_read: started' 'xfile_read: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)' \
	'It reads a file the OTHER target wrote on /mnt/disk2 and checks every byte (#498).  Silence is a client of libvfs that stopped inside an RPC to ext_server, which is a different finding from a byte that came back wrong.' \
	'xfile_test (read)'
must_report 'xfile_write: started' 'xfile_write: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)' \
	'It writes, syncs and reads back the file the other target will read (#498).  Silence is a write, a sync or a read that never returned.' \
	'xfile_test (write)'
must_report 'xfile_unkept: started' 'xfile_unkept: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)' \
	'It waits for ext_server like the other two, and syncs a disk that refuses to write out its own cache: silence is a sync that never came back (#965).' \
	'xfile_test (unkept)'
must_report 'xfile_large: started' 'xfile_large: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)' \
	'It waits for ext_server like the other two, and syncs a disk that refuses to write out its own cache: silence is a sync that never came back (#965).' \
	'xfile_test (large)'
must_report 'xfile_write: \[1\] wrote' 'xfile-verify: [0-9]* of [0-9]* checks passed' \
	'The host reads the disk image back after the run with e2fsck and debugfs (#498).  Without that line nobody but the writer has looked, and the writer once reported a clean sync over a file of zeros (#573).'
must_report 'xfile_write: \[1\] wrote' 'ext2-times: [0-9]* of [0-9]* checks passed' \
	'The host reads the same disk'"'"'s superblock after the run: the mount and write times the battery clock gave the mount, and the state a boot that did not unmount leaves (#290, #284).'


# And the one that must report on EVERY boot that gets far enough, which is a
# different claim: it has no "started" line to pair with, because it runs
# unconditionally from machine_kernel_ready() on the path kern/startup.c must
# take. Silence there means it was not reached, and the reason is upstream of
# the test.
if grep -aq "$MI_ENTRY" "$LOG" && ! grep -aq 'state_test:' "$LOG"; then
	echo "  FAILED: entered setup_main and the thread state dispatch test"
	echo "          never reported.  It runs unconditionally from"
	echo "          machine_kernel_ready(), so silence means it was not"
	echo "          reached (#408)"
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
fi

# #1108: where gpu_server ran and bootfb drove the display, gpu_server's session
# on it.  bootfb takes the screen from the console when it starts, and after
# that only gpu_server draws on it: a gpu_server that named no display leaves
# bootfb's first line on the screen for the rest of the boot.  In the merge
# test of #1108's union (06/12, run 47682576913), gpu_server stopped asking for
# the HAL before it had checked in, in 8 boots under KVM at four and six
# processors (#696).  Only entry 14's judge asked for the session, and the
# harness saw those boots only because gpu_server's text came back through the
# log with an exception's line in it.  Asked of those 8 logs, this check
# fails all of them; the 18 others of the run that were kept have the session,
# 17 of them stopped by the job's time limit, the first 7 s into its boot.
if grep -aq '=== gpu_server (skeleton' "$LOG" &&
   grep -aq 'bootfb@[0-9a-f:.]*: bootfb drives the device' "$LOG" &&
   ! grep -aq "gpu_server: display: [a-z0-9_]*@[0-9a-f:.]*'s session, [0-9]*x[0-9]*x32" "$LOG"; then
	echo "  FAILED: bootfb drove the display and gpu_server, in the bundle, had"
	echo "          no session on it, so nothing drew on the screen after bootfb"
	echo "          took it from the console (#1108).  What gpu_server said:"
	grep -a '^gpu_server: \(HAL\|the HAL\|display: \|device [0-9]* attached\|module \)' "$LOG" |
		head -n 3 | cut -c1-200 | sed 's/^/            /'
	missing_line_context
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
fi

engines_as_asked

if [ "$NBAD" -gt 0 ]; then
	echo "  FAILED: $NBAD unexplained:"
	printf '%s\n' "$BAD" | sed 's/^/    /'
	# #599: -Z panics on purpose.  The panic is not its failure; whether
	# halt_cpu kept the message, the console's copy and the backtraces whole
	# is, and that is read from the log by its own check.
	if grep -aq 'double_panic: processors' "$LOG"; then
		echo "  (this boot panicked on purpose, -Z: its verdict is"
		echo "   scripts/double-panic-check.sh ${RAWLOG:-$LOG})"
	fi
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
fi

# 🔴 #1117: AND THE RUN REACHED ITS END.
#
# Everything above asks what the log holds, and nothing asked whether it held
# the whole run.  A log that stopped where no pair was open passed: entry 73
# cut off before its test had started read "passed: reached the end, nothing
# unexplained", and so did a qemu that left on its own.  The live run says how
# it ended in its conditions, "run end:", below its loop.  A log from before
# that is asked for one of the ends the live run waits for: those of the entry
# its conditions name, the kernel tests' summaries only for an entry without a
# bundle (#1065), a restart, or a death, which the checks above judge.
_run_end=$(sed -n 's/^  run end:      //p' "$LOG" | tail -n 1)
# A boot that stays up on request (STAY_RE) and does not restart ends at its
# quiet budget once it has said so: the live run names that end, and a log from
# before it did, cut short by its quiet budget, is read the same way.
_stays=0
grep -aqE "$RESTART_RE" "$LOG" || ! grep -aqE "$STAY_RE" "$LOG" || _stays=1
case $_run_end in
'cut short: nothing arrived for '*)
	[ $_stays = 0 ] || _run_end="its stay (-S), then nothing for ${_run_end#cut short: nothing arrived for }" ;;
esac
case $_run_end in
'its end line'|'its restart'|'its death (PANIC_RE)'|'its stay (-S), then nothing for '*)
	;;
'')
	_entry=$(sed -n 's/^  entry:        \([0-9][0-9]*\)$/\1/p' "$LOG" | tail -n 1)
	_end_re="$DONE_RE|$RESTART_RE|$PANIC_RE"
	[ $_stays = 0 ] || _end_re="$_end_re|$STAY_RE"
	entry_has_bundle "${_entry:-0}" || _end_re="$_end_re|$KERNEL_TEST_DONE_RE"
	if ! grep -aqE "$_end_re" "$LOG"; then
		echo "  FAILED: the run never reached its end: no line of the log is one"
		echo "          that entry ${_entry:-0} ends at, in this tree's grub.cfg, and the"
		echo "          log is from before its conditions said how it ended (#1117)."
		missing_line_context
		echo "  log: ${RAWLOG:-$LOG}"
		exit 1
	fi
	;;
*)
	echo "  FAILED: the run never reached its end -- $_run_end (#1117)."
	missing_line_context
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1 ;;
esac

# 🔴 #1018: A BOOT THAT LOST BYTES OF THE KERNEL'S LOG WAS NOT SEEN WHOLE.
#
# The scan for unexplained lines reads the log, and a WRONG in the bytes the
# forwarder lost is not in it; nor is a line a pair waits for.  So a boot that
# would pass here and lost any is neither a pass nor a failure: like NOT
# ASKED, it is said, with where and how much, and the run exits 4.  Decided
# with the user on 29/11, in #1018's body.  Until #990 ends cap_server's
# bursts, some boots of entry 14 @char under TCG at one processor will be said
# so: that is what they are.
NOT_SEEN_WHOLE=$(klog_losses)
if [ -n "$NOT_SEEN_WHOLE" ]; then
	_places=$(printf '%s\n' "$NOT_SEEN_WHOLE" | wc -l)
	_places="$_places place"
	[ "$_places" = "1 place" ] || _places="${_places}s"
	# What the lines count: "up to" where a refusal's count is a bound,
	# "and more" where a line klog-losses.awk lists gives no count -- it
	# lists a loss said in any shape -- and no number where none does.
	_bytes=$(printf '%s\n' "$NOT_SEEN_WHOLE" | awk '
		{ places++ }
		match($0, /is missing (up to )?[0-9]+ bytes here/) {
			t = substr($0, RSTART, RLENGTH)
			if (t ~ /up to/)
				upto = "up to "
			gsub(/[^0-9]/, "", t)
			bytes += t
			counted++
		}
		END {
			if (!counted)
				print "bytes"
			else
				print upto bytes " bytes" (counted < places ? " and more" : "")
		}')
	echo "  NOT SEEN WHOLE: reached the end, nothing unexplained in what arrived --"
	echo "          and the kernel's log lost $_bytes on the way to the"
	echo "          wire, in $_places.  What they held was never read, so this"
	echo "          run neither passed nor failed (#1018, #762):"
	printf '%s\n' "$NOT_SEEN_WHOLE" | sed 's/^/            line /'
else
	echo "  passed: reached the end, nothing unexplained"
fi

# 🔑 Said on every verdict, and deliberately loudest on a PASSING one (#516).
#
# A green run under one accelerator is the dangerous result, not the reassuring
# one: it is the shape both known divergences had.  TCG accepted an iretq no
# real processor would (#477) and a store to the APIC page as if it were a
# message (#432), and in both cases the suite was green for months.  A third,
# the other way round, made a correct kernel look broken (#515).
#
# So the reminder lives in the sentence people actually read, rather than in a
# checklist someone has to remember.  One line, every time.
echo "  ⓘ this asked ONE accelerator ($VACCEL)."
echo "    scripts/both-accelerators.sh x86-64 asks both and reports where they"
echo "    disagree — which is the only thing neither run can say on its own."
[ -z "$NOT_SEEN_WHOLE" ] || exit 4
}

# #1118: ablate.sh gives a Script: its arm's accelerator first, --kvm or --tcg,
# and a judge of a log boots nothing.
case ${1:-}:${2:-} in --kvm:--judge|--tcg:--judge) shift ;; esac
if [ "${1:-}" = "--judge" ]; then
	[ -n "${2:-}" ] || { echo "usage: $0 --judge <log>" >&2; exit 2; }
	LOG=$2
	verdict
	exit $?
fi


# --entry N picks the GRUB menu entry, and therefore which kind of run this is
# (#458).  Entry 0 is the ordinary boot, which now goes on into the
# machine-independent kernel; entry 2 is the terminal double-fault self-test,
# which cannot share a boot with it.  Without this the other entries are
# unreachable, because grub.cfg has timeout=0.
#
# ── --iommu intel|amd: put remapping hardware on the board (#432) ──────────
#
# 🔴 IT PUTS THE ENGINE THERE, AND THE KERNEL TURNS IT ON (#619) unless iommu= on
# its command line says otherwise, as menu entry 81's does -- and keeping the
# two separate is the whole point, because #432 asks for the cost of translation
# to be measured rather than assumed and a measurement needs two runs that
# differ in ONE thing.
#
#	./scripts/run-x86_64.sh --iommu intel --entry 81 200   the engine left
#	off ./scripts/run-x86_64.sh --iommu intel --entry 14 200   the engine on
#
# Same board, same devices, same emulated hardware doing the same work per
# DMA; the only difference is whether the kernel programmed the engine.
# Comparing entry 14 against a run with NO vIOMMU device would measure the
# emulator's device model as well, and report the sum as the IOMMU's cost.
#
# 🔴🔴 AND `amd-iommu' DOES NOT REMAP DMA UNLESS ASKED.  Its `dma-remap'
# property defaults to OFF, while `intel-iommu' remaps with no options at all
# -- so the plain device accepts the device table, the command buffer and the
# event log, completes the invalidation commands we queue, and then lets every
# DMA through.  That cost three ablations that were each correct and each
# useless, because all three were ablating a mechanism that was disarmed.  It
# is spelt out here so it is spelt right every time.
#
# ⚠️ q35 is added only when the caller named no machine.  `intel-iommu'
# requires it; a caller who chose i440fx on purpose gets their board and
# qemu's own refusal, which is a clearer answer than this quietly overriding
# them.
# ⚠️ A LOOP AND NOT TWO `if's IN A ROW, because the order the two flags are
# typed in is not something a caller should have to remember.  Written as two
# sequential tests, `--iommu intel --entry 16' would have silently left
# --entry unread and booted the default menu entry -- a run that looks fine and
# answers a different question, which is the failure this file exists to stop.
IOMMU_ARGS=""
IOMMU_NAME="none"
BOARD=""
KVM_ARGS=""
HPET_ARGS=""
EDU_ARGS=""
EDU_PAIR=""
TESTDEV_ARGS=""
PROBE_NET_ARGS=""
SWITCH_ARGS=""
BRIDGE_ARGS=""
NIC_ARGS=""
BOARD_ARGS=""
NO_PIT=0
Q35=0
HIGH_BAR=0
SOCKET1_CPU=0

# Kept before the loop below eats them, so the conditions block can say how the
# run was actually driven (#516).  A condition nobody can reproduce the command
# for is half a condition.
ORIG_ARGS="$*"

while :; do
	case "${1:-}" in
	--entry)
		[ -n "${2:-}" ] || { echo "usage: $0 [--iommu intel|amd] [--entry <n>] [seconds] [qemu args]" >&2; exit 2; }
		UROS_X86_64_BOOT_ENTRY=$2
		export UROS_X86_64_BOOT_ENTRY
		shift 2 ;;
	--iommu)
		case "${2:-}" in
		intel)	IOMMU_ARGS="-device intel-iommu" ;;
		amd)	IOMMU_ARGS="-device amd-iommu,dma-remap=on" ;;
		# #659: engines that take x2APIC ids.  QEMU's intel-iommu reports
		# EIM under TCG only with eim=on, and takes eim=on only with
		# intremap=on (vtd_decide_config() in hw/i386/intel_iommu.c,
		# 11.1.1); its amd-iommu reports XTSup with xtsup=on, beside the
		# GASup it always reports.  Under KVM both need the split irqchip,
		# which the board below then asks for.
		intel-eim)
			IOMMU_ARGS="-device intel-iommu,intremap=on,eim=on" ;;
		amd-xt)	IOMMU_ARGS="-device amd-iommu,dma-remap=on,xtsup=on" ;;
		# #684: the same engine with dma-translation=off, which reports
		# HATS 11b and puts HATDis in its IVHD: it remaps interrupts and
		# translates nothing (hw/i386/amd_iommu.c, 11.1.3).
		amd-xt-notrans)
			IOMMU_ARGS="-device amd-iommu,dma-remap=on,xtsup=on,dma-translation=off" ;;
		*)	echo "usage: $0 [--iommu intel|amd|intel-eim|amd-xt|amd-xt-notrans] [--entry <n>] [seconds] [qemu args]" >&2
			exit 2 ;;
		esac
		IOMMU_NAME=$2
		shift 2 ;;
	--hpet)
		# #598: an HPET whose comparators can send an FSB message, the
		# route -H takes wherever one can.  QEMU's can only with
		# hpet.msi=on, so without this no run here took that route, or
		# passed it over with interrupts remapped.  An option and not a
		# pass-through, so that the merge test, which gives options, can
		# ask for it.
		case "${2:-}" in
		fsb)	HPET_ARGS="-global hpet.msi=on" ;;
		*)	echo "usage: $0 [--iommu intel|amd] [--hpet fsb] [--entry <n>] [seconds] [qemu args]" >&2
			exit 2 ;;
		esac
		shift 2 ;;
	--edu)
		# #977: QEMU's educational device, vendor 1234h and device
		# 11e8h (docs/specs/edu.rst in QEMU 11.1.2): MSI with one
		# message and no MSI-X table, and a register that raises an
		# interrupt when written.  The one device here the kernel can
		# ask for a message without a table, which its boot test does.
		# An option, as --hpet is, so that the merge test can ask.
		# #978: its DMA reaches all 64 bits, where its default is 28:
		# where DMA is isolated the address a device is given is an
		# IOVA, from 4 GiB up, and edu_probe's round trip gives it one.
		# edu has no register that says its mask, so edu_probe's
		# EDU_DMA_REACH is this line's word.
		EDU_ARGS="-device edu,dma_mask=0xffffffffffffffff"
		shift ;;
	--probe-disks)
		# #914: an AHCI controller with two disks of its own and two
		# virtio disks, for chora's ahci_probe and virtio_blk_probe
		# (entry 84).  They write on them, and know them by their
		# serial numbers; the second of each carries out a command a
		# second, as a disk that takes its time.  The virtio ones have
		# the modern interface alone.  The fast one goes by the IOMMU
		# where there is one, and the slow one round it, by physical
		# addresses (#978); and that has no indirect descriptors, so
		# that a request is chained both ways.
		PROBE_DISKS=1
		shift ;;
	--queue-disks)
		# #965: an AHCI controller with three disks of its own and three
		# virtio disks, for the queues that chora serves them by (entry
		# 87).  blkq_test writes on them, and finds each by its serial
		# number: UROS-QA- for the controller's and UROS-QV- for virtio's,
		# and then what it is.  FAST is a disk; SLOW carries out a command a
		# second; and BAD has one block, at 4 MiB, that it neither reads nor
		# writes, and a cache that it does not empty.  Of virtio's the slow one goes
		# by physical addresses, and has no indirect descriptors.
		QUEUE_DISKS=1
		shift ;;
	--volume-disks)
		# #967: six disks with the tables that sfdisk gives them, three of an
		# AHCI controller's and three of virtio's, for volume_test (entry 89),
		# which finds their partitions by name.  scripts/volume_disks.py makes
		# them, says what is on each, and after the boot compares what the test
		# was not to write with what it was.  The controller and the disk whose
		# driver the test stops are where it knows them to be.
		VOLUME_DISKS=1
		shift ;;
	--queue-root)
		# #965: disks for ext_server to mount off chora's drivers (entry 88).
		# UROS-ROOT holds what the boot's AHCI disk has in its first partition,
		# and is where this option says: `ahci', on a controller of its own, or
		# `virtio'.  The others are by the other: UROS-DISK2, which xfile_test
		# writes on and the host reads back, and UROS-DISK3, which refuses to
		# write out its own cache.  The first and the last are a file system
		# each, whole and with no table, found by their serial numbers; the
		# second's is in a partition, found by its name (#967).  And in one of a
		# fourth there is what ext_server is not to mount: with `ahci' a file
		# system that has more blocks than its partition (#725), and with
		# `virtio' one whose partition is of Linux's type.
		# `large' is for entry 90 (#725): the root as with `ahci', and on
		# virtio's disk, in a partition, a file system of 5 GiB whose first four
		# have no room (scripts/past_4_gib.py), so that what the boot writes is
		# past them.
		QUEUE_ROOT=${2:-}
		case $QUEUE_ROOT in
		ahci|virtio|large)	shift 2 ;;
		*)		echo "run-x86_64.sh: --queue-root ahci, virtio or large, not '$QUEUE_ROOT' (#965)" >&2
				exit 2 ;;
		esac ;;
	--probe-net)
		# #978: two virtio network cards, for chora's virtio_net_probe
		# (entry 85), which knows them by these addresses.  Each is on a
		# user network of its own, where QEMU answers ARP for 10.0.2.2.
		# The first has the legacy interface too and goes round the IOMMU,
		# by physical addresses; the second has the modern one alone and
		# goes by it.  A -netdev takes the board's own card away, and -nic
		# user asks for it again: other tests are about that one.
		PROBE_NET_ARGS="-nic user
	-netdev user,id=probenet1
	-device virtio-net-pci,netdev=probenet1,mac=52:54:00:55:4e:01,romfile=
	-netdev user,id=probenet2
	-device virtio-net-pci,netdev=probenet2,mac=52:54:00:55:4e:02,romfile=,disable-legacy=on,iommu_platform=on"
		shift ;;
	--testdev)
		# #964: QEMU's pci-testdev, vendor 1b36h and device 0005h, which
		# crash_probe declares: a module that dies at its start every
		# time, for the HAL to start again up to its limit and give up.
		TESTDEV_ARGS="-device pci-testdev"
		shift ;;
	--e1000e)
		# #590: the 82574L in place of the default card, an 82540EM
		# with no message-signalled interrupt to give: on the i440FX
		# board the one card with an MSI-X table, which irq_claim_test
		# owns, so that its message-signalled arms run there and not
		# only on q35.  -nic none takes the default card away, and the
		# 82574L lands after the disks, where the AHCI controller
		# shares line 11 with virtio-blk (#1132).  An option, as --edu
		# is, so that the merge test can ask.
		NIC_ARGS="-nic none -device e1000e"
		shift ;;
	--no-pit)
		# #679: a board without the 8254, as a chipset whose firmware
		# gates it leaves one -- QEMU's pit=off, on pc and q35 alike.
		# Its ports then read all ones: the TSC's calibration finds
		# channel 2 never moving, and the self-tests that time a
		# window by it must say NOT ASKED of the windows they could
		# not wait, where ten of them said WRONG of empty counts.  An
		# option, as --e1000e is, so that the merge test can ask.
		NO_PIT=1
		shift ;;
	--q35)
		# #619: the board that --iommu brings, with no engine on it: its
		# devices, and nothing that confines them.  An option, as
		# --no-pit is, so that the merge test can ask: a -machine goes
		# after the seconds, and its rows' flags go before --entry.
		Q35=1
		shift ;;
	--high-bar)
		# #1125: a card with 2 GiB of memory, which the firmware has no
		# room for below 4 GiB, for hal_bar_test's arms about an
		# address of more than 32 bits.  The memory is a file of the
		# host's, marked at both ends before the boot, so that what the
		# test finds there it has not written itself.
		HIGH_BAR=1
		shift ;;
	--edu2)
		# #982: two of them, the same class twice, for
		# pci_function_test: a capability for one function claims
		# that one and is refused the other.  Each as --edu makes it.
		EDU_ARGS="-device edu,dma_mask=0xffffffffffffffff -device edu,dma_mask=0xffffffffffffffff"
		shift ;;
	--edu-pair)
		# #1181: the two as functions of one device, behind a root port:
		# nothing keeps them apart, and the HAL starts a driver for each.
		# It takes PCI Express, and Intel's engine: the check below says
		# why.
		#
		# And beside them a card with 4 GiB of memory, on a processor of
		# 38 address bits, so that the firmware puts it from 4 GiB up,
		# where a domain's addresses begin: with more bits it has 64-bit
		# windows at the top of them, past what a domain hands out.
		EDU_PAIR=1
		EDU_ARGS="-device pcie-root-port,id=ep0,chassis=9,slot=9"
		EDU_ARGS="$EDU_ARGS -device edu,bus=ep0,addr=0.0,multifunction=on,dma_mask=0xffffffffffffffff"
		EDU_ARGS="$EDU_ARGS -device edu,bus=ep0,addr=0.1,dma_mask=0xffffffffffffffff"
		EDU_ARGS="$EDU_ARGS -object memory-backend-ram,id=ep1,size=4G,reserve=off -device ivshmem-plain,memdev=ep1,bus=ep0,addr=0.2"
		shift ;;
	--switch)
		# #1181: a board with devices that nothing keeps apart, for
		# pci_apart_test, which asks about five of QEMU's xHCI
		# controllers: one behind each port of a switch, whose ports
		# have no Access Control Services in QEMU 11.1.3; two that are
		# functions of one device, behind a root port; and one by
		# itself behind another.  The root ports have it.  It takes
		# PCI Express, and so --iommu, whose board is a Q35.  An option,
		# as --edu2 is, so that the merge test can ask.
		SWITCH_ARGS="-device pcie-root-port,id=sw0,chassis=1,slot=1 -device x3130-upstream,id=sw1,bus=sw0"
		SWITCH_ARGS="$SWITCH_ARGS -device xio3130-downstream,id=sw2,bus=sw1,chassis=2,slot=2 -device qemu-xhci,bus=sw2"
		SWITCH_ARGS="$SWITCH_ARGS -device xio3130-downstream,id=sw3,bus=sw1,chassis=3,slot=3 -device qemu-xhci,bus=sw3"
		SWITCH_ARGS="$SWITCH_ARGS -device pcie-root-port,id=sw4,chassis=4,slot=4"
		SWITCH_ARGS="$SWITCH_ARGS -device qemu-xhci,bus=sw4,addr=0.0,multifunction=on -device qemu-xhci,bus=sw4,addr=0.1"
		SWITCH_ARGS="$SWITCH_ARGS -device pcie-root-port,id=sw5,chassis=5,slot=5 -device qemu-xhci,bus=sw5"
		shift ;;
	--bridge)
		# #1179: a board with two devices behind one PCI bridge, whose
		# requests carry one id, for pci_group_test: an edu, whose DMA it
		# drives, and an xHCI controller, which it holds.  "pci" is a
		# conventional bridge on the root complex, which sends all under
		# its own id; "pcie" a PCI Express to PCI bridge behind a root
		# port, which sends it under its secondary bus number; "edus" is
		# that with two edu devices, for entry 70, whose HAL starts a
		# driver for each.  It takes --iommu, whose board is a Q35.
		case "${2:-}" in
		pci)	BRIDGE_ARGS="-device i82801b11-bridge,id=br0,bus=pcie.0" ;;
		pcie|edus)
			BRIDGE_ARGS="-device pcie-root-port,id=br1,chassis=11,slot=11 -device pcie-pci-bridge,id=br0,bus=br1" ;;
		*)	echo "usage: $0 --iommu intel|amd --bridge pci|pcie|edus [--entry <n>] [seconds] [qemu args]" >&2
			exit 2 ;;
		esac
		BRIDGE_ARGS="$BRIDGE_ARGS -device edu,bus=br0,addr=1.0,dma_mask=0xffffffffffffffff"
		if [ "$2" = edus ]; then
			BRIDGE_ARGS="$BRIDGE_ARGS -device edu,bus=br0,addr=2.0,dma_mask=0xffffffffffffffff"
		else
			BRIDGE_ARGS="$BRIDGE_ARGS -device qemu-xhci,bus=br0,addr=2.0"
		fi
		shift 2 ;;
	--kvm)
		# 🔑 AN OPTION AND NOT A PASS-THROUGH FLAG (#567).
		#
		# `-enable-kvm' works only if the caller remembered to put a
		# budget in front of it, because everything after the first
		# positional goes to qemu.  A caller that forgets puts the flag
		# in the budget's slot -- which both-accelerators.sh did on
		# every x86-64 call it ever made, so the KVM half of the tool
		# built to ask BOTH accelerators had never once run under KVM.
		# Asked for here, before the positionals, it cannot land in the
		# wrong slot at all.
		KVM_ARGS="-enable-kvm"
		shift ;;
	--tcg)
		# #1118: TCG, the default, said: ablate.sh gives it to a Script:
		# of a TCG arm as it gives --kvm to one of a KVM arm.
		KVM_ARGS=""
		shift ;;
	--socket1-cpu)
		# 🔑 A PROCESSOR WHOSE APIC ID IS NOT ITS NUMBER (#663).
		#
		# QEMU numbers its processors 0 to N-1 and gives processor N
		# the APIC id N, so a kernel that used the id as the number
		# passed every run here.  OMEGA's E-cores have ids 64 to 94.
		# This adds one processor at socket 1, core 0: with the -smp
		# the caller gives -- sockets=2,cores=64 and a maxcpus of 128,
		# say -- that is APIC id 64, beside the boot processor's 0, and
		# a MADT of 128 entries of which two are enabled.
		SOCKET1_CPU=1
		shift ;;
	*)
		break ;;
	esac
done

# 🔴 AN ENTRY GRUB.CFG HAS, OR NO RUN (#1098).
#
# make-disk-x86_64.sh writes the entry into entry.cfg as GRUB's default, and
# GRUB, given a default that names no entry, boots the first -- entry 0, the
# kernel and boot_probe alone, which passes.  `--entry 73' in a tree whose
# grub.cfg ended at 72 came out "passed: reached the end, nothing
# unexplained", a run of an entry that was never booted.  Asked before
# anything is built, from the grub.cfg of this tree, which is the one the disk
# is given; a refusal, 2, as a command line this script cannot use is.
GRUB_ENTRIES=$(grep -c '^menuentry' "$REPO/uros/src/mach_kernel/x86_64/boot/grub.cfg")
case "${UROS_X86_64_BOOT_ENTRY:-0}" in
''|*[!0-9]*)
	echo "run-x86_64: entry '${UROS_X86_64_BOOT_ENTRY}' is not a number: refused (#1098)" >&2
	exit 2 ;;
esac
if [ "${UROS_X86_64_BOOT_ENTRY:-0}" -ge "$GRUB_ENTRIES" ]; then
	echo "run-x86_64: entry ${UROS_X86_64_BOOT_ENTRY} is not in this tree's grub.cfg, which has $GRUB_ENTRIES entries, 0 to $((GRUB_ENTRIES - 1)): refused, since GRUB would boot entry 0 in its place (#1098)" >&2
	exit 2
fi

# #1181: QEMU's AMD engine writes a refused device down by its device and function
# alone -- amdvi_page_fault() is given as->devfn (hw/i386/amd_iommu.c, 11.1.3) --
# so in its log one behind a root port is bus 0's, and edu_probe, which asks the
# kernel what its device was refused, has no answer there.  Refused, as an entry
# that is not there is.
if [ -n "$EDU_PAIR" ]; then
	case "$IOMMU_NAME" in
	intel*)	;;
	*)	echo "run-x86_64: --edu-pair asks Intel's engine, --iommu intel, and there is $IOMMU_NAME: refused (#1181)" >&2
		exit 2 ;;
	esac
fi

# ── The seconds are a BACKSTOP, not the instrument (#408) ──────────────────
#
# This used to be `timeout $SECS qemu ...', so how long the caller guessed
# decided the verdict.  It decided one: fpu_stress announced its three threads,
# the machine dropped to battery and ran at 1.40 GHz instead of 3.99, the boot
# took three times as long, the watchdog cut it off before the answer and the
# run was reported as PASSED.
#
# Losing performance to the governor is expected.  Losing the ANSWER to it is
# not, and a verdict that depends on the processor's clock is not a verdict.
#
# So the run now ends when the KERNEL says it has ended, and the seconds only
# stop a machine that is genuinely wedged.  A slower processor makes the run
# take longer and changes nothing else -- which is the property the number
# never had.
#
# The terminators -- DONE_RE, KERNEL_TEST_DONE_RE and RESTART_RE -- are
# defined above verdict(), with what each one is and why: the verdict asks a
# log it judges for them too (#1117).
# The live run's own copy: DONE_RE stays as it is, for the verdict to build
# a judged log's ends from (#1117).
RUN_DONE_RE=$DONE_RE
entry_has_bundle "${UROS_X86_64_BOOT_ENTRY:-0}" ||
	RUN_DONE_RE="$RUN_DONE_RE|$KERNEL_TEST_DONE_RE"

SECS_IN=${1:-90}
[ $# -gt 0 ] && shift

# 🔴 AND A BUDGET THAT IS NOT A NUMBER IS A REFUSAL, NOT A RUN (#567).
#
# The first positional is the watchdog's budget and everything after it goes to
# qemu, so a caller that forgets the budget puts a qemu FLAG in this slot.  It
# was taken silently: `budget: -enable-kvms' was printed in the conditions
# block, the arithmetic below turned it into zero, and the run failed with
# "NOTHING ARRIVED ... after 0s of running" -- a sentence about a kernel, for a
# qemu that was never asked to start.
#
# both-accelerators.sh did exactly that on every x86-64 call it has ever made:
# `run-x86_64.sh "$@" -enable-kvm' with no seconds in "$@".  So the KVM arm of
# the tool whose whole purpose is to ask BOTH accelerators had never once run
# under KVM, and it went on to report which lines appeared "only under TCG" --
# a disagreement between one accelerator and nothing.
#
# 🔑 Status 2, which this script already means "I refused to start": three and
# one are different findings and must not share a sentence (#517).
case "$SECS_IN" in
*[!0-9]*|"")
	echo "run-x86_64.sh: the first argument is the watchdog budget in" >&2
	echo "  SECONDS, and '$SECS_IN' is not a number.  Everything after it" >&2
	echo "  goes to qemu, so this is almost always a qemu flag typed with" >&2
	echo "  no budget in front of it:" >&2
	echo "      run-x86_64.sh 90 $SECS_IN $*" >&2
	exit 2
	;;
esac
SECS=$SECS_IN

# What the caller actually handed to qemu, kept for the verdict.
#
# ⚠️ In a variable and not read as "$*" where it is printed: the verdict runs
# inside a function, where "$*" is the FUNCTION's arguments and comes out
# empty.  Which is how the first version of the refusal message named no
# arguments at all -- in the one line whose whole job is to show the caller
# what it typed.
RUN_ARGS="$*"

# 🔴 WHICH TREE THIS IMAGE IS MADE FROM, looked at before the build reads it
# (#587).  The build below runs at every boot, from the tree as it stands, so a
# run is whatever that tree is at this moment, and a campaign that spans an
# edit, a checkout or a rebase mixes two trees under logs that look alike.
# The tree is the one $BUILD was configured from, not necessarily this
# script's, and it is looked at twice more: once the image is made, and when
# the run ends (run-conditions.sh, uros_tree_open and after).
uros_tree_open "$BUILD" "$REPO"

# What the disk image is made of.  Not `uros_iso': that target builds these
# five and then spends a second and forty megabytes producing a CD that no
# longer boots anything.  The ISO still exists as a target, for the bare-metal
# and Bochs paths that have no disk.
#
# A build that fails is a boot not made, and says so with the status of one
# (#694).  Under set -e it ended the script with ninja's status, 1, the one that
# says the kernel failed, and with nothing on the screen: ninja writes the
# failed command and the compiler's errors to its standard output, which went
# to /dev/null.  Their end is printed now.
#
# #1130: one ninja at a time in a build.  Two runs in slots may boot the same
# build, and two ninjas in one build directory write the same files; the
# second waits on the first, and finds nothing left to do.
if command -v flock >/dev/null 2>&1; then
	exec 8>"$BUILD/.run-x86_64-build.lock"
	flock 8
fi
if ! NINJA_OUT=$(ninja -C "$BUILD" mach_kernel boot_probe name_server_bin \
	bootstrap_server bootstrap_bundle); then
	printf '%s\n' "$NINJA_OUT" | tail -n 20 >&2
	echo "run-x86_64.sh: the build in $BUILD failed -- nothing was booted" >&2
	exit 2
fi
exec 8>&-

# One run at a time, enforced rather than remembered.
#
# Two of these used to destroy each other: each killed every qemu on the
# machine before it booted, the other's among them, and both reported
# processors that never arrived. That happened, and produced twelve
# consecutive "failures" of a kernel that was fine.
#
# So take a lock and refuse rather than interleave. A refusal is a fact; two
# runs fighting is a lie with a plausible shape.
#
# ── What this run gives back, and only that (#618) ─────────────────────
#
# 🔴 IT KILLED EVERY qemu-system-x86_64 IT COULD SIGNAL, by name, right here:
# a boot held under gdb with -s -S, another tool's machine, another project's.
# The lock had long made a sibling run impossible to meet, and the one qemu
# this script can leave behind is the one it started, whose PID it knows.  So
# that one is stopped by PID -- at the end of the run, and by the trap below
# on EXIT, INT, TERM and HUP -- and nothing is killed by name.  Any other qemu
# alive when the run starts, or still alive when it ends, is named in the run
# conditions with its command line: it competes for the processors the run is
# measured on, and on the same build nothing else stops it -- make-disk below
# makes the images anew, so the other qemu keeps its own, unlinked, and holds
# no lock on these (measured: on the same files a second qemu refuses, "Failed
# to get "write" lock"; after make-disk it starts).
#
# 🔴 AND THE TRAP ENDS THE RUN.  It removed the lock and let bash go on, so a
# run sent INT or TERM kept polling its qemu with the lock already gone, and
# another run could take it and boot beside it.  Now qemu goes first, then the
# lock, then the script, by the signal it was sent.
#
# 🔴 AND A SECOND SIGNAL WAITS UNTIL THE LOCK IS BACK (#801).  The trap put
# INT, TERM and HUP back to their default first, so a second one ended the
# script holding the lock -- and systemctl sends one: a unit's main process, a
# script with no trap, dies on the first SIGTERM, and what is left of the unit
# is signalled again.  On 31 October the lock stayed after a stopped campaign,
# and the next run refused to start until it was removed by hand; stopped the
# same way (harness-lifecycle-check.sh's unitstop), it left it in 3 of 3.  So
# the signals are ignored while qemu and the lock go, and get their default
# back only for the kill that ends the script.
#
# 🔴 THE LOCK IS GIVEN BACK ONLY WHILE IT IS STILL THIS RUN'S: the directory's
# device, inode and change time, taken right after mkdir, as fbcons-readback.py
# does (#661).  A lock removed by hand and taken again by another run is that
# run's; removing it let a third one in.  A signal in the instant between the
# mkdir and the note leaves the lock where it is: a refusal later, not a run
# let in.
#
# #1130: a run in a slot takes that slot's lock, a directory beside this one,
# and refuses a slot name, cores taskset will not take, or the default log,
# which every run would write; see the exclusion after the mkdir.
LOCK_MAIN=/tmp/uros-x86_64-run.lock
LOCK=$LOCK_MAIN
if [ -n "$SLOT" ]; then
	case $SLOT in
	*[!a-z0-9-]*)
		echo "run-x86_64.sh: UROS_X86_64_SLOT=$SLOT -- a slot is named with a-z, 0-9 and - alone" >&2
		exit 2 ;;
	esac
	if [ -z "$SLOT_CORES" ] || ! taskset -c "$SLOT_CORES" true 2>/dev/null; then
		echo "run-x86_64.sh: slot $SLOT needs UROS_X86_64_CORES, processors of this machine taskset can pin a qemu to (it is '$SLOT_CORES')" >&2
		exit 2
	fi
	if [ -z "${UROS_X86_64_LOG:-}" ]; then
		echo "run-x86_64.sh: a run in slot $SLOT writes a log of its own, UROS_X86_64_LOG -- the default one is every run's" >&2
		exit 2
	fi
	LOCK=$LOCK_MAIN.slot-$SLOT
fi
LOCK_ID=""
QPID=""
QEMU_REAPED=""
lock_id() {
	LC_ALL=C stat -c '%d:%i:%.9Z' "$LOCK" 2>/dev/null || true
}
# 🔴 #984: A QEMU TOLD TO GO MAY NOT GO.  In the sweep of 22/11
# 807-pmap-enter-takes-the-leaf's guest ran on in one processor after its
# panic under TCG: qemu, sent TERM, said "terminating on signal 15" and never
# ended -- its vCPU thread at full speed, the rest of it asleep -- and the wait
# for it, which had no bound, held the run, ablate.sh and the sweep's job for
# their last 2 h 39 min.  So a qemu still there QEMU_TERM_WAIT seconds after its
# TERM is killed, and the run says so.  Before its wait a qemu that has gone is
# a zombie, which kill -0 cannot tell from one still running: /proc can.
QEMU_TERM_WAIT=15
qemu_end() {	# PID: this script's qemu, sent TERM, waited for, killed if it stays
	kill "$1" 2>/dev/null || return 0
	_qe_i=0
	while [ "$_qe_i" -lt $((QEMU_TERM_WAIT * 5)) ]; do
		_qe_st=$(cat "/proc/$1/stat" 2>/dev/null) || break
		_qe_st=${_qe_st##*) }
		[ "${_qe_st%% *}" = Z ] && break
		sleep 0.2
		_qe_i=$((_qe_i + 1))
	done
	if [ "$_qe_i" -ge $((QEMU_TERM_WAIT * 5)) ]; then
		echo "  qemu (pid $1) did not end $QEMU_TERM_WAIT s after SIGTERM, and was killed (#984)"
		kill -KILL "$1" 2>/dev/null || true
	fi
	wait "$1" 2>/dev/null || true
}
give_back() {
	# #1040: the monitor's socket and the file its answer came back through,
	# named by this script's PID, so no other run's.  Unlinked while qemu
	# may still hold the socket open, which takes nothing from it.
	[ -z "${QMP_SOCK:-}" ] || rm -f "$QMP_SOCK" "$LOG.qemu-pci" "$LOG.qemu-cpus"

	# Before the line that sets QPID, the qemu just started is $!, the only
	# job this script has put in the background by then: the wait's own
	# (waited(), #801) all come after it.  Asked all the same whether
	# it is a qemu and this script's child: a job added before it one day,
	# or a PID the system gave to someone else once qemu was reaped, is
	# never the one killed.
	_qpid=${QPID:-$!}
	if [ -n "$_qpid" ] && [ -z "$QEMU_REAPED" ] && kill -0 "$_qpid" 2>/dev/null; then
		_stat=$(cat "/proc/$_qpid/stat" 2>/dev/null || true)
		# shellcheck disable=SC2086
		set -- ${_stat##*) }
		case "$(cat "/proc/$_qpid/comm" 2>/dev/null):${2:-}" in
		qemu-system*:"$$")
			qemu_end "$_qpid" ;;
		esac
	fi
	QEMU_REAPED=1
	if [ -n "$LOCK_ID" ] && [ "$(lock_id)" = "$LOCK_ID" ]; then
		rmdir "$LOCK" 2>/dev/null || true
	elif [ -n "$LOCK_ID" ]; then
		echo "run-x86_64.sh: the lock was not this run's any more when it ended ($LOCK): left as it is" >&2
	fi
	LOCK_ID=""
}
stopped_by() {
	trap - EXIT
	trap '' INT TERM HUP
	give_back
	echo "run-x86_64.sh: stopped by SIG$1 -- its qemu stopped and the lock given back" >&2
	trap - INT TERM HUP
	kill -s "$1" "$$"
}
trap give_back EXIT
trap 'stopped_by INT' INT
trap 'stopped_by TERM' TERM
trap 'stopped_by HUP' HUP
if ! mkdir "$LOCK" 2>/dev/null; then
	if [ -n "$SLOT" ]; then
		echo "another run is in slot $SLOT ($LOCK) — refusing to interleave" >&2
	else
		echo "another run-x86_64.sh is in flight ($LOCK) — refusing to interleave" >&2
	fi
	exit 2
fi
LOCK_ID=$(lock_id)
# #1130: a run in a slot and a run with the machine to itself exclude each
# other.  Each asks after it holds its own lock, so two taking theirs at the
# same moment both refuse at worst, and never both go: a run alone is alone,
# and the slots share the machine with each other only.  The exit gives the
# lock just taken back.
if [ -n "$SLOT" ]; then
	if [ -d "$LOCK_MAIN" ]; then
		echo "a run with the machine to itself is in flight ($LOCK_MAIN) — refusing slot $SLOT" >&2
		exit 2
	fi
else
	for _sl in "$LOCK_MAIN".slot-*; do
		[ -d "$_sl" ] || continue
		echo "a run in a slot is in flight ($_sl) — refusing to take the machine" >&2
		exit 2
	done
fi
OTHER_QEMU_AT_START=$(uros_other_qemus)

mkdir -p "$(dirname "$LOG")"
echo "=== booting disk-x86_64.img (watchdog ${SECS}s, a backstop only) $* ==="

# The whole stream goes to the log; the console keeps seeing the lines it
# always showed. The verdict reads the log, not the filtered view, because a
# failure that the filter drops is exactly the one worth catching.
# A CPU model, unless the caller named one (#459).
#
# The default without -cpu is qemu64, which does NOT advertise the TSC
# deadline timer -- so the kernel would silently fall back to the LAPIC
# one-shot backend on every run and the deadline path would be tested by
# nobody.  `max' advertises it under either accelerator.
#
# Named explicitly rather than left to the default so that which backend ran
# is a property of the command line, not of whatever qemu picks this year.
case " $* " in
*" -cpu "*)	CPU_ARGS="" ;;
*)		CPU_ARGS="-cpu max${EDU_PAIR:+,host-phys-bits=off,phys-bits=38}" ;;
esac

# The added processor's type has to be the -cpu model's, and only the default
# is known here: refused rather than guessed for a model the caller named (#663).
SOCKET1_ARGS=""
if [ "$SOCKET1_CPU" = 1 ]; then
	[ -n "$CPU_ARGS" ] || { echo "run-x86_64: --socket1-cpu adds a processor of the default model, -cpu max, and the command line names another" >&2; exit 2; }
	SOCKET1_ARGS="-device max-x86_64-cpu,socket-id=1,core-id=0,thread-id=0"
fi

# ── How much memory, and it was never said (#427) ─────────────────────
#
# 🔴 THIS SCRIPT PASSED NO -m AT ALL, so every x86-64 run this port has made
# ran on whatever qemu defaults to -- 128 MiB.  i386's run-qemu.sh has said
# `-m 512M' since it was written, so the two targets were not being given the
# same machine, and nothing anywhere said which one either of them had.
#
# ⚠️ It is not only a matter of room.  How much RAM a guest has decides where
# its PHYSICAL addresses stop being memory, and that changes what an experiment
# means: a mapping of physical 0x80000000 reaches the PCI hole on a 512 MiB
# machine and ordinary RAM on a four-gigabyte one.  The #427 ablation that
# narrows a physical address to 32 bits lands on exactly that address, so a
# default nobody chose was deciding whether the check could fail at all.
#
# Same shape as the two above: a default that is stated, and a command line
# that wins over it.
case " $* " in
*" -m "*)	MEM_ARGS="" ;;
*)		MEM_ARGS="-m 512M" ;;
esac

# 🔥 And WHICH ACCELERATOR, said out loud (#477).
#
# This script has never passed -enable-kvm, so every x86-64 run this port has
# ever made was TCG -- while the comment above used to reason about what "KVM
# emulates in its in-kernel LAPIC", which is a sentence about a thing that was
# not happening.  Nobody noticed because nothing said.
#
# It matters beyond tidiness: TCG does not perform every check the hardware
# does.  It accepted an iretq whose SS.RPL did not match its CS.RPL, so a
# kernel that could not have entered ring 3 twice on a real processor booted
# here for months (#477).  A run under one is not evidence about the other.
#
# Still opt-in rather than the default: on a rare or SMP-timing defect,
# accelerating CHANGES the experiment, and those hunts want TCG.  What changes
# here is only that the answer is on the screen instead of in someone's head.
#
# ⚠️ $KVM_ARGS AS WELL AS "$@", because --kvm takes the flag out of the
# pass-through (#567).  Reading only "$@" would have printed `accelerator: TCG'
# at the top of a KVM run -- the conditions block lying about the one condition
# it exists to record, which is worse than not recording it.
#
# 🔴 #1117: AND -accel BY ITS VALUE.  Any -accel was taken for KVM, so a run
# given `-accel tcg' said KVM in its conditions, and an engine's board took
# KVM's split irqchip under TCG.  Each accelerator the command line names --
# -enable-kvm, -accel's value, -machine's accel= -- in its order, and qemu
# takes the first it can start: the first named is the one said, and KVM, which
# a host may refuse, is said as asked for.
ACCEL=
_accel_next=
for _a in $KVM_ARGS "$@"; do
	_said=
	case $_accel_next in
	accel)	case $_a in
		kvm|kvm,*)	_said="KVM (asked for on the command line)" ;;
		*)		_said="$(printf '%s' "${_a%%,*}" | tr a-z A-Z) (asked for on the command line: -accel $_a)" ;;
		esac ;;
	machine) case ",$_a," in
		*,accel=kvm*)	_said="KVM (asked for on the command line)" ;;
		*,accel=*)	_m=${_a#*accel=}
				_m=${_m%%,*}
				_said="$(printf '%s' "${_m%%:*}" | tr a-z A-Z) (asked for on the command line: -machine ...accel=$_m)" ;;
		esac ;;
	*)	case $_a in
		-enable-kvm)	_said="KVM (asked for on the command line)" ;;
		esac ;;
	esac
	case $_accel_next:$_a in
	:-accel)		_accel_next=accel ;;
	:-machine|:-M)		_accel_next=machine ;;
	*)			_accel_next= ;;
	esac
	[ -n "$ACCEL" ] || ACCEL=$_said
done
[ -n "$ACCEL" ] || ACCEL="TCG (no -enable-kvm; add it to use the host)"
echo "=== accelerator: $ACCEL ==="

# The board, when --iommu asked for an engine and the caller named none.
#
# ⚠️ Only then.  `intel-iommu' requires q35 and the default `pc' is a 1996
# i440FX; a caller who named a machine on purpose gets theirs, and qemu's own
# refusal, which says more than this silently overriding them would.
#
# #659: and under KVM, an engine that takes x2APIC ids asks for the split
# irqchip.  QEMU remaps interrupts only with the I/O APIC out of the host
# kernel: under the full irqchip intremap defaults to off, and intremap=on is
# refused (x86_iommu_realize() in hw/i386/x86-iommu.c, 11.1.1); and under the
# split one, eim=on and xtsup=on need KVM's X2APIC_API (vtd_decide_config(),
# amdvi_sysbus_realize()).  Decided by $ACCEL above, which reads -enable-kvm
# and -accel wherever they came from (#567).  The plain engines keep the full
# irqchip, and remap nothing under KVM, as before.
if [ "$NO_PIT" = 1 ]; then
	case " $* " in
	*" -machine "*|*" -M "*)
		echo "run-x86_64: --no-pit and a -machine of the caller's: put pit=off in that -machine -- refused (#679)" >&2
		exit 2 ;;
	esac
fi
if [ "$Q35" = 1 ]; then
	case " $* " in
	*" -machine "*|*" -M "*)
		echo "run-x86_64: --q35 and a -machine of the caller's: one of the two -- refused (#619)" >&2
		exit 2 ;;
	esac
fi
if [ -n "$IOMMU_ARGS" ]; then
	BOARD="q35"
	case "$IOMMU_NAME:$ACCEL" in
	intel-eim:KVM*|amd-xt:KVM*|amd-xt-notrans:KVM*)
		BOARD="q35,kernel-irqchip=split" ;;
	esac
	[ "$NO_PIT" = 1 ] && BOARD="$BOARD,pit=off"
	case " $* " in
	*" -machine "*|*" -M "*)	: ;;
	*)				IOMMU_ARGS="-machine $BOARD $IOMMU_ARGS" ;;
	esac
elif [ "$NO_PIT" = 1 ] || [ "$Q35" = 1 ]; then
	# #679: the default board, which no -machine names otherwise, or #619's.
	BOARD="pc"
	[ "$Q35" = 1 ] && BOARD="q35"
	[ "$NO_PIT" = 1 ] && BOARD="$BOARD,pit=off"
	BOARD_ARGS="-machine $BOARD"
fi

# Which board, said apart from the engine on it (#591).  The run's conditions
# put the engine's name on their `machine:' line, so every default run said
# "machine: none" and an --iommu run named the engine and not q35; the default
# board, the fallback beside it, could never be printed.
case " $* " in
*" -machine "*|*" -M "*)	MACHINE_SAID="from the command line" ;;
*)				MACHINE_SAID=${BOARD:-pc (i440FX, 1996)} ;;
esac

# 🔑 Said out loud for the same reason the accelerator is (#477): a run whose
# board is not on the screen is a result somebody will later have to guess the
# conditions of.  "none" is an answer -- on a board with no engine nothing is
# isolated, whatever the command line, which is a real thing to want and a
# terrible thing to mistake for translation being on.
echo "=== iommu on the board: $IOMMU_NAME ==="
echo "=== memory: ${MEM_ARGS:-from the command line} ==="

uros_conditions_open
: > "$LOG"

# shellcheck disable=SC2086
# ── The boot disk (#520) ──────────────────────────────────────────────
#
# 🔑 NOTHING OUTSIDE THE DISKS TAKES PART IN THE BOOT.  GRUB lives in this image's
# MBR and reads the kernel and the bundle out of its one ext2 partition; the
# bundle's drivers find the root on the AHCI disk below.  There is no -cdrom, no
# -kernel and no -initrd.
#
# ⚠️ Which is why `-boot d' is gone.  It was here because the disk had an MBR
# with no boot code and QEMU, preferring the hard disk, would stop at "Booting
# from Hard Disk..." having never touched the ISO.  The MBR has boot code now,
# and that stop is the desired behaviour.
#
# Rebuilt every run, not on demand.  --entry N is written INTO the image, as
# /boot/grub/entry.cfg, so a disk that is merely up to date with the binaries
# can still be selecting yesterday's menu entry.  It costs about a second.
#
# 🔴 EXCEPT a second AHCI disk named by UROS_X86_64_AHCI2_IMAGE (#498).  That
# is a disk ANOTHER boot wrote -- typically the one i386 leaves after reading
# this target's file and writing its own: the bytes on it are the evidence, so it
# is never the build's to recreate, nor this run's to write.  The disk builder is
# told to make the first AHCI disk only.
#
# #966: and what is on it, the file system of its first partition, is given to the
# machine as i386 left it in a partition named disk2 of a GPT's, by which name
# ext_server mounts it.  i386's disks have an MBR, which has no names.  What this
# run writes is on that copy, and is given to i386 by disk_image.py's
# first-partition.
#
# #1130: a run in a slot makes its images in a directory of its slot's, inside
# the build: the build's own are a run's that has the machine to itself, and a
# second qemu on them refuses to start ("Failed to get write lock").
DISKDIR=$BUILD
if [ -n "$SLOT" ]; then
	DISKDIR=$BUILD/slot-$SLOT
	mkdir -p "$DISKDIR"
	UROS_X86_64_DISK=$DISKDIR/disk-x86_64.img
	export UROS_X86_64_DISK
fi

# A disk that could not be made is a boot not made (#1120).  Under set -e it
# ended this script with make-disk-x86_64.sh's status, 1, the one that says the
# kernel failed: on a machine whose file system was full, ablate.sh read fixed
# trees FAILED and ablated ones NOT CAUGHT, of boots that never were.
no_disks()
{
	echo "run-x86_64.sh: make-disk-x86_64.sh could not make the disks --" \
	     "nothing was booted" >&2
	exit 2
}

AHCI_DISK2=
if [ -n "${UROS_X86_64_AHCI2_IMAGE:-}" ]; then
	if [ ! -f "$UROS_X86_64_AHCI2_IMAGE" ]; then
		echo "run-x86_64.sh: UROS_X86_64_AHCI2_IMAGE=$UROS_X86_64_AHCI2_IMAGE" \
		     "does not exist" >&2
		exit 2
	fi
	UROS_X86_64_AHCI_DISKS="$DISKDIR/disk-x86_64-ahci.img" \
		"$REPO/scripts/make-disk-x86_64.sh" >&2 || no_disks
	AHCI_DISK2=$DISKDIR/disk-another-boots.img
	python3 "$REPO/scripts/disk_image.py" first-partition \
		"$UROS_X86_64_AHCI2_IMAGE" "$DISKDIR/another-boots.part" &&
	python3 "$REPO/scripts/disk_image.py" in-a-gpt \
		"$DISKDIR/another-boots.part" "$AHCI_DISK2" uros disk2 || {
		echo "run-x86_64.sh: what $UROS_X86_64_AHCI2_IMAGE has in its first" \
		     "partition could not be given to the machine (#966)" >&2
		exit 2
	}
	rm -f "$DISKDIR/another-boots.part"
	echo "run-x86_64.sh: the second AHCI disk is $AHCI_DISK2, with what is in" \
	     "the first partition of $UROS_X86_64_AHCI2_IMAGE (#498, #966)" >&2
elif [ -n "$SLOT" ]; then
	UROS_X86_64_AHCI_DISKS="$DISKDIR/disk-x86_64-ahci.img $DISKDIR/disk-x86_64-ahci2.img" \
		"$REPO/scripts/make-disk-x86_64.sh" >&2 || no_disks
else
	"$REPO/scripts/make-disk-x86_64.sh" >&2 || no_disks
fi

# 🔴 `bootindex' on both, because with two disks the boot device stops being
# obvious and starts being whatever SeaBIOS enumerates first.  Only one of
# them has GRUB in its MBR, and which one boots is not a thing to leave to
# enumeration order.
#
# The disks with the file systems are on ich9-ahci, the same controller i386 has
# used since #224, and it is here for #432: QEMU refuses `iommu_platform=on' on a
# virtio device with the legacy interface beside the modern one, as the boot disk
# is, so that one's DMA goes round the IOMMU.  AHCI is an ordinary bus master with
# nothing to negotiate.
#
# The disk on port 1 has the partition disk2, which ext_server mounts at
# /mnt/disk2 -- the disk xfile_test writes and the host reads back after the run
# (#498).  Named once, because the check below has to open the same file qemu was
# given.
#
# #921: and on port 2 an empty CD drive, an ATAPI device as lapsus's Marvell
# had one on port 7, which the AHCI module took for a disk.  It is not one, and
# two checks say so: the board check below counts ide-hd only, so it requires
# exactly two disks of this controller, and a must_report pair requires the
# module's own line about port 2.
AHCI_DISK2=${AHCI_DISK2:-$DISKDIR/disk-x86_64-ahci2.img}
DISK_ARGS="-drive file=$DISKDIR/disk-x86_64.img,if=none,id=urosdisk,format=raw
	-device virtio-blk-pci,drive=urosdisk,bootindex=0
	-device ich9-ahci,id=ahci0
	-drive file=$DISKDIR/disk-x86_64-ahci.img,if=none,id=ahcidisk0,format=raw
	-device ide-hd,drive=ahcidisk0,bus=ahci0.0,bootindex=1
	-drive file=$AHCI_DISK2,if=none,id=ahcidisk1,format=raw
	-device ide-hd,drive=ahcidisk1,bus=ahci0.1,bootindex=2
	-device ide-cd,bus=ahci0.2"

# #914: --probe-disks.  Empty every run, so that nothing read back is what another
# run had written there.
PROBE_ARGS=""
if [ -n "${PROBE_DISKS:-}" ]; then
	rm -f "$DISKDIR/probe-fast.img" "$DISKDIR/probe-slow.img" \
		"$DISKDIR/probe-vfast.img" "$DISKDIR/probe-vslow.img"
	truncate -s 32M "$DISKDIR/probe-fast.img" "$DISKDIR/probe-vfast.img" &&
		truncate -s 4M "$DISKDIR/probe-slow.img" "$DISKDIR/probe-vslow.img" || {
		echo "run-x86_64.sh: the probe's disks could not be made in $DISKDIR (#914)" >&2
		exit 2
	}
	PROBE_ARGS="-device ich9-ahci,id=probe0
	-drive file=$DISKDIR/probe-fast.img,if=none,id=probefast,format=raw
	-device ide-hd,drive=probefast,bus=probe0.0,serial=UROS-PROBE-FAST
	-drive file=$DISKDIR/probe-slow.img,if=none,id=probeslow,format=raw,throttling.iops-total=1
	-device ide-hd,drive=probeslow,bus=probe0.1,serial=UROS-PROBE-SLOW
	-drive file=$DISKDIR/probe-vfast.img,if=none,id=probevfast,format=raw
	-device virtio-blk-pci,drive=probevfast,disable-legacy=on,iommu_platform=on,serial=UROS-PROBE-FAST
	-drive file=$DISKDIR/probe-vslow.img,if=none,id=probevslow,format=raw,throttling.iops-total=1
	-device virtio-blk-pci,drive=probevslow,disable-legacy=on,indirect_desc=off,serial=UROS-PROBE-SLOW"
fi

# #965: --queue-disks.  Empty every run, for the same reason.
if [ -n "${QUEUE_DISKS:-}" ]; then
	printf '[inject-error]\nevent = "%s"\nerrno = "5"\nsector = "8192"\nonce = "off"\n\n' \
		read_aio write_aio > "$DISKDIR/queue-bad.conf" &&
	printf '[inject-error]\nevent = "flush_to_disk"\nerrno = "5"\nonce = "off"\n' \
		>> "$DISKDIR/queue-bad.conf" || exit 2
	n=0
	for bus in a v; do
		for kind in fast:32M slow:4M bad:8M; do
			img=$DISKDIR/queue-$bus${kind%:*}.img
			rm -f "$img" && truncate -s "${kind#*:}" "$img" || {
				echo "run-x86_64.sh: the queue's disks could not be made in $DISKDIR (#965)" >&2
				exit 2
			}
			id=queue$bus${kind%:*}
			serial=UROS-Q$(echo "$bus-${kind%:*}" | tr a-z A-Z)
			opts=
			case $kind in
			slow*)	opts=,throttling.iops-total=1 ;;
			bad*)	img=blkdebug:$DISKDIR/queue-bad.conf:$img ;;
			esac
			[ $n -eq 0 ] && PROBE_ARGS="$PROBE_ARGS
	-device ich9-ahci,id=queue0"
			PROBE_ARGS="$PROBE_ARGS
	-drive file=$img,if=none,id=$id,format=raw$opts"
			case $bus$kind in
			a*)	PROBE_ARGS="$PROBE_ARGS
	-device ide-hd,drive=$id,bus=queue0.$n,serial=$serial,rerror=report,werror=report" ;;
			vslow*)	PROBE_ARGS="$PROBE_ARGS
	-device virtio-blk-pci,drive=$id,disable-legacy=on,indirect_desc=off,serial=$serial" ;;
			v*)	PROBE_ARGS="$PROBE_ARGS
	-device virtio-blk-pci,drive=$id,disable-legacy=on,iommu_platform=on,serial=$serial,rerror=report,werror=report" ;;
			esac
			n=$((n + 1))
		done
	done
fi

# #967: --volume-disks.  Made again every run, for the test writes on them.
if [ -n "${VOLUME_DISKS:-}" ]; then
	python3 "$REPO/scripts/volume_disks.py" make "$DISKDIR" || {
		echo "run-x86_64.sh: the disks with partitions could not be made in $DISKDIR (#967)" >&2
		exit 2
	}
	PROBE_ARGS="$PROBE_ARGS
	-device ich9-ahci,id=volumes,addr=0x18"
	n=0
	for disk in a b c d e f; do
		case $disk in
		[abc])	dev=ide-hd,bus=volumes.$n ;;
		e)	dev=virtio-blk-pci,disable-legacy=on,iommu_platform=on,addr=0x1a ;;
		*)	dev=virtio-blk-pci,disable-legacy=on,iommu_platform=on ;;
		esac
		PROBE_ARGS="$PROBE_ARGS
	-drive file=$DISKDIR/vol-$disk.img,if=none,id=vol$disk,format=raw
	-device $dev,drive=vol$disk,serial=UROS-V$(echo $disk | tr a-z A-Z)"
		n=$((n + 1))
	done
fi

# #965: --queue-root.  Made from the images above every run, for this one writes on them.
XFILE_DISK=$AHCI_DISK2
if [ -n "${QUEUE_ROOT:-}" ]; then
	XFILE_DISK=$DISKDIR/queue-disk2.img
	QUEUE_DISKS_OF="root disk2 disk3 fourth"
	if [ "$QUEUE_ROOT" = large ]; then
		XFILE_DISK=$DISKDIR/queue-large.img
		QUEUE_DISKS_OF="root large"
	fi
	printf '[inject-error]\nevent = "flush_to_disk"\nerrno = "5"\nonce = "off"\n' \
		> "$DISKDIR/queue-unkept.conf" &&
	python3 "$REPO/scripts/disk_image.py" first-partition \
		"$DISKDIR/disk-x86_64-ahci.img" "$DISKDIR/queue-root.img" &&
	python3 "$REPO/scripts/disk_image.py" first-partition \
		"$AHCI_DISK2" "$DISKDIR/queue-disk3.img" &&
	python3 "$REPO/scripts/disk_image.py" in-a-gpt \
		"$DISKDIR/queue-disk3.img" "$DISKDIR/queue-disk2.img" uros queue2 &&
	case $QUEUE_ROOT in
	ahci)	python3 "$REPO/scripts/disk_image.py" in-a-gpt \
			"$DISKDIR/queue-disk3.img" "$DISKDIR/queue-fourth.img" uros fourth 20480 ;;
	large)	rm -f "$DISKDIR/queue-large.fs" && truncate -s 5G "$DISKDIR/queue-large.fs" &&
		mke2fs -q -F -t ext2 -b 4096 -N 4096 "$DISKDIR/queue-large.fs" &&
		python3 "$REPO/scripts/disk_image.py" in-a-gpt \
			"$DISKDIR/queue-large.fs" "$DISKDIR/queue-large.img" uros large &&
		rm -f "$DISKDIR/queue-large.fs" &&
		python3 "$REPO/scripts/past_4_gib.py" fill "$DISKDIR/queue-large.img" ;;
	*)	python3 "$REPO/scripts/disk_image.py" in-a-gpt \
			"$DISKDIR/queue-disk3.img" "$DISKDIR/queue-fourth.img" linux fourth ;;
	esac || {
		echo "run-x86_64.sh: the file systems' disks could not be made in $DISKDIR (#965)" >&2
		exit 2
	}
	PROBE_ARGS="$PROBE_ARGS
	-device ich9-ahci,id=queue1"
	n=0
	for disk in $QUEUE_DISKS_OF; do
		img=$DISKDIR/queue-$disk.img
		[ $disk = disk3 ] && img=blkdebug:$DISKDIR/queue-unkept.conf:$img
		case $QUEUE_ROOT$n in
		ahci0|large0|virtio[123])	dev=ide-hd,bus=queue1.$n ;;
		*)			dev=virtio-blk-pci,disable-legacy=on,iommu_platform=on ;;
		esac
		PROBE_ARGS="$PROBE_ARGS
	-drive file=$img,if=none,id=queue$disk,format=raw
	-device $dev,drive=queue$disk,serial=UROS-$(echo $disk | tr a-z A-Z),rerror=report,werror=report"
		n=$((n + 1))
	done
fi

HIGH_BAR_ARGS=""
if [ "$HIGH_BAR" = 1 ]; then
	python3 -I "$REPO/scripts/high-bar-image.py" "$DISKDIR/high-bar.img" || {
		echo "run-x86_64.sh: the memory of --high-bar's card could not be made in $DISKDIR (#1125)" >&2
		exit 2
	}
	HIGH_BAR_ARGS="-object memory-backend-file,id=highbar0,size=2G,share=on,mem-path=$DISKDIR/high-bar.img"
	HIGH_BAR_ARGS="$HIGH_BAR_ARGS -device ivshmem-plain,memdev=highbar0"
fi

# 🔴 AND EACH OF THEM MUST ATTACH, which nothing asked (#591): eight boots that
# lost the AHCI controller were passed.  What this command line puts on the
# board goes into the run's conditions, read off the arguments qemu is given
# -- the caller's too -- and the verdict requires each controller attached with
# its disks once what drives them has started; scripts/disks-attached.sh says
# why the requirement is not read off the boot.
# shellcheck disable=SC2086
DISKS_ON_BOARD=$(uros_board_disks $DISK_ARGS $PROBE_ARGS "$@")
# #1125: and the file systems on them, which its read-back must find.  Before
# the boot, which writes on some.
# shellcheck disable=SC2086
EXT2_ON_BOARD=$(uros_board_ext2 "$REPO/scripts" $DISK_ARGS $PROBE_ARGS "$@")

# A name that two partitions have is the first's whose driver starts, and where they
# are two drivers' the one that is mounted changes from a boot to the next: entry 88's
# second disk was called disk2, as the AHCI controller's, and lost to it in two boots
# of two on victus.  The disks of volume_test have two such on purpose (#967, #968).
if [ -z "${VOLUME_DISKS:-}" ]; then
	# shellcheck disable=SC2046,SC2086
	TWICE=$(python3 "$REPO/scripts/disk_image.py" names-twice \
		$(uros_board_images $DISK_ARGS $PROBE_ARGS "$@")) || exit 2
	[ -z "$TWICE" ] || {
		echo "run-x86_64.sh: two partitions of the board's disks have one name," \
		     "and whose it is would change from boot to boot: $TWICE" >&2
		exit 2
	}
fi

# The tree again, the image made (#587).
TREE_AT_IMAGE=$(uros_tree_look)

# 🔴 QEMU'S OWN STDERR APART FROM THE GUEST'S SERIAL OUTPUT (#613).  One file
# for both had two writers that know nothing of each other's lines: the intel
# IOMMU model warns on every DMA fault, and under KVM one of its warnings
# landed inside dma_reclaim_test's last line -- "dma" ... "_r" ... "eclaim: 8
# of 8 arms passed" -- so the harness, which matches whole lines, waited out
# its budget for a line that was there and called a finished run silent.
# Kept in a file of its own while the guest runs, and put after the guest's
# output, under a header of its own, once qemu has exited.
QERR="$LOG.qemu-stderr"
: > "$QERR"
# #290: the host's clock as the boot begins, the images made; ext2-times-check.py
# sets what the boot wrote in a superblock against it.
QEMU_STARTED_EPOCH=$(date +%s)
# #1040: the board's PCI functions, asked of qemu's own monitor once it listens
# and written into the run's conditions, "BB:DD.F VVVV:DDDD" each, bus, device
# and function in decimal as `info pci' says them: scripts/pci-listed.sh holds
# the HAL's lists to them, the requirement the board's, as #591's is.  The
# socket is in /tmp, a socket's path having 108 bytes, and goes with the run
# (give_back).
QMP_SOCK=/tmp/uros-x86_64-$$.qmp
rm -f "$QMP_SOCK"
# #1122: and its processors, which scripts/cpus-online.sh holds the kernel's to.
qemu_monitor_there() {
	_qp_i=0
	while [ ! -S "$QMP_SOCK" ] && [ "$_qp_i" -lt 100 ]; do
		sleep 0.1
		_qp_i=$((_qp_i + 1))
	done
	[ -S "$QMP_SOCK" ]
}
qemu_processors() {
	if ! _qp_out=$(python3 -I "$REPO/scripts/qmp-hmp.py" "$QMP_SOCK" 'info cpus' 2>&1); then
		echo "not asked: qmp-hmp.py said $(printf '%s\n' "$_qp_out" | tail -1)"
		return
	fi
	_qp_n=$(printf '%s\n' "$_qp_out" | grep -c 'CPU #[0-9]')
	if [ "$_qp_n" = 0 ]; then
		echo "not asked: qemu's \`info cpus' named no processor"
		return
	fi
	echo "$_qp_n, from qemu's monitor (#1122)"
}
qemu_pci_functions() {
	if ! _qp_out=$(python3 -I "$REPO/scripts/qmp-hmp.py" "$QMP_SOCK" 'info pci' 2>&1); then
		echo "not asked: qmp-hmp.py said $(printf '%s\n' "$_qp_out" | tail -1)"
		return
	fi
	# #610: behind a bridge a function's bus is the number the firmware gives
	# it, and this comes as qemu starts: before the numbering qemu leaves
	# those functions out, and during it it puts them on bus 255.  So a board
	# with a bridge is asked again once the kernel has spoken, the firmware
	# being done by then and this kernel numbering no bus.
	case $_qp_out in
	*'PCI bridge:'*)
		_qp_i=0
		while ! grep -a -q '^UrMach x86-64: ' "$LOG" \
		      && [ "$_qp_i" -lt 600 ] && kill -0 "$QPID" 2>/dev/null; do
			sleep 0.1
			_qp_i=$((_qp_i + 1))
		done
		if ! grep -a -q '^UrMach x86-64: ' "$LOG"; then
			echo "not asked: the board has a bridge, and the kernel had not spoken $((_qp_i / 10)) s after qemu started, so what is behind it may not be numbered"
			return
		fi
		if ! _qp_out=$(python3 -I "$REPO/scripts/qmp-hmp.py" "$QMP_SOCK" 'info pci' 2>&1); then
			echo "not asked: qmp-hmp.py said $(printf '%s\n' "$_qp_out" | tail -1)"
			return
		fi ;;
	esac
	_qp_list=$(printf '%s\n' "$_qp_out" | awk '
		/^ *Bus +[0-9]+, device +[0-9]+, function +[0-9]+:/ {
			gsub(/[,:]/, ""); b = $2; d = $4; f = $6; want = 1; next
		}
		want && match($0, /PCI device [0-9a-f]+:[0-9a-f]+/) {
			printf "%02d:%02d.%d %s\n", b, d, f, substr($0, RSTART + 11, RLENGTH - 11)
			want = 0
		}')
	if [ -z "$_qp_list" ]; then
		echo "not asked: qemu's \`info pci' named no function"
		return
	fi
	echo "$(printf '%s\n' "$_qp_list" | wc -l) functions, from qemu's monitor (#1040): $(printf '%s\n' "$_qp_list" | paste -sd, - | sed 's/,/, /g')"
}
# The processors first: the functions of a board with a bridge wait for the
# kernel to speak.
qemu_board() {
	if qemu_monitor_there; then
		qemu_processors > "$LOG.qemu-cpus"
		qemu_pci_functions > "$LOG.qemu-pci"
	else
		echo "not asked: qemu's monitor socket was not there 10 s after qemu started" |
			tee "$LOG.qemu-cpus" > "$LOG.qemu-pci"
	fi
}
# #1130: a run in a slot pins its qemu, every thread of it, to the slot's
# processors; taskset execs qemu, so the PID is qemu's as before.
PIN=""
[ -z "$SLOT" ] || PIN="taskset -c $SLOT_CORES"
# #1061: what a cut leaves beside the log is this run's: a walk or the local
# APICs of an earlier run under the same name would be read as this one's.
rm -f "$LOG.walk.txt" "$LOG.lapic.txt"
# shellcheck disable=SC2086
$PIN qemu-system-x86_64 $CPU_ARGS $MEM_ARGS $DISK_ARGS $PROBE_ARGS $IOMMU_ARGS $BOARD_ARGS $HPET_ARGS $EDU_ARGS $HIGH_BAR_ARGS $TESTDEV_ARGS $PROBE_NET_ARGS $SWITCH_ARGS $BRIDGE_ARGS $NIC_ARGS $KVM_ARGS $SOCKET1_ARGS "$@" \
	-qmp "unix:$QMP_SOCK,server=on,wait=off" \
	-nographic -serial mon:stdio -no-reboot > "$LOG" 2> "$QERR" &
QPID=$!
# Asked as a job and waited for, its line read back through a file, as the
# wait below asks its commands: a signal that came while bash waited for a
# $(...) would be dropped (#801).
QEMU_PCI=""
QEMU_CPUS=""
qemu_board &
wait $!
read -r QEMU_CPUS < "$LOG.qemu-cpus" || true
read -r QEMU_PCI < "$LOG.qemu-pci" || true
rm -f "$LOG.qemu-cpus" "$LOG.qemu-pci"

# Watch the log, not the clock.
#
# A grace second after the terminator, because the last lines of a panic or of
# a test verdict are still on their way out of the serial port when the line
# that matched arrives -- killing on the instant would truncate exactly the
# output somebody needs.
# ── The watchdog measures PROGRESS, not wall time (#425) ───────────────────
#
# 🔴 It measured seconds, and that made the verdict a function of the CPU
# governor.  The same kernel and the same images were reported FAILED at
# 1397 MHz and passed at 3988: the machine had gone onto battery between the
# two runs.  A verdict that changes with the clock rate is not a verdict, and
# #408 had already paid for this once -- fpu_stress announced its threads,
# ran out of watchdog before its answer, and was reported as PASSED.
#
# The question a watchdog should ask is not "have N seconds passed" but "is it
# still getting anywhere".  A slow machine makes progress slowly; a wedged one
# makes none.  So the deadline is pushed forward every time the log gains a
# line that MEANS something, and only a run that has gone quiet hits it.
#
# ⚠️ "Means something" has to exclude the idle chatter, or this never fires:
# quiet_census prints forever once the machine has nothing to do, so counting
# any output as progress would keep a wedged boot alive until the hard cap.
# What is excluded is named here rather than pattern-matched loosely -- an
# exclusion that grows silently is how a watchdog stops being one.
#
# #599: and the clock's own reports, which come from the tick whatever the
# rest of the machine is doing -- clock_event's two lines every minute (#593)
# and the TSC watchdog's every two (#594).  Counted as progress, they pushed
# the deadline on for as long as the tick ran: a machine stopped with its
# clock alive never went quiet, reached the hard cap, and was called a
# livelock (a stay-up boot ran its full ten times SECS, every time).
#
# #624: and, when the tick comes from the HPET, that backend's own two lines
# beside clock_event's, its window and each processor's re-arm (hpet_event.c,
# #593).  Missing here, they kept OMEGA's basso2-g12-e22-tcg4-2 going for
# 2 h 27 min after the machine had stopped in its third minute, until it was
# killed by hand: its last line that meant something is line 778 of 2604.
IDLE_CHATTER='quiet_census:\|^clock_event: window [0-9]* on \|^clock_event: cpu [0-9]* took [0-9]* ticks in window \|^clock_event: hpet: window [0-9]*, \|^clock_event: hpet: cpu [0-9]* re-armed \|^UrMach x86-64: the TSC watchdog, [0-9]* windows: '

# The hard cap, which is still wall time and still needed: a livelock that
# keeps printing meaningful lines forever is progress by this measure and has
# to end somehow.  Ten times the asked-for seconds, so it is never the thing
# that decides an ordinary run.
#
# ⚠️ Named, because the verdict below quotes it.  Written as a literal in both
# places, the two drift and the message states a multiplier the code does not
# use -- which is exactly what the ablation that proved the livelock arm
# printed: "the hard cap (5s x 10)" while the multiplier under test was 1.
HARD_MULTIPLIER=10
HARD_DEADLINE=$(( $(date +%s) + SECS * HARD_MULTIPLIER ))
DEADLINE=$(( $(date +%s) + SECS ))
RUN_STARTED=$(date +%s)

# How many meaningful lines the log holds.
#
# 🔴 `|| true', never `|| echo 0'.  grep -c EXITS 1 when the count is zero and
# PRINTS the zero anyway, so the fallback appended a SECOND number and the
# variable became "0\n0".  Here that happened on every boot -- the log is empty
# until qemu writes its first line -- and it poisoned LAST_PROGRESS for the
# whole run: every `-gt' below then failed with "integer expected", the
# deadline was never pushed forward, and the watchdog silently degraded back to
# the fixed number of seconds it exists to replace.
#
# ⚠️ It said so, ~35 times a run, in every log since this watchdog was written,
# and nobody read it.  A guard that is always broken is worse than no guard,
# because the runs that do not need it still pass and hide that it is gone.
# 🔴 THE WAIT EXPANDS NO $(...) AND RUNS NOTHING IN THE FOREGROUND (#801).
#
# A SIGINT sent to this script alone -- harness-lifecycle-check.sh's signals
# check, a kill from another terminal -- is dropped by bash if it arrives while
# bash waits for the child of a $(...): the handler it sets for that wait only
# notes the signal, and only the end of a job reads the note, which such a
# child is not (bash 5.3.20, jobs.c's wait_sigint_handler() and waitchld();
# on bug-bash since June 2015, and kept).  date(1) closes its output before it
# exits, so each $(date +%s) of this loop held the door open for a fraction of
# a millisecond: 1 run in 100 went on to its end with the signal sent, the
# trap never run (~/uros-tests/801).  A command in the foreground has a
# narrower window of its own, just after it is reaped.  So in the wait each
# command runs as a job and is waited for with `wait', which a trapped signal
# ends at once, running the trap; a line of output comes back through a file,
# read by the `read' builtin.  Before qemu starts and after it ends the script
# still expands $(...), and a signal sent alone in those seconds can still be
# lost: the run then ends as it would have, its lock given back.
WAITED_LINE="$LOG.waited"
waited() {
	"$@" &
	wait $!
}
waited_line() {
	_waited_var=$1
	shift
	"$@" > "$WAITED_LINE" &
	wait $!
	read -r "$_waited_var" < "$WAITED_LINE" || true
}
progress_count() {
	_n=$(grep -avc "$IDLE_CHATTER" "$LOG" 2>/dev/null || true)
	[ -n "$_n" ] || _n=0
	echo "$_n"
}
LAST_PROGRESS=$(progress_count)
CUT_SHORT=0
RUN_END=""	# #1117: how the run ended, which its conditions block says
# 🔴 WHICH of the two budgets ran out, kept rather than thrown away (#544).
#
# The watchdog above already answers two different questions -- "has it gone
# quiet" (DEADLINE, pushed forward by progress) and "is it printing for ever"
# (HARD_DEADLINE, wall time) -- and the verdict printed ONE sentence for both,
# quoting ${SECS}s even in the hard-cap case where ten times that had passed.
# The measurement existed and was discarded at the moment of printing, which is
# the same defect the i386 smoke had one layer up: a reader could not tell
# "the machine stopped" from "the machine was still working".
CUT_REASON=

# ── Every test that STARTED must have reported (#425) ──────────────────────
#
# 🔑 A single end marker cannot be right here, and two days were spent picking
# better ones before that became clear.  The bundle starts its tasks in order
# and they run CONCURRENTLY: which one prints its last line first is a
# property of the run, not of the configuration.  `fault_test' was chosen
# because it finished last in one log; adding pthread_test in front made
# cow_test finish last; making cow_test the marker then cut off act_test,
# which was still going.  An interleaving is not an order, and no amount of
# choosing better markers fixes a question asked of the wrong thing.
#
# So do not choose.  A run is over when everything that announced itself has
# also concluded -- which is the same set must_report judges afterwards, asked
# a few seconds earlier so the machine is not killed mid-sentence.
#
# #757: asked of the log with its cut lines rejoined, as verdict() asks it: a
# closing line another writer cut is still a closing line, and waiting for it
# whole would hold the run to its budget for a line that already arrived.
all_reported() {
	# $1 the "started" pattern · $2 the "finished" pattern, in pairs
	awk -f "$REPO/scripts/rejoin-lines.awk" "$LOG" > "$LOG.live-joined"
	while [ $# -ge 2 ]; do
		if grep -aq "$1" "$LOG.live-joined" &&
		   ! grep -aq "$2" "$LOG.live-joined"; then
			return 1
		fi
		shift 2
	done
	return 0
}

# The same pairs, said instead of tested: which test started and never printed
# its closing line.  #578: a boot whose `cap_test: ALL TESTS PASSED' arrived in
# two pieces waited 150 s for it and was then called "nothing arrived".
missing_reports() {
	awk -f "$REPO/scripts/rejoin-lines.awk" "$LOG" > "$LOG.live-joined"
	while [ $# -ge 2 ]; do
		if grep -aq "$1" "$LOG.live-joined" &&
		   ! grep -aq "$2" "$LOG.live-joined"; then
			echo "          still waiting for: $2"
		fi
		shift 2
	done
}

# #1117: and the pairs asked of each instance apart, four words a pair --
# MODE KEY START END, as keyed_unended reads them -- for the two askers above
# in their keyed forms.  The chora pairs left expected_reports for this list:
# there one chora's end let the run end while another chora was still
# attaching, and edu_probe's pair was written for that (#977).
expected_keyed() {
	"$@" \
		count '@\([0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]\): ' '@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]: claimed ' '@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]: \(.* drives the device\|.* did not take the device\|.*, the module it was given, did not load\)' \
		count '@\([0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]\): ' 'edu_probe@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]: claimed ' 'edu_probe@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\.[0-7]: \(edu_probe drives the device\|.* did not take the device\|.* did not load\)'
}
all_keyed_reported() {
	awk -f "$REPO/scripts/rejoin-lines.awk" "$LOG" > "$LOG.live-joined"
	while [ $# -ge 4 ]; do
		[ -z "$(keyed_unended "$1" "$2" "$3" "$4" "$LOG.live-joined")" ] || return 1
		shift 4
	done
	return 0
}
# 🔑 #1117: AN END LINE ANOTHER WRITER CUT IS AN END LINE (#757).
#
# The loop read the run's ends -- its end line, a panic, a restart, a stay --
# on the log as written, and the pairs on it rejoined: an end line another
# writer had cut in two, " <-cut [W]" and then "[W]-> ", was never seen there,
# and the run waited out its quiet budget and was said cut short, where the
# verdict, which reads the log rejoined, would have found the line.  Asked here
# of the log as written and, failing that, of its cut lines rejoined: only
# they can hold a line the first grep missed -- a line with no mark is the
# same in both -- and there are a handful where there are any, so the loop
# does not rejoin the whole log five times a second beside the guest.
live_seen() {	# ERE: whether the log, as the verdict reads it, has a line of it
	grep -aqE "$1" "$LOG" && return 0
	grep -aE ' <-cut \[|^\[(t:[0-9a-f]+|cpu[0-9]+:irq|raw)\]-> ' "$LOG" |
		awk -f "$REPO/scripts/rejoin-lines.awk" | grep -aqE "$1"
}

missing_keyed_reports() {
	awk -f "$REPO/scripts/rejoin-lines.awk" "$LOG" > "$LOG.live-joined"
	while [ $# -ge 4 ]; do
		keyed_unended "$1" "$2" "$3" "$4" "$LOG.live-joined" |
		while IFS= read -r _u; do
			printf '          still waiting for: %s, of %s\n' "$4" "$_u"
		done
		shift 4
	done
}

# 🔑 ONE list of the tests this loop waits for, handed to whichever of the two
# above asks.  It was written inline in the loop's condition, and a second copy
# for the verdict would have been two halves free to disagree -- the note in
# the loop already records one such pair going out of step.
#
# #1061: and callout_test, the kernel's, whose [8] sleeps on the boot
# processor's timer made to lose its interrupt: with nothing to find the loss
# the sleep never ends, the log stops, and the watchdog's list named only the
# user tests still going -- must_report, which names callout_test, is asked
# after the run and never after the watchdog.  And idle_tick_test (#1026),
# whose [grace] ends only when its callback has run.
expected_reports() {
	"$@" \
		'bootstrap: /mach_servers/[a-z_0-9]* is not in the bundle' 'bootstrap: /mach_servers/[a-z_0-9]* is read from "/"' \
		'callout_test: starting' 'callout_test: [0-9]* of [0-9]* arms passed' \
		'idle_tick_test: starting' 'idle_tick_test: [0-9]* of [0-9]* arms passed' \
		'idle_print_test: starting' 'idle_print_test: [0-9]* of [0-9]* arms passed' \
		'cpm_test: starting' 'cpm_test: [0-9]* of [0-9]* arms passed' \
		"$CENSUS_OPENS" "$CENSUS_SAID" \
		'halting the machine' 'console: over this boot the ring was handed over' \
		'netname_test: started' 'netname_test: [0-9]* of [0-9]* arms passed' \
		'boot_ports_test: asking bootstrap (none)' 'boot_ports_test: [0-9]* of [0-9]* arms passed (none)' \
		'boot_ports_test: asking bootstrap (device)' 'boot_ports_test: [0-9]* of [0-9]* arms passed (device)' \
		'boot_ports_test: asking bootstrap (both)' 'boot_ports_test: [0-9]* of [0-9]* arms passed (both)' \
		'pthread_test: starting' 'pthread_test: \(ALL [0-9]* TESTS PASSED\|SOME TESTS FAILED\)' \
		'fault_test: started'   'fault_test: [0-9]* of [0-9]* arms passed' \
		'fperr_test: x87 arm starting' 'fperr_test: x87 arm \(PASS\|NOT ASKED\|FAIL\)' \
		'fperr_test: SIMD arm starting' 'fperr_test: SIMD arm \(PASS\|NOT ASKED\|FAIL\)' \
		'disk_test: started'    'disk_test: [0-9]* disk(s) of [0-9]* controller(s): [0-9]* of [0-9]* arms passed' \
		'bootstrap: loading .*/hello_world' "bootstrap: '.*/hello_world' task terminated" \
		'act_test: started'     'act_test: [0-9]* of [0-9]* arms passed' \
		'msg_server_test: started' 'msg_server_test: [0-9]* of [0-9]* arms passed' \
		'cap_test: starting'    'cap_test: \(ALL TESTS PASSED\|SOME TESTS FAILED\)' \
		'dl_test: starting'     'dl_test: [0-9]* of [0-9]* arms passed' \
		'dma_reclaim: started'  'dma_reclaim: [0-9]* of [0-9]* arms passed' \
		'hal_bar: started'      'hal_bar: [0-9]* of [0-9]* arms passed' \
		'pci_function_test: started' 'pci_function_test: [0-9]* of [0-9]* arms passed' \
		'pci_group_test: started' 'pci_group_test: [0-9]* of [0-9]* arms passed' \
		'fb_test: started' 'fb_test: [0-9]* of [0-9]* arms passed' \
		'dma_stop_test: started' 'dma_stop_test: [0-9]* of [0-9]* arms passed' \
		'flipc_test: started'   'flipc_test: [0-9]* of [0-9]* arms passed' \
		'blkq_test: started'    'blkq_test: [0-9]* of [0-9]* arms passed' \
		'volume_test: started'  'volume_test: [0-9]* of [0-9]* arms passed' \
		'driver_killed_test: started' 'driver_killed_test: [0-9]* of [0-9]* arms passed' \
		'bootstrap: loading .*/flipc_bench' 'flipc_bench: [0-9]* of [0-9]* ways with the data that was written' \
		'driver_port_test: started' 'driver_port_test: [0-9]* of [0-9]* arms passed' \
		'driver_port_test: child: started' 'driver_port_test: child: [0-9]* of [0-9]* arms passed' \
		'io_claim_race: started' 'io_claim_race: [0-9]* of [0-9]* arms passed' \
		'irq_claim_test: line arms: started' 'irq_claim_test: [0-9]* of [0-9]* line arms passed' \
		'irq_claim_test: message-signalled arms: started' 'irq_claim_test: [0-9]* of [0-9]* message-signalled, mapping, operation, revocation and deadline arms passed' \
		'cow_test: started'     'cow_test: [0-9]* of [0-9]* arms passed' \
		'musl_test: started'    'musl_test: [0-9]* of [0-9]* arms passed' \
		'time_test: started'    'time_test: [0-9]* of [0-9]* arms passed' \
		'fork_cap_test: started' 'fork_cap_test: [0-9]* of [0-9]* arms passed' \
		'=== sig_test ('        '\(=== sig_test: [0-9]* PASS, [0-9]* FAIL ===\|sig_test: proc_server never appeared -- WRONG\)' \
		'=== ext2 filesystem server' "ext2: ready, entering message loop\\|ext_server' task terminated" \
		'xfile_read: started'   'xfile_read: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)' \
		'xfile_write: started'  'xfile_write: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)' \
		'xfile_large: started'  'xfile_large: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)' \
		'xfile_unkept: started' 'xfile_unkept: \([0-9]* of [0-9]* arms passed\|NOT ASKED\)' \
		'chora_test: started'   'chora_test: [0-9]* of [0-9]* arms passed' \
		'bootfb_test: started'  'bootfb_test: [0-9]* of [0-9]* arms passed' \
		'display_test: started' 'display_test: [0-9]* of [0-9]* arms passed' \
		'gpu_test: started'     'gpu_test: [0-9]* of [0-9]* arms passed' \
		'=== gpu_server (skeleton' 'gpu_server: \(display: \(.*'"'"'s session, \|no session on \|.* answers .*: not drawn on\|cap_server issued no capability\|the HAL names no display device\)\|the HAL named no display device\|the HAL'"'"'s check-in could not be waited for\)' \
		'modload_test: started' 'modload_test: [0-9]* of [0-9]* arms passed' \
		'mount_test: started'   'mount_test: [0-9]* of [0-9]* arms passed' \
		'mount_test (die): started' 'mount_test (die): dying' \
		'notify_forge_test: started' 'notify_forge_test: [0-9]* of [0-9]* arms passed' \
		'taskpanic_load: started' 'taskpanic_load: .*no load' \
		'char_test: started'    'char_test: [0-9]* of [0-9]* arms passed' \
		'=== OSFMK IPC Performance Benchmark ===' '=== Benchmark complete ==='
}

# #579: the clock the run gets, asked once a second of the cores qemu's
# threads are running on -- see uros_clock_now for why those and not effective=.
# Every second leaves a word, its MHz or "-", so the log says which seconds
# answered.  The first is asked a full second after the fork: a qemu that
# refuses its command line is gone by then and gets no clock "in run".
CLOCK_POLICY=$(uros_clock_policy_khz | tr '\n' ' ')
CLOCK_SECONDS=""
CLOCK_LAST=$(( $(date +%s) + 1 ))
while kill -0 "$QPID" 2>/dev/null; do
	waited_line NOW date +%s	# one reading a pass, for every test below
	if [ -n "$CLOCK_POLICY" ] && [ "$NOW" -gt "$CLOCK_LAST" ]; then
		CLOCK_LAST=$NOW
		waited_line CLOCK_NOW uros_clock_now "$QPID" "$CLOCK_POLICY"
		CLOCK_SECONDS="$CLOCK_SECONDS ${CLOCK_NOW:--}"
	fi
	# ⚠️ Same patterns as must_report above, and the counts are out of these
	# for the same reason -- see the note there.  🔥 That they are written
	# TWICE in this file is its own hazard: the first copy was corrected for
	# act_test's fifth arm and this one would have gone on waiting.
	# 🔴 A PANIC ENDS THE RUN, whatever tests it cut short (#624).  The test
	# that was running when the machine died will never print its last line,
	# and waiting for it -- all_reported -- held every panicking run for its
	# whole quiet budget, twenty minutes under TCG, after the machine had
	# stopped.  The wait below still lets the backtraces finish.
	if ! waited live_seen "$RESTART_RE" &&
	   { waited live_seen "$PANIC_RE" \
	     || { waited live_seen "$RUN_DONE_RE" &&
		  waited expected_reports all_reported &&
		  waited expected_keyed all_keyed_reported; }; }; then
		# #599: a panic is not over at its first line.  The console's
		# final copy and every processor's backtrace come after it, at
		# the wire's pace -- four processors' worth is seconds of bytes
		# on real hardware -- and the second ended one second after the
		# line, whatever was still coming.  So a run that ends in a panic
		# waits until its log has stopped growing for three seconds,
		# within a minute; every other end is as it was.
		#
		# 🔴 #676: AND A PANIC SEEN BEFORE ITS RESTART LINE IS NOT THE END.
		# With -b the kernel says `panic: -b: restarting the machine' after
		# the backtrace, so a poll can find the panic with the restart line
		# not yet written.  This wait ended at three still seconds and
		# never looked again, and the kernel's five seconds before its reset
		# are still: on GitHub's slower runners entry 44 was cut there, in
		# one or two boots a campaign, the zone's check and the reset never
		# reached.  The wait now watches for the restart line too, and a
		# boot that says it restarts goes back to waiting for qemu to leave,
		# within the quiet budget and the wall cap like any other.
		if waited live_seen "$PANIC_RE"; then
			_PANIC_SIZE=-1
			_PANIC_STILL=0
			_PANIC_WAITED=0
			while [ "$_PANIC_STILL" -lt 3 ] && [ "$_PANIC_WAITED" -lt 60 ] &&
			      kill -0 "$QPID" 2>/dev/null; do
				waited live_seen "$RESTART_RE" && break
				waited_line _PANIC_NOW stat -c %s "$LOG"
				if [ "$_PANIC_NOW" = "$_PANIC_SIZE" ]; then
					_PANIC_STILL=$((_PANIC_STILL + 1))
				else
					_PANIC_STILL=0
					_PANIC_SIZE=$_PANIC_NOW
				fi
				waited sleep 1
				_PANIC_WAITED=$((_PANIC_WAITED + 1))
			done
			waited live_seen "$RESTART_RE" && continue
			RUN_END="its death (PANIC_RE)"
		else
			waited sleep 1
			RUN_END="its end line"
		fi
		break
	fi
	waited_line NOW_PROGRESS progress_count
	if [ "$NOW_PROGRESS" -gt "$LAST_PROGRESS" ]; then
		LAST_PROGRESS=$NOW_PROGRESS
		DEADLINE=$(( NOW + SECS ))
	fi
	# ⚠️ The quiet budget is tested FIRST, and that order is the answer when
	# both have run out: a run that went quiet and then sat there until the
	# wall cap is a run that went quiet.
	if [ "$NOW" -ge "$DEADLINE" ]; then
		CUT_SHORT=1
		CUT_REASON=quiet
		break
	fi
	if [ "$NOW" -ge "$HARD_DEADLINE" ]; then
		CUT_SHORT=1
		CUT_REASON=livelock
		break
	fi
	waited sleep 0.2
done
rm -f "$WAITED_LINE"

# 🔴 HOW THE RUN ENDED, SAID IN ITS CONDITIONS (#1117).
#
# The loop above ends four ways: at the run's end line or a panic, at one of
# its two budgets, and when qemu leaves.  Only the budgets left a mark,
# CUT_SHORT, and only in this shell: the verdict, which reads the log and
# nothing else, never asked whether the run had reached its end.  A qemu that
# leaves on its own -- killed for memory, aborting, a triple fault under
# -no-reboot -- ended the loop with CUT_SHORT at 0, and with no pair open at
# that moment the log passed; and --judge of a log cut short passed whenever
# no pair was open where it stopped: a boot of entry 73 cut off before its
# test had started read "passed: reached the end, nothing unexplained".  So
# the way it ended goes into the conditions block, which the verdict reads.
# qemu leaving is the end of a boot that restarts itself (RESTART_RE), and of
# a death or an end line it left right after; any other is a run that never
# reached its end.  The quiet budget is the end of a boot that said it stays up
# (STAY_RE), and of no other.  ⚠️ No word of the field may be one a reader of the log
# greps for: both-accelerators.sh lines up every line that says panic, so a
# death is named by its pattern (run-conditions.sh says why).
if [ -z "$RUN_END" ]; then
	if [ "$CUT_SHORT" = 1 ]; then
		if [ "$CUT_REASON" = livelock ]; then
			RUN_END="cut short: still producing output at the hard cap"
		elif ! live_seen "$RESTART_RE" && live_seen "$STAY_RE"; then
			# Not cut short: this is where such a boot ends, so no
			# stall is walked and the verdict below is the one asked.
			RUN_END="its stay (-S), then nothing for ${SECS}s"
			CUT_SHORT=0
		else
			RUN_END="cut short: nothing arrived for ${SECS}s"
		fi
	elif live_seen "$RESTART_RE"; then
		RUN_END="its restart"
	elif live_seen "$PANIC_RE"; then
		RUN_END="its death (PANIC_RE)"
	elif live_seen "$RUN_DONE_RE" && expected_reports all_reported &&
	     expected_keyed all_keyed_reported; then
		RUN_END="its end line"
	else
		RUN_END="qemu left on its own, before its end line"
	fi
fi

# #1061: and each processor's local APIC as qemu holds it, asked of qemu's
# monitor before the walk attaches and stops the machine: the timer's LVT and
# count, and the vectors in its IRR and ISR.  In #1061's boot the master's tick
# stopped 14 s in, and nothing said whether its timer was armed, a vector was
# held in service, or the interrupt was never delivered.  Every processor
# `info cpus' names, by its index, whatever its APIC id.  And the run's seconds
# at this moment, which the verdict sets beside the walk's sched_tick.
CUT_SECONDS=""
if [ "$CUT_SHORT" = 1 ]; then
	CUT_SECONDS=$(( $(date +%s) - RUN_STARTED ))
	_lapic_cpus=$(timeout 20 python3 -I "$REPO/scripts/qmp-hmp.py" "$QMP_SOCK" 'info cpus' 2>/dev/null |
		sed -n 's/^[* ] *CPU #\([0-9][0-9]*\):.*/\1/p')
	_lapic_asks=()
	for _c in $_lapic_cpus; do
		_lapic_asks+=("@$_c info lapic")
	done
	if [ ${#_lapic_asks[@]} -gt 0 ]; then
		timeout 60 python3 -I "$REPO/scripts/qmp-hmp.py" "$QMP_SOCK" "${_lapic_asks[@]}" \
			> "$LOG.lapic.txt" 2>&1 || true
	else
		echo "not asked: qemu's monitor named no processor" > "$LOG.lapic.txt"
	fi
fi

# 🔴 A run cut short with the gdb stub on is walked before it is killed (#526).
#
# The kill below throws away the one thing a stall leaves: the machine in the
# state it stopped in.  A run started with -s and then killed anyway is a
# capture asked for and thrown away -- which is how #526's first A/B lost its
# chance, and why the user had to ask why the stub was not on from the start.
# So with the stub on qemu's command line, the threads are walked first, into
# a file beside the log, and the kill comes after.
if [ "$CUT_SHORT" = 1 ] && printf '%s\n' "$@" | grep -qx -- '-s'; then
	timeout 180 gdb -batch -x "$REPO/scripts/x86_64-walk-threads.py" \
		"$BUILD/export/uros/boot/mach_kernel" > "$LOG.walk.txt" 2>&1
	echo "  cut short with the stub on: the threads were walked before the kill, $LOG.walk.txt"
fi

qemu_end "$QPID"
QEMU_ENDED_EPOCH=$(date +%s)	# #290: and as it has ended
QEMU_REAPED=1		# its PID is the system's again: the trap leaves it alone

# 🔴 What is appended below starts on a line of its own.  The readers of the
# log -- double-panic-check.sh, fbcons-no-glyph.py -- take a line that begins
# with qemu's header or "=== run conditions" for the end of the guest's output,
# and a guest whose last line had no newline, cut off by the kill, glued the
# header to it: the readers went on into the harness's own lines, "⚠️ THE CLOCK
# MOVED" among them (#661's review).
# Counted with wc -l, which a NUL as the last byte cannot hide the way it
# vanishes from a command substitution (#661's review, two rounds).
[ -s "$LOG" ] && [ "$(tail -c 1 "$LOG" | wc -l)" -eq 0 ] && printf '\n' >> "$LOG"

# qemu's own messages, after everything the guest said (#613).  The header is
# what the readers below and double-panic-check.sh take for the end of the
# guest's output.
if [ -s "$QERR" ]; then
	echo "$QEMU_STDERR_HEADER" >> "$LOG"
	cat "$QERR" >> "$LOG"
fi
rm -f "$QERR"

# ── The host reads what the boot wrote (#498) ─────────────────────────────
#
# 🔴 A GREEN xfile_write IS NOT A FILE ON THE DISK.  Its read-back goes through
# the server that wrote it, and on the first boot that got this far the
# server said the sync succeeded, gave back every byte -- and the disk held
# zeros: the data had gone into a cache with no write-back and been counted
# as written (#573).  Only a reader that shares no code with the writer can
# say that, and QEMU has exited, so the image is still.
#
# Appended to the LOG, like everything the verdict reads, so --judge on this
# log says what this run said.  Its failures are `WRONG' lines, which the
# unexplained scan already fails a run for; the pair below fails it for the
# check not having run at all.
XFILE_PATH=$(sed -n 's/^xfile_write: \[1\] wrote [0-9]* bytes to \([^ ]*\) in .*/\1/p' \
	"$LOG" | head -1)
if [ -n "$XFILE_PATH" ]; then
	case "$XFILE_PATH" in
	/mnt/disk2/*)
		# #725: first, for it puts back what said that there was no room.
		if [ "${QUEUE_ROOT:-}" = large ]; then
			python3 "$REPO/scripts/past_4_gib.py" check "$XFILE_DISK" \
				"${XFILE_PATH#/mnt/disk2}" 2>&1 | tee -a "$LOG" || true
		fi
		python3 "$REPO/scripts/xfile-verify.py" "$XFILE_DISK" \
			"${XFILE_PATH#/mnt/disk2}" --writer x86_64 2>&1 \
			| tee -a "$LOG" || true
		# #290: and the times the mount left in that disk's superblock.
		# --dirty: no boot here unmounts it, so it ends in use (#284).
		python3 "$REPO/scripts/ext2-times-check.py" "$XFILE_DISK" \
			"$QEMU_STARTED_EPOCH" "$QEMU_ENDED_EPOCH" --dirty 2>&1 \
			| tee -a "$LOG" || true
		;;
	*)
		echo "xfile-verify: WRONG — xfile_write wrote $XFILE_PATH, which" \
		     "is not on /mnt/disk2, the only disk this script can read" \
		     "back" | tee -a "$LOG"
		;;
	esac
fi

# #967: what volume_test was not to write is on its disks as it was, and what it says that it
# wrote is where the table has it.  By the same rule as the file above: only once it has said so,
# and its own word is not asked.
if [ -n "${VOLUME_DISKS:-}" ] && grep -aq '^volume_test: [0-9]* of [0-9]* arms passed' "$LOG"; then
	python3 "$REPO/scripts/volume_disks.py" check "$DISKDIR" 2>&1 | tee -a "$LOG" || true
fi

# #968: and what driver_killed_test said to be on the disk when its driver died is there.
KILLED_PAGES=$(sed -n 's/^driver_killed_test: \/mnt\/disk2\/killed.dat has \([0-9]*\) pages.*/\1/p' "$LOG" | tail -n 1)
if [ -n "$KILLED_PAGES" ]; then
	python3 "$REPO/scripts/driver-killed-check.py" "$AHCI_DISK2" /killed.dat "$KILLED_PAGES" 2>&1 \
		| tee -a "$LOG" || true
fi

# ⚠️ Appended, not prepended, and that is not a preference: the verdict tests
# `head -1 "$LOG"' for qemu's own refusal to start, so a header would answer
# that question with our own text and the refusal would stop being detectable.
UROS_HOST_AT_END=$(uros_host_state)
CLOCK_CEIL=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq \
	     2>/dev/null || echo "")
[ -n "$CLOCK_CEIL" ] && CLOCK_CEIL=$(( CLOCK_CEIL / 1000 ))
CLOCK_CPUFREQ=/sys/devices/system/cpu/cpu0/cpufreq
if [ -z "$CLOCK_POLICY" ]; then
	CLOCK_LINE="not measured: no cpufreq here, so a stale core's fallback is the TSC's nominal clock, which no file states"
else
	# shellcheck disable=SC2086
	CLOCK_LINE=$(uros_clock_run_line "$CLOCK_CEIL" $CLOCK_SECONDS)
	case "$CLOCK_LINE" in
	median*) CLOCK_LINE="$CLOCK_LINE$(uros_clock_fallback_note \
		"$(cat "$CLOCK_CPUFREQ/scaling_available_governors" 2>/dev/null)" \
		"$([ -r "$CLOCK_CPUFREQ/scaling_available_frequencies" ] && echo 1 || echo 0)")" ;;
	esac
fi
# Every other qemu alive when the run started or when it ended, one line each
# (#618): what this script used to kill by name, and what competed with it for
# the processors it measured on.  Ours is gone by now.
#
# 🔴 #960: one field of lines, which uros_conditions_block prints a line at a
# time -- not an array.  This script is #!/bin/sh, and on Ubuntu /bin/sh is
# dash: the array this block was built in was a syntax error there, which dash
# meets only when it gets this far, after the boot.  Every boot of the first
# campaign job to build on Ubuntu was judged "did not start" for it (dispatch
# 44683216164, "1891: Syntax error"), while Arch's /bin/sh, bash, took it.
OTHER_QEMU_AT_END=$(uros_other_qemus)
OTHER_QEMU=$(
	printf '%s\n' "$OTHER_QEMU_AT_START" | while IFS= read -r _q; do
		[ -n "$_q" ] || continue
		if printf '%s\n' "$OTHER_QEMU_AT_END" | grep -qxF -- "$_q"; then
			printf 'other qemu:   at the start and at the end, %s\n' "$_q"
		else
			printf 'other qemu:   at the start, %s\n' "$_q"
		fi
	done
	printf '%s\n' "$OTHER_QEMU_AT_END" | while IFS= read -r _q; do
		[ -n "$_q" ] || continue
		printf '%s\n' "$OTHER_QEMU_AT_START" | grep -qxF -- "$_q" ||
			printf 'other qemu:   at the end, %s\n' "$_q"
	done
)
[ -n "$OTHER_QEMU" ] ||
	OTHER_QEMU="other qemu:   none, at the start or at the end (#618)"
# The tree a third time, the run over (#587).
TREE_AT_END=$(uros_tree_look)
UROS_COND=$(uros_conditions_block "x86-64" "$ACCEL" \
	"tree:         $UROS_TREE_LINE" \
	"tree since:   $(uros_tree_since "$TREE_AT_IMAGE" "$TREE_AT_END")" \
	"build:        $BUILD" \
	"flavour:      $(uros_build_flavour "$BUILD")" \
	"${UROS_HARNESS_LINE:+harness:      $UROS_HARNESS_LINE -- the scripts that ran this, from another tree than its image}" \
	"${SLOT:+slot:         $SLOT, its qemu pinned to processors $SLOT_CORES, beside the runs of the other slots -- not a timing (#1130)}" \
	"clock in run: $CLOCK_LINE (cores running qemu's threads)" \
	"clock by sec:${CLOCK_SECONDS:- none} (MHz each second; - = no reading)" \
	"machine:      $MACHINE_SAID" \
	"iommu:        $IOMMU_NAME" \
	"cpu:          ${CPU_ARGS:-from the command line}${SOCKET1_ARGS:+, and $SOCKET1_ARGS (#663)}" \
	"processors:   ${QEMU_CPUS:-not asked: qemu was never started}" \
	"memory:       ${MEM_ARGS:-from the command line}" \
	"disks:        $DISKS_ON_BOARD" \
	"ext2:         $EXT2_ON_BOARD" \
	"pci:          ${QEMU_PCI:-not asked: qemu was never started}" \
	"entry:        ${UROS_X86_64_BOOT_ENTRY:-from grub.cfg default}" \
	"budget:       ${SECS}s" \
	"run end:      $RUN_END" \
	"command:      $0 $ORIG_ARGS" \
	"$OTHER_QEMU")
printf '%s\n' "$UROS_COND" | tee -a "$LOG"

# 🔥 A clock that moved during the run is a run nobody may compare with
# another, and #560 lost a campaign to exactly that before anyone looked.
# Judged from the run's own seconds (#579) -- see uros_clock_run_moved.
# shellcheck disable=SC2086
if uros_clock_run_moved $CLOCK_SECONDS; then
	echo "  ⚠️ THE CLOCK MOVED DURING THIS RUN — do not compare its timings" \
	     | tee -a "$LOG"
fi
# 🔥 And a tree that changed, said where the clock is (#587).
TREE_WARNINGS=$(uros_tree_warnings "$TREE_AT_IMAGE" "$TREE_AT_END")
[ -z "$TREE_WARNINGS" ] || printf '%s\n' "$TREE_WARNINGS" | tee -a "$LOG"

grep -a "UrMach\|fault\|error\|Error\|panic\|^  " "$LOG" || true

# Said here rather than left to the verdict, because it is a fact about the
# OBSERVATION and not about the kernel: nothing was judged, because nothing was
# watched to the end.
if [ "$CUT_SHORT" = 1 ]; then
	RUN_SECONDS=$(( $(date +%s) - RUN_STARTED ))
	echo
	echo "=== verdict ==="
	# 🔴 A CONTROLLER THAT NEVER ATTACHED IS THE FINDING, NOT THE SILENCE AFTER
	# IT (#591).  ext_server's first mount waits for the root with no timeout, so
	# a boot that lost the AHCI controller goes quiet instead of ending, and
	# this called it a wedge.  Named first, the cut after it as what came next
	# -- as --judge on this log names it, asking the controllers before the
	# tests' pairs.
	HEAD="FAILED:"
	DISKS_RC=0
	DISKS=$("$REPO/scripts/disks-attached.sh" "$LOG" 2>&1) || DISKS_RC=$?
	case $DISKS_RC in
	0)	;;
	1)	printf '%s\n' "$DISKS"
		HEAD="then:  " ;;
	*)	echo "  (the disk controllers could not be asked: disks-attached.sh, exit $DISKS_RC)" ;;
	esac
	if [ "$CUT_REASON" = livelock ]; then
		# The log kept gaining meaningful lines for ten times the asked-for
		# budget.  🔑 This is NOT "give it more seconds": it was given ten
		# times more and used them all.
		echo "  $HEAD STILL PRODUCING OUTPUT after ${RUN_SECONDS}s, which is the"
		echo "          hard cap (${SECS}s x ${HARD_MULTIPLIER}).  The kernel never reached an end"
		echo "          this script recognises, and it was not stuck -- it was"
		echo "          printing meaningful lines the whole time.  Giving it more"
		echo "          seconds is the wrong move: look for something that repeats"
		echo "          in the log."
	elif [ "$DISKS_RC" = 1 ]; then
		echo "  then:   NOTHING ARRIVED for ${SECS}s, after ${RUN_SECONDS}s of running."
		echo "          What reads a missing controller's disks waits for them:"
		echo "          ext_server's first mount waits for the root with no timeout."
	else
		echo "  FAILED: NOTHING ARRIVED for ${SECS}s, after ${RUN_SECONDS}s of running."
		echo "          The watchdog measures progress, not wall time, so this says"
		echo "          the log stopped gaining meaningful lines -- a slow machine"
		echo "          produces output slowly, this produced none.  If the machine"
		echo "          is simply slow (check the governor: this one drops to"
		echo "          1.4 GHz on battery) give it more seconds; if it is wedged,"
		echo "          that is the bug."
	fi
	# 🔴 #1061: WHETHER THE TIMEOUTS HAD STOPPED, SAID AND NOT LEFT IN A FILE.
	# sched_tick goes up once a second for as long as timeouts run, and in the
	# 50 walks of silences before #1061 it was within 30 s of the run's
	# length; in #1061's it was 14 after 620 s, the master's tick stopped,
	# and nothing said so but a number in the walk beside the log.  The
	# walk's clocks and qemu's local APICs are said here with it.  Without
	# the stub there is no walk, and only the APICs are said.
	if [ -s "$LOG.walk.txt" ]; then
		_st=$(sed -n 's/^=== active=.* sched_tick=\([0-9][0-9]*\).*/\1/p' "$LOG.walk.txt" | head -n 1)
		if [ -n "$_st" ] && [ -n "$CUT_SECONDS" ] && [ $((CUT_SECONDS - _st)) -gt 30 ]; then
			echo "  then:   THE TIMEOUTS STOPPED (#1061): sched_tick read $_st when the"
			echo "          run was cut, ${CUT_SECONDS}s in -- the timeouts stopped about ${_st}s"
			echo "          in, $((CUT_SECONDS - _st))s before the cut."
		elif [ -n "$_st" ] && [ -n "$CUT_SECONDS" ]; then
			echo "          sched_tick read $_st when the run was cut, ${CUT_SECONDS}s in:"
			echo "          the timeouts were running (#1061)."
		fi
		_clocks=$(sed -n 's/^=== clocks: //p' "$LOG.walk.txt" | head -n 1)
		[ -z "$_clocks" ] || echo "          the clocks, from the walk: $_clocks"
	fi
	if [ -s "$LOG.lapic.txt" ]; then
		echo "          the local APICs, from qemu's monitor (#1061), $LOG.lapic.txt:"
		awk '/^== /{cpu=$2} /^LVTT/{t=$0} /^ISR/{i=$0} /^IRR/{r=$0; sub(/[ \t]+/," ",t); sub(/[ \t]+/," ",i); sub(/[ \t]+/," ",r); printf "            cpu %s: %s; %s; %s\n", substr(cpu,2), t, i, r}' "$LOG.lapic.txt"
	fi
	# #578: say what was being waited for, and whether the wire carries
	# lines with two programs' output in them -- a boot whose expected line
	# arrived in two pieces waited here for it and was called "nothing
	# arrived".  Added to the verdict rather than replacing it: a glued line
	# somewhere does not prove the missing one is the one that was cut, and
	# a real wedge must still read as one.  Review found the first version
	# made that choice for the reader.
	expected_reports missing_reports
	expected_keyed missing_keyed_reports
	_garbled=$(awk -f "$REPO/scripts/garbled-lines.awk" "$LOG")
	if [ -n "$_garbled" ]; then
		echo "          the wire also carries lines with two programs' output in"
		echo "          them -- if one of them is the line waited for, it arrived in"
		echo "          pieces (#578, #544):"
		printf '%s\n' "$_garbled" | sed 's/^/            /'
	fi
	# #1018: and a line in bytes the kernel's log lost never comes at all --
	# on 29/11 this waited its 1200 s for two counts that were among them,
	# the machine idle.
	klog_loss_context
	echo "  log: ${RAWLOG:-$LOG}"
	exit 1
fi

verdict
