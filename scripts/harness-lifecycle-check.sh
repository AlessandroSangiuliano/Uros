#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# harness-lifecycle-check.sh -- what run-x86_64.sh and the tools that share
# its lock leave behind, and what they take from others (#618).
#
# run-x86_64.sh killed every qemu on the machine by name before it booted, and
# that hid what each of them left: an interrupted run its qemu, a tool sent
# TERM its qemu and the lock.  Nothing is killed by name now, so each has to
# give back what it took, and only that.  This asks them, one check a line:
#
#   bystander  a qemu started by hand survives a run, and the run's conditions
#              name it, at the start and at the end
#   signals    a run sent TERM, INT and HUP once its qemu is up ends by that
#              signal, and leaves neither its qemu nor the lock
#   lockover   a run whose lock was removed and taken again by someone else
#              while it ran leaves that lock where it is, and so does a tool,
#              which leaves nothing of its own in /tmp all the same (#1016)
#   refuse     with the lock held, run-x86_64.sh and every tool that shares the
#              lock refuse, and none of them has made a disk first; and so do
#              the shell ones, the debugger's seven and boot-log-disk-x86_64.sh,
#              which took no lock (#1120): 2, saying it, and no image and no
#              file made
#   tools      each tool that shares the lock, sent TERM once its qemu is up,
#              leaves neither its qemu, nor the lock, nor its files in /tmp,
#              and one on run_lock.py says once that it was stopped (#1016)
#   noqemu     the shell ones over a qemu that does not start exit 2, saying it
#              with qemu's words, and not that the machine answered wrongly
#              (#1120)
#   endstop    a tool on run_lock.py that ended by itself, sent TERM while it
#              gives its lock back, gives it back all the same and takes no
#              signal: give_back()'s ignoring, the only guard there (#801,
#              #1016).  The window is milliseconds: it is asked only when
#              ablations/801-widen-run-lock-give-back.patch holds it open
#   orphan     a run killed with SIGKILL, which no trap can answer, leaves its
#              qemu, and the next run names it in its conditions
#   killed     a tool killed with SIGKILL takes its qemu with it
#              (PR_SET_PDEATHSIG); the lock it cannot give back is said, and
#              its files in /tmp, which it cannot remove either, are cleared
#   unitstop   each of them, run in a transient systemd user unit under a
#              script with no trap, and the unit stopped with its qemu up --
#              which signals what is left of the unit twice -- leaves neither
#              its qemu, nor the lock, nor its files in /tmp, run-x86_64.sh
#              says it was stopped, and a tool on run_lock.py says so once:
#              the second signal is not taken (#801, #1016)
#   mtstop     merge-test-x86_64.sh, sent TERM during a boot, says that boot
#              was stopped, says where it stopped, prints its total and ends
#              by the signal, and leaves neither the boot's qemu nor the lock:
#              what ci/job.sh stops it with at a campaign job's time (#951)
#   abstop     ablate.sh, sent TERM during a boot, writes that boot's row as
#              stopped, says where it stopped and what its boots said, removes
#              its worktrees and ends by the signal, and leaves neither the
#              boot's qemu nor the lock: an A/B or a sweep stopped so (#951)
#   jobstop    ci/job.sh, sent TERM during a boot of its merge test's, writes
#              in job.txt where it stopped and the boot it stopped, that boot's
#              row and logs, and exits 3, leaving neither the boot's qemu nor
#              the lock; and ci/pull-results.sh --job says it stopped short by
#              that SIGTERM, its boot counted as stopped and nothing more: a
#              cancelled campaign run (#951)
#   jobfail    ci/job.sh, whose configure fails, says why in job.txt, in its
#              "failed:" line, and exits 3, and ci/pull-results.sh --job says
#              it FAILED, and why, not that it was cut off: a campaign job
#              whose build fails, as the Ubuntu jobs of 18/11 (#951); and
#              job.txt says the run's kind CAMPAIGN_KIND gives it (#961)
#   jobnokvm   ci/pull-results.sh --job says a job of a run on GitHub that
#              could not open /dev/kvm as a fault, on a line of its own, and
#              nothing of the kind of one that opened it, nor of a job run
#              here: the nightly's jobs of 11/11 to 18/11 (#961)
#   deafqemu   a run whose qemu does not go on SIGTERM ends all the same,
#              at its own end and when it is sent TERM: its qemu killed once
#              the bound after the TERM is over, that said, and the lock given
#              back -- a stand-in in front of the real qemu on PATH, which says
#              what qemu says and stays, as the sweep of 22/11 met (#984)
#   expectcut  ablate.sh's reading of a log, scripts/ablate-match.sh, finds an
#              Expect lying across a line another writer cut in two, as the
#              harness's verdict reads it, and not one on no line (#943);
#              nothing is booted
#   splitname  the same reading finds a function that an Expect names where the
#              backtrace has it under the name GCC gave a part or a clone of
#              it, and not another whose name begins the same (#975); nothing
#              is booted
#   runexpect  ablate.sh reads a Run: ablation's Expect in what run-x86_64.sh
#              printed as well as in the serial log: a probe whose Expect is
#              the harness's first line, on no line of the log, is CAUGHT --
#              the harness's verdict, "still waiting for:" and "NOTHING
#              ARRIVED for", is only in what it printed (#1102)
#   klogloss   run-x86_64.sh's verdict, by --judge, over a log of its own boot
#              with lines put in, as if the kernel's log had lost bytes on the
#              way to the wire (#1018): one loss, and the run is NOT SEEN
#              WHOLE, exit 4, the loss named; a pair's first line without its
#              last beside a loss, and the failure names the loss -- and the
#              same failure without the loss names none; the two losses
#              ablations/762-widen-klog-loss.patch makes on purpose, with its
#              lines, and the run passes
#   longline   run-x86_64.sh's verdict, by --judge, over a log of its own boot
#              with a line put in longer than the 256 bytes within which a
#              task's line reaches the wire whole (#802): a task's, and the
#              run FAILED with the line named TOO LONG; the kernel's, those of
#              the metal and of a kernel with the trap phase profile among
#              them (#1154), and the run passes, printf() holding printf_lock
#              for a whole call
#   bundleend  a kernel self-test's summary ends only a boot whose last thing
#              it is (#1065): a stand-in in front of the real qemu on PATH
#              prints state_test's summary of a failure, then the bundle's
#              lines seconds later; run as entry 14, which loads bootstrap,
#              the run goes on to cow_test's line, and as entry 6, which
#              carries no bundle, it ends at the summary
#   censussaid a boot is not over before the quiet census has said its counts
#              once (#1115): a stand-in in front of the real qemu on PATH
#              reports seconds after entry 14's end, and the run goes on to
#              the report; without it that log is judged FAILED, and passes
#              where a kernel test halted the machine; and a boot that such a
#              test halts is not over before its console's last figures (#849)
#   noentry    an entry grub.cfg does not have, one past its last, is refused,
#              2, by run-x86_64.sh before anything is built and by
#              make-disk-x86_64.sh before a disk is written, each naming how
#              many entries grub.cfg has: GRUB boots the first entry for a
#              default that names none, which passed for the entry asked
#              (#1098).  Nothing boots unless a refusal is missing
#   runend     the verdict asks whether the run reached its end (#1117): a
#              stand-in in front of the real qemu on PATH prints the kernel's
#              lines of a boot of entry 14 and cow_test's, its end, and the
#              run passes saying so in its conditions; the same without
#              cow_test's lines, leaving on its own, and the run FAILED, never
#              having reached its end; and the first run's log without its
#              "run end:", as a log from before #1117, by --judge: passed as
#              it is, FAILED without cow_test's lines
#   judgeharness  six of merge-test-x86_64.sh's judges ask for the harness's
#              end beside their test's line (#1118): ioapic, msirace,
#              restart, restartcensus, restarthold and refusedfault, each by
#              -J over a log with the lines it asks for, as it should be
#              beside a harness that passed the boot and WRONG beside one that
#              FAILED it.  Nothing is booted
#   toolsdisk  the six tools that make a disk of their own, and
#              run-x86_64.sh, exit 2, saying it, when make-disk-x86_64.sh
#              cannot (#1120): each run with UROS_GRUB_I386_PC naming no
#              GRUB, and nothing booted
#   refstale   ablate.sh refuses a reference build whose cache disagrees with
#              the preset (#1116): four references configured from this
#              tree's preset, one with gpu_server off, one with a release
#              kernel, one with ipc_bench alone, nothing built; entry 74's
#              204-empty-token-taken planned over the first and refused, 3,
#              over the others, and over each of them a patch whose Option:
#              line names that value planned
#   fixedexpect the merge test's -E reads a patch's Expect against the fixed
#              tree's boot of the patch's own entry: an Expect a boot of entry
#              14 matches with act_test [53]'s line is said WRONG, one only its
#              defect prints is not (#1094), and sixty patches that no boot was
#              made for take no more processes than six (#1206); nothing is
#              booted
#   tries      ablate.sh asks a patch with Tries: up to that many boots an ask,
#              until one is caught (#986): a probe caught on its second run
#              only, two asks of up to three tries -- the first caught at its
#              second try with no third, the second missed in three, the one
#              miss; nothing is booted
#   atline     ablate.sh stops an ablated boot at the first line its Expect
#              matches, and calls it CAUGHT (#980): over stand-ins in front of
#              the real qemu on PATH, a boot that says the line and then waits
#              is stopped there, its row saying so, and not at half a line
#              still being written; one that never says it runs to its end, NOT
#              CAUGHT, and so does each of the fixed tree's; no qemu and no
#              slot's lock is left
#   atlineplan ablate.sh's plan says whether a caught boot is stopped at its
#              line (#980): it is, and is not with --whole, nor over a patch
#              that changes scripts/, which the stop goes through; nothing is
#              built or booted
#   checkall   ablate.sh --check-all, which asks a part of the patches on each
#              processor, answers for every one of them (#1191): over a tree
#              with a few patches of the check's own, those that apply are all
#              said to, two that do not are both named in its last line, and
#              one it refuses ends it with 2 and no such line; nothing is built
#              or booted
#   suiteruns  suite-i386.sh asks every -r's runs (#1046): its --plan, which
#              boots nothing, given one -r per name, plans the two runs one
#              -r with both names plans, in the same order
#   i386judge  suite-i386.sh --judge fails a bundle boot on any FAIL but a
#              count of none, and asks hello_dyn and dlopen_test, once
#              hello_server spawned them, for the lines that say they ran
#              (#704): a log of a few lines it passes, then each of four
#              lines the i386 userland prints when something failed appended
#              to it, and the log without hello_dyn's line or dlopen_test's
#              PASS, each FAILED; nothing is booted
#   slots      runs in slots boot side by side, and keep a run with the
#              machine to itself out, and are kept out by one (#1130): two
#              runs in slots a and b at once, both passed, each saying its slot
#              and on images of its own; a run alone beside a run in a slot
#              held at -S, refused; a run in a slot beside a run alone held
#              at -S, refused
#   slotsstop  ablations-in-slots.sh stopped by SIGTERM passes it on to the
#              ablate.sh in flight and begins no other (#1130): two ablations
#              that boot alone, stood in for by an ablate.sh that waits and
#              builds and boots nothing, the first sent the stop while it
#              runs -- exit 130 within 15 s, the first stopped, the second
#              never begun
#   onecommand ablate.sh refuses a run whose Script: lines are in two of its
#              patches, a widen and the ablation over it each with the same
#              line, which handed the script its own path (#1165): its --plan
#              and its --check, 2, naming both; and it plans an ablation whose
#              widen alone has the line, and checks two chains given together
#              each alone; nothing is built or booted
#   walkreads  the walk of a live kernel, x86_64-walk-threads.py, reads every
#              field it asks for by name: entry 14, walked once its tests are
#              under way, has its threads told and no "no member named" (#788),
#              and each thread asleep in a receive with the port or the set it
#              receives from, whose own queue is the one it sleeps on (#1078)
#   stayend    a boot that stays up on request ends at its quiet budget once it
#              has said so (#1117): entry 12 quiet after startup's "staying up
#              on request (-S)" passes; quiet with no such line, or entry 43
#              (-b with -S) quiet after it with no restart, FAILS, cut short;
#              and the first's log with its end written as before passes too
#   deadline   a boot that -b's own deadline ended has not passed, and one that
#              reset_after= asked a deadline for has (#849)
#   bundlepairs scripts/bundle-pairs.py, which ci/job.sh and the merge test
#              ask before they boot (#1117): on the tree, 0, every program of
#              every bundle a server, a test its session tool judges or one
#              with a must_report pair; a bundle with a test no pair names,
#              1, naming it; and a pair that says its test by another name
#              counts only when its fourth argument names the program
#   endwrong   a test's own failure ends its pair, and a WRONG is shown as one
#              (#1117): over a stand-in's boot of entry 14, by --judge,
#              preempt_test, fpu_stress, state_test, ast_test and sig_test
#              ending in their failures FAIL on them, each shown among the
#              unexplained lines, and passing, pass; fpu_stress started with
#              four threads, and state_test's second half with only the
#              flavour dispatch's PASS, FAIL, never ended; and act_test started,
#              an arm's WRONG and nothing more FAILS, never ended, the WRONG
#              shown beneath
#   flavourlog the build's flavour is read from the log (#1117): a run's
#              conditions say its build's; a log whose bootstrap loads a
#              program and says none of a development build's self-tests,
#              judged beside a build that is a development cache and beside
#              one that is a release cache, FAILS beside both when its
#              conditions say development, passes beside both when they say
#              release, and with no such field is judged by the cache beside
#              it, the verdict saying so
#   i386flavour suite-i386.sh --judge reads it from the log too (#1117):
#              i386judge's passing log with conditions that say release
#              passes beside a development cache, with conditions that say
#              development FAILS beside a release one, the self-tests' lines
#              never said, and with no conditions is judged by the cache,
#              saying so
#   keyedpairs the pairs of a device asked of each device apart (#1117): by
#              --judge, a log with #964's HAL and choras as a boot of its own
#              said them passes; with crash_probe's ends gone, with its fifth
#              gone, with a second stop the HAL never ended and with a second
#              card the HAL decided otherwise, it FAILS, naming the device;
#              with a chora whose module did not load as its only end, it
#              passes; and live, a run whose chora on one device never ended
#              while another's did does not end at its end line, and waits,
#              saying for which device
#   minors     #1117's lesser holes: an end line another writer cut is the
#              run's end, live; -accel tcg is said TCG, -accel kvm and
#              -machine's accel=kvm KVM; the verdict says what it counts, lines
#              of the machine-dependent boot, not self-tests; a task's death at
#              an address act_test [53]'s only begins is unexplained, [53]'s
#              own is not; and the run waits for gpu_server's word on its
#              display, which #1108's check reads the absence of: a session
#              said after the end line passes, and a word never said is waited
#              for and named
#   alonecpus  the merge test's judges count the board's processors (#1118):
#              by -J, a test's NOT ASKED of one processor passes on a board of
#              one, and FAILS on entry 37's socket1 board, -smp 1,sockets=2 and
#              a processor added, and where the harness did not pass the boot,
#              each note saying which; and a socket1 row whose added processor
#              never came online FAILS, judged "harness" and "reach"
#   boardcpus  the verdict holds the kernel's processors to the board's
#              (#1122): by --judge, over logs of a few lines, a board of four
#              whose kernel has four passes and one whose kernel has three
#              FAILED, saying both; the ones that the kernel says it does not
#              wake, and the ones past its table, are counted; and a board that
#              qemu was not asked of FAILED, where one that an older log does
#              not record passes
#   flagtook   an entry that exists for a flag asks that the flag took effect
#              (#1118): by -J "harness", entry 46 with its -2 line, 7 with
#              state_test's second half, 1 with -r's line and 45 with each of
#              its three, as it should be, and each without one WRONG, naming
#              the flag; entry 14, which exists for none, as it should be
#   judgecounts three judges count what they asked of one line (#1118): by -J,
#              hpetgaps with each of the gapped board's six window-0 lines,
#              as it should be, and without cpu 3's WRONG; restart with its
#              reset taken, as it should be, and with "reset: still running"
#              after it WRONG; and char with char_test's 3 of 3, [2] alone
#              NOT ASKED, as it should be, with [3] NOT ASKED and 2 of 2 WRONG,
#              and with 2 of 3 WRONG
#   gaveup     -t's own panic, after two minutes of holds, is a boot that had
#              not ended by then (#1189): by -J, entries 53's and 55's judges
#              pass the panic -t asks inside the kernel and say WRONG of that
#              one, with taskpanic_load's task alive and with it ended
#   notstarted the merge test's not_started(), taken from it as it is (#1118):
#              run-x86_64.sh's 2 and ush-x86_64.py's refusal are runs not made,
#              and ush-x86_64.py's boot that never reached its prompt is not
#   enginestate  the verdict asks each boot whether its devices are confined and
#              its interrupts remapped (#619): by --judge, over logs of a few
#              lines whose conditions name an engine and an entry, it passes a
#              state that they make, one the firmware's own reason explains and
#              a log without conditions, and FAILS an isolation that is off with
#              nobody asking, a remapping that says somebody asked and nobody
#              did, an iommu=off unheard, an on where there is no engine, and a
#              boot that says neither
#   acceltold  a Script: is told its arm's accelerator, --kvm or --tcg (#1118):
#              the merge test takes each, alone and beside -a, and refuses an
#              arm said one way and an -a the other, and both flags; ablate.sh's
#              plan of a Script: shows each arm's command with its flag; and a
#              Script: that names neither is refused before anything is built,
#              by --check too, the script read as each arm has it
#   notasked   NOT ASKED is not a pass (#1010): a run of this script whose one
#              check was NOT ASKED exits 4, and census-release-check.sh does
#              over a development build; a check's name this script does not
#              have is refused, 2, where it passed with nothing asked
#   unaskedarm ablate.sh reads that 4 (#1010): a fixed boot whose check was NOT
#              ASKED is said so, neither passed nor failed, and the ablated one
#              beside it not askable; an ablated boot alone NOT ASKED is no
#              miss; and a Premise: that names the check the ablation stands on
#              passes a fixed boot that shows it, another check NOT ASKED
#   fixedarm   what ablate.sh says of its fixed arm (#1119), over a repository of
#              a few files, whose boots are what each arm's files say: one that
#              its harness failed is FAILED, with its premise or without; an
#              ablation that the patch asked about goes over is in it, and
#              passes with what its own Expect: names; a premise is read off a
#              Screen: boot's wire, and refused where it is no more than what
#              the report quotes; --before says which tree's fixed arm failed;
#              the line that a verdict stands on is said; and a run under no
#              accelerator is refused; nothing is booted or built
#   hostkind   a patch whose Run: gives a guest its HLT and MWAIT, qemu's
#              -overcommit cpu-pm=on, is refused on a host that is a guest
#              itself, by its Host: physical, and planned on one that is not
#              (#1184): each such patch of ablations/, by ablate.sh --plan, over
#              two files in /proc/cpuinfo's place; nothing is booted
#   needsbuild ush-x86_64.py and ps2-input-x86_64.py refuse a build without the
#              bundle each types at, 2, saying what it lacks (#988), and
#              ablate.sh refuses a patch that runs one without the Option:
#              lines its Needs: line asks for, by --check and at its plan, and
#              takes it with them; nothing is booted
#   handrun    an ablation whose Run: line is written for a person, as the i386
#              ones' are, is refused at ablate.sh's plan, 2, with the line said,
#              and planned when it is given run-x86_64.sh's arguments after --
#              (#975); nothing is booted
#   sweepjobs  campaign.yml's Plan step, taken from it as it is, gives a sweep
#              the jobs its patches ask for when it was dispatched with fewer,
#              and leaves it more than they ask for (#975); nothing is booted
#   sweepsays  what a sweep says of a patch, ci/sweep-verdict.sh's: a miss and
#              a fixed tree that failed told apart, and a tree that did not
#              build from a boot that could not be made (#975); nothing is
#              booted
#   screensays what fbcons-readback.py says of a screen (#1120), over a stand-in
#              of a machine, scripts/standin-screen.py: a text that goes on to
#              the next row is on it, for --expect, --once and --absent; what
#              was asked, and held, is a pass where no row is long enough for
#              the log; an answer is looked for after the typing; and an option
#              that the run would not look at is refused; nothing is booted
#   scriptfiles  a Script: of ablate.sh's that keeps files keeps them beside its
#              arm's log, which is where a sweep's job uploads them from, and
#              boot-log-disk-x86_64.sh its image and disks elsewhere (#975);
#              nothing is booted
#   jobattempt campaign.yml keeps the files of a job that is run again beside
#              its first attempt's (#975): the step that names them, taken from
#              it as it is, run for a first attempt and a second; nothing is
#              booted
#   sweepaccels  job.txt says what a sweep's patches boot under, each its own
#              Accel: line's (#975); nothing is booted
#
# Each line ends PASS or WRONG; a check that could not be posed says NOT
# ASKED.  The boots are entry 6's, which halts once its own test has ended --
# under KVM before a signal could come, so a run to be signalled or killed
# boots with its guest paused (#801).  mtstop's boot is the merge test's own,
# entry 1's, which it gives no -S.  jobfail boots nothing: its configure fails
# before the build.
#
# Usage:  harness-lifecycle-check.sh [--kvm|--tcg] [--only CHECK[,CHECK...]] [--out DIR]
# Exit:   0 every check PASS · 1 a check WRONG · 2 it could not be run (the
#         lock already held, no build, a check's name it does not have) · 4 no
#         check WRONG and one or more NOT ASKED, which is not a pass either:
#         ablate.sh says the arm was not asked (#1010)
#
# The build is UROS_BUILD_DIR's, or uros/build-x86_64, as run-x86_64.sh's.

set -u
set -m			# its own process group for each job: a job sent INT gets it

# #951: a signal ignored when a shell starts can be neither trapped nor reset
# by it, and every run this script starts inherits it.  Started under nohup,
# or as an asynchronous command of a shell without job control, this script
# had SIGHUP and SIGINT ignored, run-x86_64.sh could not stop at them, and
# the signals check said WRONG twice of a run that was never asked (OMEGA,
# 18/11, the union of #957 and #951).  So the script starts itself again
# with them at their defaults.
if [ -z "${LIFECYCLE_SIGNALS_GIVEN_BACK:-}" ] &&
   ign=$(sed -n 's/^SigIgn:[[:space:]]*//p' /proc/$$/status) && [ -n "$ign" ] &&
   (( 0x$ign & 0x3 )); then
	LIFECYCLE_SIGNALS_GIVEN_BACK=1 exec env --default-signal=HUP,INT "$0" "$@"
fi

REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${UROS_BUILD_DIR:-$REPO/uros/build-x86_64}
LOCK=/tmp/uros-x86_64-run.lock
ENTRY=6
KVM=()
CHECKS=bystander,signals,lockover,refuse,tools,endstop,orphan,killed,unitstop,mtstop,abstop,jobstop,jobfail,jobnokvm,deafqemu,expectcut,splitname,runexpect,klogloss,longline,bundleend,censussaid,noentry,runend,judgeharness,toolsdisk,refstale,fixedexpect,tries,atline,atlineplan,checkall,suiteruns,i386judge,slots,slotsstop,onecommand,walkreads,stayend,deadline,bundlepairs,endwrong,flavourlog,i386flavour,keyedpairs,minors,alonecpus,boardcpus,flagtook,enginestate,judgecounts,gaveup,notstarted,acceltold,notasked,unaskedarm,fixedarm,hostkind,needsbuild,handrun,sweepjobs,sweepsays,noqemu,screensays,scriptfiles,jobattempt,sweepaccels
ONLY=$CHECKS
OUT=$HOME/uros-tests/lifecycle/$(date +%Y%m%d-%H%M%S)
# #975: run as a Script: of ablate.sh, which names the arm's own log in
# UROS_X86_64_LOG (#591), its files go beside that log, as the merge test's do:
# a sweep's job uploads what is there, and the runner's home goes with it.
[ -z "${UROS_X86_64_LOG:-}" ] || OUT=${UROS_X86_64_LOG%.log}-lifecycle

while [ $# -gt 0 ]; do
	case $1 in
	--kvm)	KVM=(--kvm); shift ;;
	# #1118: TCG, the default, which ablate.sh says of a TCG arm.
	--tcg)	KVM=(); shift ;;
	--only)	ONLY=$2; shift 2 ;;
	--out)	OUT=$2; shift 2 ;;
	*)	echo "usage: $0 [--kvm|--tcg] [--only CHECK[,CHECK...]] [--out DIR]" >&2; exit 2 ;;
	esac
done
# #1010: a name no check has, mistyped or since renamed, asked nothing and
# ended with 0, "0 PASS, 0 WRONG, 0 NOT ASKED": refused.
[ -n "${ONLY//,/}" ] || { echo "lifecycle: --only names no check" >&2; exit 2; }
for c in ${ONLY//,/ }; do
	case ",$CHECKS," in
	*",$c,"*) ;;
	*)	echo "lifecycle: --only $c: no check has that name, of ${CHECKS//,/, }" >&2; exit 2 ;;
	esac
done

[ -x "$BUILD/export/uros/boot/mach_kernel" ] || [ -f "$BUILD/export/uros/boot/mach_kernel" ] ||
	{ echo "lifecycle: no kernel in $BUILD" >&2; exit 2; }
[ -d "$LOCK" ] && { echo "lifecycle: $LOCK is held: another run is in flight, refusing" >&2; exit 2; }
# #1130: and the slots' locks, beside it: its checks boot runs that have the
# machine to themselves, and each would be refused.
for _sl in "$LOCK".slot-*; do
	[ -d "$_sl" ] && { echo "lifecycle: $_sl is held: a run in a slot is in flight, refusing" >&2; exit 2; }
done
mkdir -p "$OUT"
export UROS_BUILD_DIR=$BUILD

pass=0 wrong=0 unasked=0
say() {		# CHECK, what was seen, verdict
	echo "lifecycle: $1: $2 -- $3"
	case $3 in
	PASS)	pass=$((pass + 1)) ;;
	WRONG)	wrong=$((wrong + 1)) ;;
	*)	unasked=$((unasked + 1)) ;;
	esac
}
wanted() {
	case ",$ONLY," in *",$1,"*) return 0 ;; esac
	return 1
}

# #988: a stand-in for a build with, or without, the bundles the session tools
# type at: a link to the real build's export, and a cache that has the options
# at VALUE.
bundle_build() {	# DIR ON|OFF
	mkdir -p "$1"
	ln -sfn "$(realpath "$BUILD")/export" "$1/export"
	printf "%s:BOOL=$2\n" OSFMK_BUILD_CHAR_SERVER UROS_BUNDLE_USH UROS_BUNDLE_PS2 > "$1/CMakeCache.txt"
}

# The qemu-system children of a process, from /proc, as run-conditions.sh
# reads processes: no pgrep needed where the campaign runs.
qemu_children() {
	local d stat
	for d in /proc/[0-9]*; do
		case $(cat "$d/comm" 2>/dev/null) in qemu-system*) ;; *) continue ;; esac
		stat=$(cat "$d/stat" 2>/dev/null) || continue
		# shellcheck disable=SC2086
		set -- ${stat##*) }
		[ "${2:-}" = "$PARENT" ] && echo "${d#/proc/}"
	done
	return 0
}
# The first child of PARENT whose command name is NAME, waited for: the merge
# test's boot is its run-x86_64.sh (#951).
child_named() {	# PARENT NAME [seconds]
	local parent=$1 name=$2 secs=${3:-90} d stat i
	for i in $(seq 1 $(( secs * 10 ))); do
		for d in /proc/[0-9]*; do
			[ "$(cat "$d/comm" 2>/dev/null)" = "$name" ] || continue
			stat=$(cat "$d/stat" 2>/dev/null) || continue
			# shellcheck disable=SC2086
			set -- ${stat##*) }
			[ "${2:-}" = "$parent" ] && { echo "${d#/proc/}"; return 0; }
		done
		kill -0 "$parent" 2>/dev/null || return 1
		sleep 0.1
	done
	return 1
}
first_qemu_of() {	# PID [seconds]: the first qemu child of PID, waited for
	local i
	PARENT=$1
	for i in $(seq 1 $(( ${2:-90} * 10 ))); do
		q=$(qemu_children | head -n 1)
		[ -n "$q" ] && { echo "$q"; return 0; }
		kill -0 "$1" 2>/dev/null || return 1
		sleep 0.1
	done
	return 1
}
ended_within() {	# PID SECONDS: whether PID has gone within that long
	local i
	for i in $(seq 1 $(( $2 * 10 ))); do
		kill -0 "$1" 2>/dev/null || return 0
		sleep 0.1
	done
	return 1
}
# Whatever this check started and is still there, stopped by PID; the lock
# only if this script is the one holding it.
STARTED=()
HOLDING=""
cleanup() {
	local p
	for p in "${STARTED[@]}"; do
		kill -0 "$p" 2>/dev/null && kill -KILL "$p" 2>/dev/null
	done
	[ -n "$HOLDING" ] && rmdir "$LOCK" 2>/dev/null
	return 0
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# What a run or a tool left after it ended, said and then cleared away: its
# qemu, killed by PID, and the lock, which nobody else can be holding while
# this script runs its checks one at a time.
leftovers() {	# QEMU-PID
	if kill -0 "$1" 2>/dev/null; then
		printf '; its qemu (pid %s) is STILL RUNNING' "$1"
		kill -KILL "$1" 2>/dev/null
	fi
	if [ -d "$LOCK" ] && [ -z "$HOLDING" ]; then
		printf '; the lock is STILL THERE'
		rmdir "$LOCK"
	fi
	tmp_left
	return 0
}

# #1016: and the run's files in /tmp, a tool's FIFOs and its monitor's socket,
# /tmp/uros-<tool>-<pid>.*: stopped with their units, four tools of five left
# theirs at nearly every stop, sixty-five on omen, and nothing said so.
# tmp_mark notes what is there before a tool starts; tmp_left says what has
# come since, the lock apart, and clears it away.  The mark is a file, not a
# variable, because leftovers() runs in a command substitution: a subshell.
tmp_mark() {
	ls -d /tmp/uros-* 2>/dev/null | grep -vxF "$LOCK" | sort > "$OUT/tmp-mark"
}
tmp_left() {
	local new
	[ -f "$OUT/tmp-mark" ] || return 0
	new=$(ls -d /tmp/uros-* 2>/dev/null | grep -vxF "$LOCK" | sort | comm -13 "$OUT/tmp-mark" -)
	rm -f "$OUT/tmp-mark"
	[ -n "$new" ] || return 0
	printf '; it LEFT %s in /tmp' "$(printf '%s\n' "$new" | sed 's|^/tmp/||' | paste -sd' ' -)"
	printf '%s\n' "$new" | while IFS= read -r p; do rm -f "$p"; done
	return 0
}

# #1016: what a tool on run_lock.py said of the signals that stopped it.
# _stop() says the first, "<name>: stopped by SIG...", under the name the tool
# takes the lock as, and ignores the rest until the run has ended; a second
# such line is a second signal taken, which cut the tool's own cleanup short.
# Nothing else here sees that: give_back() runs in the outer finally all the
# same, and its qemu, the lock and its files go.  None is a stop the check
# cannot read: the tool never said it was stopped.  A tool not on run_lock.py
# says nothing here.
stop_said() {	# TOOL OUT-FILE
	local who n
	case $1 in *.py) ;; *) return 0 ;; esac
	grep -q '^import run_lock' "$REPO/scripts/$1" 2>/dev/null || return 0
	who=${1%.py}
	n=$(grep -c "^$who: stopped by SIG" "$2" 2>/dev/null)
	case ${n:-0} in
	1)	;;
	0)	printf '; it never said it was stopped: its output ends %s' "$(tail -n 1 "$2" 2>/dev/null)" ;;
	*)	printf '; it took %s signals: %s' "$n" "$(grep "^$who: stopped by SIG" "$2" | paste -sd' ' -)" ;;
	esac
	return 0
}

run_harness() {	# NAME [QEMU-ARGS...]: run-x86_64.sh in the background, its log under OUT
	local name=$1
	shift
	UROS_X86_64_LOG="$OUT/$name.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
		--entry "$ENTRY" 120 "$@" > "$OUT/$name.out" 2>&1 &
	RUN=$!
	STARTED+=("$RUN")
}
# 🔴 AND HOW IT ENDED, WHICH `wait' CANNOT SAY (#801).  A run killed by signal N
# and a run that exited with 128+N both read 128+N to a shell's wait, and since
# the wait for qemu waits with `wait' (run-x86_64.sh, #801), a run whose trap
# no longer ends it by the signal -- ablations/618-trap-goes-on.patch -- mostly
# exits with that same number when set -e meets the interrupted wait: the check
# found it in 1 boot of 4.  So a run to be signalled is started under
# ended-by.py, which is its parent with the run's own pid and writes "signal N"
# or "exit N" into NAME.ended.  RUN is the run's pid, read from NAME.ended.pid;
# JOB is the watcher's, the one this shell waits for.
run_harness_watched() {	# NAME [QEMU-ARGS...]
	local name=$1 i
	shift
	rm -f "$OUT/$name.ended" "$OUT/$name.ended.pid"
	UROS_X86_64_LOG="$OUT/$name.log" python3 -I "$REPO/scripts/ended-by.py" \
		"$OUT/$name.ended" -- "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
		--entry "$ENTRY" 120 "$@" > "$OUT/$name.out" 2>&1 &
	JOB=$!
	RUN=""
	for i in $(seq 1 100); do
		[ -s "$OUT/$name.ended.pid" ] && break
		sleep 0.05
	done
	RUN=$(cat "$OUT/$name.ended.pid" 2>/dev/null)
	STARTED+=(${RUN:+"$RUN"} "$JOB")
}
# 🔴 A RUN THAT IS TO BE SIGNALLED OR KILLED BOOTS PAUSED (#801).  Under KVM
# entry 6 ends within the two seconds a check waits after its qemu appears:
# the run stopped that qemu itself, at its own end, and only then had the
# signal -- so a trap that left the qemu running passed, 2 boots of 4 for
# ablations/618-trap-leaves-qemu, both under KVM.  A guest held at qemu's -S
# never ends: the qemu is there until something kills it, and the run is in
# its boot until its 120 s of silence run out.
PAUSED=(-S)
# And before each signal, the qemu is asked for: gone already, it is a check
# that cannot be posed, said as NOT ASKED -- the tools take no qemu flags.
qemu_gone_before() {	# QEMU-PID CHECK: true, after saying so, if it has gone
	kill -0 "$1" 2>/dev/null && return 1
	say "$2" "its qemu (pid $1) had ended before the signal, so what the signal leaves could not be asked" "NOT ASKED"
	return 0
}
images() {
	stat -c '%i:%Y' "$BUILD/disk-x86_64.img" "$BUILD/disk-x86_64-ahci.img" \
		"$BUILD/disk-x86_64-ahci2.img" "$BUILD/uros-x86_64.iso" 2>/dev/null | tr '\n' ' '
}
# #1120: the shell tools that drive a qemu of their own, and the command of
# each, its log -- boot-log-disk-x86_64.sh's directory -- at LEFT.
SHTOOLS=(ddb-break.sh ddb-breakpoint.sh ddb-drive.sh ddb-objects.sh ddb-sleeper.sh
	ddb-user-address.sh ddb-watchpoint.sh boot-log-disk-x86_64.sh)
sh_tool() {	# NAME LEFT: into CMD
	CMD=(env UROS_X86_64_LOG="$2" "$REPO/scripts/$1")
	case $1 in
	ddb-user-address.sh)		CMD+=("${KVM[@]}") ;;
	boot-log-disk-x86_64.sh)	CMD+=(-o "$2" "${KVM[@]}") ;;
	*)				CMD+=("$2") ;;
	esac
}
# What it left there of any size: boot-log-disk-x86_64.sh's image and disks,
# two hundred megabytes.  Its words stay.
drop_images() {	# LEFT
	[ ! -d "$1" ] || rm -f "$1"/*.img "$1"/*.iso "$1"/log-after-*
}
# A qemu that does not start, in front of the real one on PATH.
no_qemu() {	# DIR
	mkdir -p "$1"
	printf '%s\n' '#!/bin/sh' 'echo "qemu-system-x86_64: a stand-in that starts no machine" >&2' 'exit 1' > "$1/qemu-system-x86_64"
	chmod +x "$1/qemu-system-x86_64"
}

# ── bystander ─────────────────────────────────────────────────────────
if wanted bystander; then
	qemu-system-x86_64 -S -display none -serial null -monitor none \
		-name uros-lifecycle-bystander > "$OUT/bystander.out" 2>&1 &
	B=$!
	STARTED+=("$B")
	sleep 1
	if ! kill -0 "$B" 2>/dev/null; then
		say bystander "the qemu started by hand did not start: $(head -n 1 "$OUT/bystander.out")" "NOT ASKED"
	else
		run_harness bystander
		wait "$RUN"
		rc=$?
		if ! kill -0 "$B" 2>/dev/null; then
			say bystander "the qemu started by hand (pid $B) is gone after a run that exited $rc" WRONG
		elif ! grep -q "^  other qemu:   at the start and at the end, pid $B: " "$OUT/bystander.log"; then
			say bystander "the qemu started by hand (pid $B) survived, and the run's conditions do not name it at the start and the end: $(grep '^  other qemu:' "$OUT/bystander.log" | head -n 2 | tr '\n' ' ')" WRONG
		else
			say bystander "the qemu started by hand (pid $B) survived a run that exited $rc, which named it at the start and at the end" PASS
		fi
		kill "$B" 2>/dev/null
		wait "$B" 2>/dev/null
	fi
fi

# ── signals ───────────────────────────────────────────────────────────
if wanted signals; then
	for sig in TERM INT HUP; do
		run_harness_watched "signal-$sig" "${PAUSED[@]}"
		if [ -z "$RUN" ] || ! q=$(first_qemu_of "$RUN"); then
			wait "$JOB"
			say "signal $sig" "the run never started its qemu (it ended by $(cat "$OUT/signal-$sig.ended" 2>/dev/null || echo 'nothing said'), $OUT/signal-$sig.out)" "NOT ASKED"
			continue
		fi
		sleep 2
		if qemu_gone_before "$q" "signal $sig"; then
			ended_within "$RUN" 30 || kill -KILL "$RUN" 2>/dev/null
			wait "$JOB" 2>/dev/null
			continue
		fi
		kill -s "$sig" "$RUN"
		if ! ended_within "$RUN" 30; then
			kill -KILL "$RUN" 2>/dev/null
			wait "$JOB" 2>/dev/null
			say "signal $sig" "the run WENT ON for 30 s after SIG$sig$(leftovers "$q")" WRONG
			continue
		fi
		wait "$JOB"
		ended=$(cat "$OUT/signal-$sig.ended" 2>/dev/null)
		want="signal $(kill -l "$sig")"
		left=$(leftovers "$q")
		[ "$ended" = "$want" ] || left="$left; it ended by ${ended:-nothing said}, not by $want: it did not end by the signal"
		if [ -n "$left" ]; then
			say "signal $sig" "sent SIG$sig with its qemu (pid $q) up${left}" WRONG
		else
			say "signal $sig" "sent SIG$sig with its qemu (pid $q) up, the run ended by it, its qemu gone and the lock given back" PASS
		fi
	done
fi

# ── lockover ──────────────────────────────────────────────────────────
if wanted lockover; then
	run_harness lockover "${PAUSED[@]}"
	if ! q=$(first_qemu_of "$RUN"); then
		wait "$RUN"
		say lockover "the run never started its qemu (exit $?)" "NOT ASKED"
	else
		# Removed by hand, and taken again: by this script, as another run
		# would take it.
		rmdir "$LOCK" && mkdir "$LOCK" && HOLDING=1
		kill -s TERM "$RUN"
		ended_within "$RUN" 30 || kill -KILL "$RUN" 2>/dev/null
		wait "$RUN"
		rc=$?
		if [ -z "$HOLDING" ]; then
			say lockover "the lock could not be taken over while the run held it" "NOT ASKED"
		elif [ ! -d "$LOCK" ]; then
			say lockover "a run whose lock was taken over while it ran, sent SIGTERM (exit $rc), REMOVED the lock it no longer held" WRONG
		else
			say lockover "a run whose lock was taken over while it ran, sent SIGTERM (exit $rc), left that lock where it was" PASS
		fi
		kill -0 "$q" 2>/dev/null && kill -KILL "$q" 2>/dev/null
		[ -n "$HOLDING" ] && rmdir "$LOCK" 2>/dev/null
		HOLDING=""
	fi
	# And a tool, char-roundtrip.py, for the four that give the lock back
	# through run_lock.py.
	tmp_mark
	python3 "$REPO/scripts/char-roundtrip.py" --entry "$ENTRY" --build "$BUILD" \
		"${KVM[@]}" > "$OUT/lockover-char-roundtrip.out" 2>&1 &
	P=$!
	STARTED+=("$P")
	if ! q=$(first_qemu_of "$P"); then
		wait "$P"
		say "lockover char-roundtrip.py" "it never started its qemu (exit $?)" "NOT ASKED"
		tmp_left > /dev/null
	else
		rmdir "$LOCK" && mkdir "$LOCK" && HOLDING=1
		kill -s TERM "$P"
		ended_within "$P" 30 || kill -KILL "$P" 2>/dev/null
		wait "$P"
		rc=$?
		# #1016: its files are its own, whoever holds the lock.
		files=$(tmp_left)
		if [ -z "$HOLDING" ]; then
			say "lockover char-roundtrip.py" "the lock could not be taken over while the tool held it" "NOT ASKED"
		elif [ ! -d "$LOCK" ]; then
			say "lockover char-roundtrip.py" "a tool whose lock was taken over while it ran, sent SIGTERM (exit $rc), REMOVED the lock it no longer held$files" WRONG
		elif [ -n "$files" ]; then
			say "lockover char-roundtrip.py" "a tool whose lock was taken over while it ran, sent SIGTERM (exit $rc), left that lock where it was$files" WRONG
		else
			say "lockover char-roundtrip.py" "a tool whose lock was taken over while it ran, sent SIGTERM (exit $rc), left that lock where it was and nothing in /tmp" PASS
		fi
		kill -0 "$q" 2>/dev/null && kill -KILL "$q" 2>/dev/null
		[ -n "$HOLDING" ] && rmdir "$LOCK" 2>/dev/null
		HOLDING=""
	fi
fi

# ── refuse ────────────────────────────────────────────────────────────
TOOLS=("scripts/run-x86_64.sh --entry $ENTRY 120"
	"scripts/fbcons-readback.py --entry $ENTRY --build $BUILD"
	"scripts/char-roundtrip.py --entry $ENTRY --build $BUILD"
	"scripts/ramoops-readback.py --entry $ENTRY --build $BUILD --out $OUT"
	"scripts/rip-sample.py --entry $ENTRY --build $BUILD"
	"scripts/uart-stall.py --entry $ENTRY --build $BUILD")
if wanted refuse; then
	mkdir "$LOCK" && HOLDING=1
	for t in "${TOOLS[@]}"; do
		name=$(basename "${t%% *}")
		before=$(images)
		# shellcheck disable=SC2086
		UROS_X86_64_LOG="$OUT/refuse-$name.log" timeout 120 "$REPO"/$t \
			> "$OUT/refuse-$name.out" 2>&1
		rc=$?
		after=$(images)
		if [ "$rc" != 2 ]; then
			say "refuse $name" "with the lock held it exited $rc, not 2 ($OUT/refuse-$name.out)" WRONG
		elif [ "$before" != "$after" ]; then
			say "refuse $name" "with the lock held it refused, and the disk images CHANGED under it (inode:mtime $before -> $after)" WRONG
		else
			say "refuse $name" "with the lock held it refused, the disk images untouched" PASS
		fi
	done
	# Over a qemu that does not start, so that one which does not refuse
	# ends at once.
	no_qemu "$OUT/refuse-bin"
	for name in "${SHTOOLS[@]}"; do
		sh_tool "$name" "$OUT/refuse-$name.left"
		before=$(images)
		PATH="$OUT/refuse-bin:$PATH" timeout 120 "${CMD[@]}" > "$OUT/refuse-$name.out" 2>&1
		rc=$?
		after=$(images)
		if [ "$rc" != 2 ] || ! grep -q 'refusing to interleave' "$OUT/refuse-$name.out"; then
			say "refuse $name" "with the lock held it went on, and exited $rc: $(tail -n 1 "$OUT/refuse-$name.out" | cut -c1-150) ($OUT/refuse-$name.out)" WRONG
		elif [ "$before" != "$after" ] || [ -e "$OUT/refuse-$name.left" ]; then
			say "refuse $name" "with the lock held it refused, and had made its image or its files by then ($OUT/refuse-$name.left, inode:mtime $before -> $after)" WRONG
		else
			say "refuse $name" "with the lock held it refused, no image and no file made" PASS
		fi
		drop_images "$OUT/refuse-$name.left"
	done
	rmdir "$LOCK" && HOLDING=""
fi

# ── tools ─────────────────────────────────────────────────────────────
if wanted tools; then
	stop_tool() {	# NAME COMMAND...
		local name=$1
		shift
		tmp_mark
		"$@" > "$OUT/tool-$name.out" 2>&1 &
		P=$!
		STARTED+=("$P")
		if ! q=$(first_qemu_of "$P"); then
			wait "$P"
			say "tool $name" "it never started its qemu (exit $?, $OUT/tool-$name.out)" "NOT ASKED"
			tmp_left > /dev/null
			return
		fi
		sleep 2
		if qemu_gone_before "$q" "tool $name"; then
			ended_within "$P" 30 || kill -KILL "$P" 2>/dev/null
			wait "$P" 2>/dev/null
			tmp_left > /dev/null
			return
		fi
		kill -s TERM "$P"
		went_on=""
		ended_within "$P" 30 || { kill -KILL "$P" 2>/dev/null; went_on="; it WENT ON for 30 s"; }
		wait "$P"
		rc=$?
		sleep 0.5
		left="$went_on$(leftovers "$q")$(stop_said "$name" "$OUT/tool-$name.out")"
		if [ -n "$left" ]; then
			say "tool $name" "sent SIGTERM with its qemu (pid $q) up, it exited $rc$left" WRONG
		else
			say "tool $name" "sent SIGTERM with its qemu (pid $q) up, it exited $rc, its qemu gone, the lock given back and nothing left in /tmp" PASS
		fi
	}
	for t in "${TOOLS[@]:1}"; do
		# shellcheck disable=SC2086
		stop_tool "$(basename "${t%% *}")" python3 "$REPO"/$t "${KVM[@]}"
	done
	for t in "${SHTOOLS[@]}"; do
		sh_tool "$t" "$OUT/tool-$t.left"
		stop_tool "$t" "${CMD[@]}"
		drop_images "$OUT/tool-$t.left"
	done
fi

# ── noqemu ────────────────────────────────────────────────────────────
# #1120: boot-log-disk-x86_64.sh read a qemu that did not start as a boot whose
# lines were not there, WRONG three times over, and the debugger's scripts as a
# kernel that had not stayed up, or a prompt that had not opened.  Each is given
# one that says a line and exits 1.
if wanted noqemu; then
	no_qemu "$OUT/noqemu-bin"
	for name in "${SHTOOLS[@]}"; do
		sh_tool "$name" "$OUT/noqemu-$name.left"
		tmp_mark
		PATH="$OUT/noqemu-bin:$PATH" timeout 300 "${CMD[@]}" > "$OUT/noqemu-$name.out" 2>&1
		rc=$?
		left=$(tmp_left)
		if [ "$rc" = 2 ] && [ -z "$left" ] &&
		   grep -q 'qemu ended by itself, exit 1, and nothing was asked: qemu-system-x86_64: a stand-in' "$OUT/noqemu-$name.out"; then
			say "noqemu $name" "over a qemu that does not start: exit 2, saying so" PASS
		elif [ "$rc" = 2 ] && [ -z "$left" ]; then
			say "noqemu $name" "it never came to its qemu: $(tail -n 1 "$OUT/noqemu-$name.out" | cut -c1-150) ($OUT/noqemu-$name.out)" "NOT ASKED"
		else
			say "noqemu $name" "over a qemu that does not start: exit $rc, $(tail -n 1 "$OUT/noqemu-$name.out" | cut -c1-150)$left ($OUT/noqemu-$name.out)" WRONG
		fi
		drop_images "$OUT/noqemu-$name.left"
	done
fi

# ── endstop ───────────────────────────────────────────────────────────
# #1016: a run that ended by itself is giving its lock back when a TERM comes.
# give_back() ignores TERM, HUP and INT while it runs (#801), and for a run
# that was not stopped it is the only guard: _stop()'s ignoring comes with a
# stop, and no check sent a signal there.  The window is milliseconds:
# ablations/801-widen-run-lock-give-back.patch holds give_back() open a
# second and says so, and the signal goes then; without it the signal cannot
# be timed, and the check says it did not ask.  rip-sample.py, which ends by
# itself after --seconds.
if wanted endstop; then
	name=rip-sample.py
	who=${name%.py}
	tmp_mark
	python3 "$REPO/scripts/$name" --entry "$ENTRY" --build "$BUILD" --seconds 3 \
		"${KVM[@]}" > "$OUT/endstop.out" 2>&1 &
	P=$!
	STARTED+=("$P")
	if ! q=$(first_qemu_of "$P"); then
		wait "$P"
		say "endstop $name" "it never started its qemu (exit $?, $OUT/endstop.out)" "NOT ASKED"
		tmp_left > /dev/null
	else
		held=""
		for i in $(seq 1 2400); do
			grep -q "^$who: #801 widen: give_back() held" "$OUT/endstop.out" 2>/dev/null &&
				{ held=1; break; }
			kill -0 "$P" 2>/dev/null || break
			sleep 0.05
		done
		if [ -z "$held" ]; then
			ended_within "$P" 120 || kill -KILL "$P" 2>/dev/null
			wait "$P"
			rc=$?
			sleep 0.5
			left=$(leftovers "$q")
			if [ -n "$left" ]; then
				say "endstop $name" "it ended by itself, exit $rc$left" WRONG
			else
				say "endstop $name" "it ended by itself, exit $rc, and gave its lock back before a signal could be timed there: ablations/801-widen-run-lock-give-back.patch holds give_back() open" "NOT ASKED"
			fi
		else
			kill -s TERM "$P"
			ended_within "$P" 30 || kill -KILL "$P" 2>/dev/null
			wait "$P"
			rc=$?
			sleep 0.5
			left=$(leftovers "$q")
			if grep -q "^$who: stopped by SIG" "$OUT/endstop.out"; then
				left="$left; it took the signal: $(grep "^$who: stopped by SIG" "$OUT/endstop.out" | paste -sd' ' -)"
			fi
			if [ -n "$left" ]; then
				say "endstop $name" "sent SIGTERM while it gave its lock back, having ended by itself, it exited $rc$left" WRONG
			else
				say "endstop $name" "sent SIGTERM while it gave its lock back, having ended by itself, it exited $rc, took no signal, its qemu gone, the lock given back and nothing left in /tmp" PASS
			fi
		fi
	fi
fi

# ── orphan ────────────────────────────────────────────────────────────
if wanted orphan; then
	run_harness orphan-killed "${PAUSED[@]}"
	if ! q=$(first_qemu_of "$RUN"); then
		wait "$RUN"
		say orphan "the run never started its qemu (exit $?)" "NOT ASKED"
	else
		sleep 2
		kill -KILL "$RUN"
		wait "$RUN" 2>/dev/null
		# The lock dies with no one to give it back: cleared here, as by hand.
		[ -d "$LOCK" ] && rmdir "$LOCK"
		run_harness orphan-next
		wait "$RUN"
		rc=$?
		if ! kill -0 "$q" 2>/dev/null; then
			say orphan "the qemu (pid $q) of a run killed with SIGKILL was gone before the next run named it" "NOT ASKED"
		elif grep -q "^  other qemu:   at the start and at the end, pid $q: " "$OUT/orphan-next.log"; then
			say orphan "the qemu (pid $q) a run killed with SIGKILL left is named by the next run (exit $rc), at the start and at the end" PASS
		else
			say orphan "the qemu (pid $q) a run killed with SIGKILL left is NOT NAMED by the next run (exit $rc): $(grep '^  other qemu:' "$OUT/orphan-next.log" | head -n 2 | tr '\n' ' ')" WRONG
		fi
		kill -KILL "$q" 2>/dev/null
	fi
fi

# ── killed ────────────────────────────────────────────────────────────
if wanted killed; then
	t=${TOOLS[2]}		# char-roundtrip.py, one of the four run_lock.py serves
	name=$(basename "${t%% *}")
	tmp_mark
	# shellcheck disable=SC2086
	python3 "$REPO"/$t "${KVM[@]}" > "$OUT/killed-$name.out" 2>&1 &
	P=$!
	STARTED+=("$P")
	if ! q=$(first_qemu_of "$P"); then
		wait "$P"
		say "killed $name" "it never started its qemu (exit $?)" "NOT ASKED"
		tmp_left > /dev/null
	else
		sleep 2
		kill -KILL "$P"
		wait "$P" 2>/dev/null
		sleep 0.5
		lock="the lock it could not give back is there"
		[ -d "$LOCK" ] || lock="and the lock is GONE, which nothing killed with SIGKILL can have done"
		[ -d "$LOCK" ] && rmdir "$LOCK"
		# #1016: its files are as much left as the lock, and as rightly:
		# cleared away, not judged.
		tmp_left > /dev/null
		if kill -0 "$q" 2>/dev/null; then
			say "killed $name" "killed with SIGKILL, its qemu (pid $q) is STILL RUNNING; $lock" WRONG
			kill -KILL "$q" 2>/dev/null
		else
			say "killed $name" "killed with SIGKILL, its qemu (pid $q) went with it; $lock" PASS
		fi
	fi
fi

# ── unitstop ──────────────────────────────────────────────────────────
# #801: each stopped the way a campaign started with systemd-run is -- a
# script with no trap runs it in a transient user unit, so the unit's main
# process dies on the first SIGTERM and systemd signals what is left of the
# unit again.  On 31 October run-x86_64.sh's trap was in the middle of giving
# its lock back when the second one came, and the next run refused to start
# until the directory was removed by hand.
unit_qemu() {	# UNIT: the qemu in the unit's control group
	local cg p
	cg=$(systemctl --user show -p ControlGroup --value "$1" 2>/dev/null)
	[ -n "$cg" ] || return 1
	for p in $(cat "/sys/fs/cgroup$cg/cgroup.procs" 2>/dev/null); do
		case $(cat "/proc/$p/comm" 2>/dev/null) in
		qemu-system*)	echo "$p"; return 0 ;;
		esac
	done
	return 1
}
if wanted unitstop; then
	if ! systemctl --user show-environment > /dev/null 2>&1; then
		say unitstop "no systemd user manager to start a unit under" "NOT ASKED"
	else
		for t in "${TOOLS[@]}"; do
			name=$(basename "${t%% *}")
			case $name in
			*.py)	# shellcheck disable=SC2086
				cmd=(python3 "$REPO"/$t "${KVM[@]}") ;;
			*)	cmd=("$REPO/scripts/run-x86_64.sh" "${KVM[@]}" --entry "$ENTRY" 120 "${PAUSED[@]}") ;;
			esac
			U=uros-lifecycle-unitstop-$$-$name
			tmp_mark
			# Two commands, so that bash cannot exec the tool in its own
			# place: the wrapper stays the unit's main process.
			systemd-run --user --quiet --collect --unit="$U" \
				--setenv=UROS_BUILD_DIR="$BUILD" \
				--setenv=UROS_X86_64_LOG="$OUT/unitstop-$name.log" \
				--setenv=LIFECYCLE_OUT="$OUT/unitstop-$name.out" \
				/bin/bash -c '"$@" > "$LIFECYCLE_OUT" 2>&1; echo "lifecycle: it ended on its own, status $?" >> "$LIFECYCLE_OUT"' \
				bash "${cmd[@]}"
			q=""
			for i in $(seq 1 900); do
				q=$(unit_qemu "$U") && break
				systemctl --user is-active --quiet "$U" || break
				sleep 0.1
			done
			if [ -z "$q" ]; then
				systemctl --user stop "$U" 2>/dev/null
				say "unitstop $name" "it never started its qemu under a unit ($OUT/unitstop-$name.out)" "NOT ASKED"
				tmp_left > /dev/null
				continue
			fi
			sleep 2
			if qemu_gone_before "$q" "unitstop $name"; then
				systemctl --user stop "$U" 2>/dev/null
				tmp_left > /dev/null
				continue
			fi
			systemctl --user stop "$U"
			for i in $(seq 1 300); do
				systemctl --user is-active --quiet "$U" || break
				sleep 0.1
			done
			sleep 0.5
			left=$(leftovers "$q")$(stop_said "$name" "$OUT/unitstop-$name.out")
			if [ "$name" = run-x86_64.sh ] &&
			   ! grep -q "^run-x86_64.sh: stopped by SIG" "$OUT/unitstop-$name.out"; then
				left="$left; it never said it was stopped: its output ends $(tail -n 1 "$OUT/unitstop-$name.out")"
			fi
			if [ -n "$left" ]; then
				say "unitstop $name" "its unit stopped with its qemu (pid $q) up$left" WRONG
			else
				say "unitstop $name" "its unit stopped with its qemu (pid $q) up, its qemu gone, the lock given back and nothing left in /tmp" PASS
			fi
		done
	fi
fi

# ── mtstop ────────────────────────────────────────────────────────────
# #951: the merge test, sent SIGTERM during a boot, passes it on to the boot,
# says so of that boot in a verdict line whose result is "stopped", says where
# it stopped, prints its total and ends by the signal, the boot's qemu gone
# and the lock given back.  ci/job.sh stops it so at a campaign job's time,
# because GitHub's own limit stops only the step's shell.  The merge test
# gives run-x86_64.sh only its list's options, so its boot cannot be held at
# -S: it boots entry 1, its shortest line judged by the harness, and the
# signal goes as soon as that boot's qemu is there; a boot that ended first
# makes the check one that could not be posed.  #1118: and its summary, beside
# the total, says #839's verdict, which the run's exit counts.
if wanted mtstop; then
	acc=tcg
	[ ${#KVM[@]} = 0 ] || acc=kvm
	rm -rf "$OUT/mtstop" "$OUT/mtstop.ended" "$OUT/mtstop.ended.pid"
	python3 -I "$REPO/scripts/ended-by.py" "$OUT/mtstop.ended" -- \
		"$REPO/scripts/merge-test-x86_64.sh" -a "$acc" -e 1 -o "$OUT/mtstop" \
		> "$OUT/mtstop.out" 2>&1 &
	JOB=$!
	for i in $(seq 1 100); do
		[ -s "$OUT/mtstop.ended.pid" ] && break
		sleep 0.05
	done
	MT=$(cat "$OUT/mtstop.ended.pid" 2>/dev/null)
	STARTED+=(${MT:+"$MT"} "$JOB")
	# Its boot, after the lists and the patches are asked: run-x86_64.sh, the
	# merge test's child, and that run's qemu.
	r="" q=""
	[ -n "$MT" ] && r=$(child_named "$MT" run-x86_64.sh 300) && q=$(first_qemu_of "$r")
	if [ -z "$q" ]; then
		ended_within "$JOB" 300 || kill -KILL "$MT" 2>/dev/null
		wait "$JOB" 2>/dev/null
		say mtstop "the merge test never started its boot's qemu (it ended by $(cat "$OUT/mtstop.ended" 2>/dev/null || echo 'nothing said'), $OUT/mtstop.out)" "NOT ASKED"
	elif qemu_gone_before "$q" mtstop; then
		ended_within "$JOB" 300 || kill -KILL "$MT" 2>/dev/null
		wait "$JOB" 2>/dev/null
	else
		kill -s TERM "$MT"
		if ! ended_within "$MT" 30; then
			kill -KILL "$MT" 2>/dev/null
			wait "$JOB" 2>/dev/null
			say mtstop "the merge test WENT ON for 30 s after SIGTERM$(leftovers "$q")" WRONG
		else
			wait "$JOB"
			ended=$(cat "$OUT/mtstop.ended" 2>/dev/null)
			left=$(leftovers "$q")
			grep -aqE "^merge-test: entry 1 $acc -smp [0-9]+ -- stopped \(" "$OUT/mtstop.out" ||
				left="$left; no line says its boot was stopped"
			grep -aq '^merge-test: stopped by SIGTERM at boot 1 of 1$' "$OUT/mtstop.out" ||
				left="$left; it did not say it stopped at boot 1 of 1: $(grep -a '^merge-test: stopped' "$OUT/mtstop.out" || echo 'it said nothing of it')"
			grep -aqE '^merge-test: [0-9]+ wrong$' "$OUT/mtstop.out" ||
				left="$left; it printed no total"
			# #1118: and its summary says #839's verdict, which its exit
			# counts: a run could end "0 wrong" and exit 1.
			awk '/^merge-test: [0-9]+ where the debug registers came back/ { s = 1; w = 0 }
			     s && /^merge-test: self-tests: / { w = 1 }
			     s && /^merge-test: [0-9]+ wrong$/ { found = w }
			     END { exit !found }' "$OUT/mtstop.out" ||
				left="$left; its summary did not say #839's verdict"
			[ "$ended" = "signal $(kill -l TERM)" ] ||
				left="$left; it ended by ${ended:-nothing said}, not by the signal"
			if [ -n "$left" ]; then
				say mtstop "sent SIGTERM with its boot's qemu (pid $q) up$left" WRONG
			else
				say mtstop "sent SIGTERM with its boot's qemu (pid $q) up, it said that boot was stopped and where it stopped, printed its total and ended by the signal, the qemu gone and the lock given back" PASS
			fi
		fi
	fi
fi

# ── abstop ────────────────────────────────────────────────────────────
# #951: ablate.sh, sent SIGTERM during a boot, passes it on to the boot,
# writes that boot's row with the verdict "stopped", says where it stopped and
# what its boots said, removes its worktrees and ends by the signal, the
# boot's qemu gone and the lock given back -- how ci/job.sh stops an A/B or a
# sweep at a campaign job's time.  Its patch is a probe written here, which
# changes a line of ablations/README.md and so nothing that is built, and its
# Run: line boots entry 6 paused: the boot is under way until the signal
# comes, or its 120 s of silence run out.  One arm, two boots, so that the
# run is stopped at the first of two.
if wanted abstop; then
	acc=tcg
	[ ${#KVM[@]} = 0 ] || acc=kvm
	mkdir -p "$OUT/abstop-dir"
	# The probe: ablations/README.md with one line more, its paths the tree's.
	cp "$REPO/ablations/README.md" "$OUT/abstop-readme.new"
	echo "abstop probe of $(date '+%F %T')" >> "$OUT/abstop-readme.new"
	{
		printf '%s\n' 'Kind: ablation' 'Issue: #951' \
			"Takes out: nothing -- harness-lifecycle-check.sh's probe for abstop, which stops this run in its first boot" \
			"Run: --entry $ENTRY 120 ${PAUSED[*]}" \
			'Expect: a line no boot prints, since the boot is stopped before it ends' ''
		diff -u --label a/ablations/README.md --label b/ablations/README.md \
			"$REPO/ablations/README.md" "$OUT/abstop-readme.new" |
			sed '1i diff --git a/ablations/README.md b/ablations/README.md'
	} > "$OUT/abstop.patch"
	rm -f "$OUT/abstop-readme.new" "$OUT/abstop.ended" "$OUT/abstop.ended.pid"
	UROS_ABLATE_DIR="$OUT/abstop-dir" UROS_ABLATE_REF_BUILD="$BUILD" \
		python3 -I "$REPO/scripts/ended-by.py" "$OUT/abstop.ended" -- \
		"$REPO/scripts/ablate.sh" --boots 2 --accel "$acc" "$OUT/abstop.patch" \
		> "$OUT/abstop.out" 2>&1 &
	JOB=$!
	for i in $(seq 1 100); do
		[ -s "$OUT/abstop.ended.pid" ] && break
		sleep 0.05
	done
	AB=$(cat "$OUT/abstop.ended.pid" 2>/dev/null)
	STARTED+=(${AB:+"$AB"} "$JOB")
	# Its first boot, once the arm is built: run-x86_64.sh, ablate.sh's
	# child, and that run's qemu.
	r="" q=""
	[ -n "$AB" ] && r=$(child_named "$AB" run-x86_64.sh 900) && q=$(first_qemu_of "$r")
	if [ -z "$q" ]; then
		ended_within "$JOB" 300 || kill -KILL "$AB" 2>/dev/null
		wait "$JOB" 2>/dev/null
		say abstop "ablate.sh never started its boot's qemu (it ended by $(cat "$OUT/abstop.ended" 2>/dev/null || echo 'nothing said'), $OUT/abstop.out)" "NOT ASKED"
	else
		sleep 1
		kill -s TERM "$AB"
		if ! ended_within "$AB" 30; then
			kill -KILL "$AB" 2>/dev/null
			wait "$JOB" 2>/dev/null
			say abstop "ablate.sh WENT ON for 30 s after SIGTERM$(leftovers "$q")" WRONG
		else
			wait "$JOB"
			ended=$(cat "$OUT/abstop.ended" 2>/dev/null)
			left=$(leftovers "$q")
			run=$(ls -d "$OUT/abstop-dir/runs/"*/ 2>/dev/null | tail -n 1)
			grep -aq ",ablated,1,$acc,.*,stopped," "$OUT/abstop-dir/ablate.csv" 2>/dev/null ||
				left="$left; no row of ablate.csv says its boot was stopped"
			grep -aq "^ablate: ablated, $acc, boot 1: stopped (" "$OUT/abstop.out" ||
				left="$left; no line says its boot was stopped"
			grep -aq "^ablate: stopped by SIGTERM at boot 1 of 2, ablated, $acc, boot 1$" "$OUT/abstop.out" ||
				left="$left; it did not say it stopped at boot 1 of 2: $(grep -a '^ablate: stopped' "$OUT/abstop.out" || echo 'it said nothing of it')"
			grep -aq '^ablate: ablated tree caught 0 of 0$' "$OUT/abstop.out" ||
				left="$left; it did not say what its boots said"
			[ -n "$run" ] && [ ! -d "${run}ablated" ] ||
				left="$left; its worktree is still there, ${run:-no run directory}ablated"
			[ "$ended" = "signal $(kill -l TERM)" ] ||
				left="$left; it ended by ${ended:-nothing said}, not by the signal"
			if [ -n "$left" ]; then
				say abstop "sent SIGTERM with its boot's qemu (pid $q) up$left" WRONG
			else
				say abstop "sent SIGTERM with its boot's qemu (pid $q) up, it wrote that boot's row as stopped, said where it stopped and what its boots said, removed its worktree and ended by the signal, the qemu gone and the lock given back" PASS
			fi
		fi
	fi
	# An ablate.sh this check had to kill could not remove its worktree, and
	# the check does, once the verdict is said.
	for w in "$OUT"/abstop-dir/runs/*/ablated; do
		[ -d "$w" ] && git -C "$REPO" worktree remove --force "$w" 2>/dev/null
	done
	git -C "$REPO" worktree prune 2>/dev/null
fi

# ── jobstop ───────────────────────────────────────────────────────────
# #951: ci/job.sh, sent SIGTERM during a boot of its merge test's, passes it on
# to the merge test, which stops that boot, and writes in job.txt where it
# stopped -- "stopped: by SIGTERM from outside, ..., in round 1, at boot 1 of
# 2: entry 1 ..." -- the boot's row as stopped and its logs in stopped/r1/,
# and exits 3, the boot's qemu gone and the lock given back: what a cancelled
# campaign run now does, its step passing the runner's signal on.  And what an
# import says of that job, asked of it with pull-results.sh --job: "STOPPED
# SHORT, by SIGTERM from outside", and its merge test's line "0 boots, 0 WRONG,
# 1 stopped", which named the time limit as the cause of every stop, a cancel's
# too, until #951 had it name none.  job.sh runs
# with this build, configured again from the preset, which leaves a configured
# build as it is, and built; it asks whether the patches apply, and its merge
# test boots entries 1 and 5.  The signal goes as soon as entry 1's qemu is
# there, under KVM a few seconds before that boot ends by itself.
if wanted jobstop; then
	acc=tcg
	[ ${#KVM[@]} = 0 ] || acc=kvm
	rm -rf "$OUT/jobstop" "$OUT/jobstop.ended" "$OUT/jobstop.ended.pid"
	python3 -I "$REPO/scripts/ended-by.py" "$OUT/jobstop.ended" -- \
		"$REPO/scripts/ci/job.sh" --no-install --entries "1 5" --accel "$acc" --rounds 1 \
		--out "$OUT/jobstop" > "$OUT/jobstop.out" 2>&1 &
	JOB=$!
	for i in $(seq 1 100); do
		[ -s "$OUT/jobstop.ended.pid" ] && break
		sleep 0.05
	done
	JS=$(cat "$OUT/jobstop.ended.pid" 2>/dev/null)
	STARTED+=(${JS:+"$JS"} "$JOB")
	# Its merge test, whose command name the kernel cuts to fifteen
	# characters, that one's run-x86_64.sh, and its qemu.  job.sh asks the
	# merge test -L before it builds, a child of the same name that boots
	# nothing and is gone within a second: one found is asked for a
	# run-x86_64.sh child, and gone without one, looked for again.  Found
	# once and taken for the merge test, it made the check NOT ASKED in 4
	# boots of 4 of an A/B on omen.
	m="" r="" q=""
	while [ -n "$JS" ] && kill -0 "$JS" 2>/dev/null; do
		m=$(child_named "$JS" merge-test-x86_ 600) || break
		r=$(child_named "$m" run-x86_64.sh 300) && break
	done
	[ -n "$r" ] && q=$(first_qemu_of "$r")
	if [ -z "$q" ]; then
		ended_within "$JOB" 300 || kill -KILL "$JS" 2>/dev/null
		wait "$JOB" 2>/dev/null
		say jobstop "job.sh's merge test never started a boot's qemu (job.sh ended by $(cat "$OUT/jobstop.ended" 2>/dev/null || echo 'nothing said'), $OUT/jobstop.out)" "NOT ASKED"
	elif qemu_gone_before "$q" jobstop; then
		ended_within "$JOB" 300 || kill -KILL "$JS" 2>/dev/null
		wait "$JOB" 2>/dev/null
	else
		kill -s TERM "$JS"
		if ! ended_within "$JS" 30; then
			kill -KILL "$JS" 2>/dev/null
			[ -n "$m" ] && kill -KILL "$m" 2>/dev/null
			wait "$JOB" 2>/dev/null
			say jobstop "job.sh WENT ON for 30 s after SIGTERM$(leftovers "$q")" WRONG
		else
			wait "$JOB"
			ended=$(cat "$OUT/jobstop.ended" 2>/dev/null)
			left=$(leftovers "$q")
			grep -aqE "^stopped:  by SIGTERM from outside, .*, in round 1, at boot 1 of 2: entry 1 $acc -smp [0-9]+, .*: stopped/r1/e1-$acc[0-9]+-full.log$" \
				"$OUT/jobstop/job.txt" 2>/dev/null ||
				left="$left; job.txt does not say it stopped at boot 1 of 2 and which boot it was: $(grep -a '^stopped:' "$OUT/jobstop/job.txt" 2>/dev/null || echo 'it has no stopped: line')"
			grep -aqE ",$acc,1,[0-9;]+,,stopped \(" "$OUT/jobstop/boots.csv" 2>/dev/null ||
				left="$left; no row of boots.csv says its boot was stopped"
			ls "$OUT"/jobstop/stopped/r1/e1-"$acc"*-full.log > /dev/null 2>&1 ||
				left="$left; the stopped boot's log is not in stopped/r1/"
			[ "$ended" = "exit 3" ] ||
				left="$left; it ended by ${ended:-nothing said}, not exit 3"
			said=$("$REPO/scripts/ci/pull-results.sh" --job "$OUT/jobstop" 2>&1)
			grep -qF "pull-results: here: job $OUT/jobstop STOPPED SHORT, by SIGTERM from outside, " <<< "$said" ||
				left="$left; pull-results.sh --job did not say it stopped short by SIGTERM from outside: $(sed -n 1p <<< "$said")"
			grep -qF "pull-results: here: job $OUT/jobstop: 1 job(s), 0 boots, 0 WRONG, 1 stopped; " <<< "$said" ||
				left="$left; pull-results.sh --job did not count its boot as stopped and nothing more: $(sed -n 2p <<< "$said")"
			if [ -n "$left" ]; then
				say jobstop "sent SIGTERM with its merge test's qemu (pid $q) up$left" WRONG
			else
				say jobstop "sent SIGTERM with its merge test's qemu (pid $q) up, it wrote in job.txt where it stopped and the boot it stopped, that boot's row and logs, and exited 3, the qemu gone and the lock given back; pull-results.sh --job says it stopped short by SIGTERM from outside, its boot counted as stopped and nothing more" PASS
			fi
		fi
	fi
fi

# ── jobfail ───────────────────────────────────────────────────────────
# #951: ci/job.sh, whose configure fails once job.txt is begun, writes why in
# it -- "failed:   the configure failed: configure.log" -- and exits 3; and
# pull-results.sh --job says of it "FAILED: the configure failed:
# configure.log; 0 boots of the 2 planned".  The Ubuntu jobs of 18/11, whose
# build failed, ended with their reason on stderr alone, and pull-results.sh
# said of them that they were cut off before writing their summary.  The
# configure is made to fail in a build directory of the check's own, whose
# cache names another source tree: cmake refuses it at once, saying it "does
# not match the source", and nothing is built or booted.  A log that does not
# say so is a configure that failed for another reason, or did not fail, and
# the check was not posed.
if wanted jobfail; then
	rm -rf "$OUT/jobfail" "$OUT/jobfail-build" "$OUT/jobfail.ended" "$OUT/jobfail.ended.pid"
	mkdir -p "$OUT/jobfail-build"
	echo "CMAKE_HOME_DIRECTORY:INTERNAL=/nonexistent/jobfail" > "$OUT/jobfail-build/CMakeCache.txt"
	UROS_BUILD_DIR=$OUT/jobfail-build CAMPAIGN_KIND=nightly GITHUB_RUN_ATTEMPT=2 \
		python3 -I "$REPO/scripts/ended-by.py" "$OUT/jobfail.ended" -- \
		"$REPO/scripts/ci/job.sh" --no-install --entries "1 5" --accel tcg --rounds 1 \
		--out "$OUT/jobfail" > "$OUT/jobfail.out" 2>&1 &
	JOB=$!
	for i in $(seq 1 100); do
		[ -s "$OUT/jobfail.ended.pid" ] && break
		sleep 0.05
	done
	JS=$(cat "$OUT/jobfail.ended.pid" 2>/dev/null)
	STARTED+=(${JS:+"$JS"} "$JOB")
	if ! ended_within "$JOB" 120; then
		kill -s TERM "$JS" 2>/dev/null
		ended_within "$JOB" 30 || kill -KILL "$JS" 2>/dev/null
		wait "$JOB" 2>/dev/null
		say jobfail "job.sh had not ended 120 s after it started: its configure did not fail as it was made to ($OUT/jobfail.out)" "NOT ASKED"
	else
		wait "$JOB"
		ended=$(cat "$OUT/jobfail.ended" 2>/dev/null)
		if ! grep -aq "does not match the source" "$OUT/jobfail/configure.log" 2>/dev/null; then
			say jobfail "its configure did not fail as it was made to: no configure.log says the cache \"does not match the source\" (job.sh ended by ${ended:-nothing said}, $OUT/jobfail.out)" "NOT ASKED"
		else
			left=""
			grep -aqxF "failed:   the configure failed: configure.log" "$OUT/jobfail/job.txt" 2>/dev/null ||
				left="$left; job.txt does not say why it ended: $(grep -a '^failed:' "$OUT/jobfail/job.txt" 2>/dev/null || echo "it has no failed: line, and its last is: $(tail -n 1 "$OUT/jobfail/job.txt" 2>/dev/null)")"
			[ "$ended" = "exit 3" ] ||
				left="$left; it ended by ${ended:-nothing said}, not exit 3"
			# #961: the kind of run it was given, which tells pull-results.sh
			# the nightly from a dispatch started by hand.
			grep -aqxF "kind:     nightly" "$OUT/jobfail/job.txt" 2>/dev/null ||
				left="$left; job.txt does not say it was a nightly job, which CAMPAIGN_KIND said: $(grep -a '^kind:' "$OUT/jobfail/job.txt" 2>/dev/null || echo 'it has no kind: line')"
			# #975: and which attempt of its run it was.
			grep -aq '^run:      .*, job .*, attempt 2$' "$OUT/jobfail/job.txt" 2>/dev/null ||
				left="$left; job.txt does not say it was a second attempt, which GITHUB_RUN_ATTEMPT said: $(grep -a '^run:' "$OUT/jobfail/job.txt" 2>/dev/null || echo 'it has no run: line')"
			said=$("$REPO/scripts/ci/pull-results.sh" --job "$OUT/jobfail" 2>&1)
			grep -qxF "pull-results: here: job $OUT/jobfail FAILED: the configure failed: configure.log; 0 boots of the 2 planned" <<< "$said" ||
				left="$left; pull-results.sh --job said: $(sed -n 1p <<< "$said")"
			if [ -n "$left" ]; then
				say jobfail "its configure failed$left" WRONG
			else
				say jobfail "its configure failed, job.txt says so in its failed: line and that it was a nightly job's second attempt, job.sh exited 3, and pull-results.sh --job says it FAILED, and why, with 0 boots of the 2 planned" PASS
			fi
		fi
	fi
fi

# ── jobnokvm ──────────────────────────────────────────────────────────
# #961: ci/pull-results.sh says a job of a run on GitHub that could not open
# /dev/kvm as a fault, on a line of its own: the nightly's jobs from 11/11 to
# 18/11 ran every boot under TCG alone, and the only sign of it was a word at
# the end of a line.  Three job directories are made here as an artifact would
# hold them, job.txt and the header of the rows, and nothing is booted: one of
# run 4242424242 whose /dev/kvm could not be opened, which must be said as a
# fault; one of the same run whose /dev/kvm could, and one run here, "run:
# local", whose could not -- of which nothing of the kind may be said.  A
# guard that also fired for those two would be no guard.
if wanted jobnokvm; then
	left=""
	for c in "4242424242:cannot be opened:fault" "4242424242:can be opened:none" "local:cannot be opened:none"; do
		run=${c%%:*}; rest=${c#*:}; k=${rest%%:*}; want=${rest#*:}
		d=$OUT/jobnokvm-$run-${k// /-}
		rm -rf "$d"
		mkdir -p "$d"
		printf '%s\n' "tree:     00000000" "run:      $run, job 1-arch" \
			"kvm:      /dev/kvm $k; accelerators: tcg" \
			"plan:     2 boots, 1 round(s) of 2" "boots:    0" > "$d/job.txt"
		echo "date,time,run_id,job,round,tree,cpu_model,mhz,accel,entry,smp,opt,verdict,log" > "$d/boots.csv"
		said=$("$REPO/scripts/ci/pull-results.sh" --job "$d" 2>&1)
		line="pull-results: here: job $d BOOTED WITHOUT KVM, a fault: its /dev/kvm could not be opened, and every boot ran under TCG alone"
		if [ "$want" = fault ]; then
			grep -qxF "$line" <<< "$said" ||
				left="$left; of run $run's job whose /dev/kvm $k it said: $(tr '\n' '|' <<< "$said")"
		elif grep -q "WITHOUT KVM" <<< "$said"; then
			left="$left; of the job of run $run whose /dev/kvm $k it said a fault: $(grep 'WITHOUT KVM' <<< "$said")"
		fi
	done
	if [ -n "$left" ]; then
		say jobnokvm "pull-results.sh --job${left}" WRONG
	else
		say jobnokvm "pull-results.sh --job says the job of run 4242424242 that could not open /dev/kvm BOOTED WITHOUT KVM, a fault, and nothing of the kind of the one that could, nor of a job run here" PASS
	fi
fi

# ── deafqemu ──────────────────────────────────────────────────────────
# #984: a qemu told to go that does not go.  In the sweep of 22/11,
# 807-pmap-enter-takes-the-leaf's guest ran on in one processor after its
# panic under TCG: run-x86_64.sh sent its qemu TERM, qemu said "terminating on
# signal 15" and never ended, and the wait for it, which had no bound, took the
# job's last 2 h 39 min and its last 23 patches.  A stand-in in front of the
# real qemu on PATH does what that one did: it says so, and stays.  The run
# must end anyway: at its own end, after 10 s of silence, and sent TERM with
# its qemu up -- the trap's kill, which ablate.sh, stopped at a job's time
# limit, waited 180 s for in vain.
if wanted deafqemu; then
	DEAF=$OUT/deafqemu-bin
	mkdir -p "$DEAF"
	cat > "$DEAF/qemu-system-x86_64" <<'DEAFEOF'
#!/bin/bash
# A qemu that does not go when told to (#984): on SIGTERM it says what qemu
# says, and stays.
trap 'echo "qemu-system-x86_64: terminating on signal 15" >&2' TERM
while :; do sleep 1 & wait $!; done
DEAFEOF
	chmod +x "$DEAF/qemu-system-x86_64"
	KEPT_PATH=$PATH
	PATH=$DEAF:$PATH
	UROS_X86_64_LOG="$OUT/deaf-end.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
		--entry "$ENTRY" 10 > "$OUT/deaf-end.out" 2>&1 &
	RUN=$!
	STARTED+=("$RUN")
	if ! q=$(first_qemu_of "$RUN"); then
		wait "$RUN"
		say "deafqemu end" "the run never started its qemu ($OUT/deaf-end.out)" "NOT ASKED"
	elif ! ended_within "$RUN" 120; then
		kill -KILL "$q" 2>/dev/null
		ended_within "$RUN" 30 || kill -KILL "$RUN" 2>/dev/null
		wait "$RUN" 2>/dev/null
		say "deafqemu end" "its boot over after 10 s of silence, the run WENT ON for 120 s waiting for a qemu (pid $q) that does not go on SIGTERM$(leftovers "$q")" WRONG
	else
		wait "$RUN"
		left=$(leftovers "$q")
		grep -q 'did not end [0-9]* s after SIGTERM, and was killed' "$OUT/deaf-end.out" ||
			left="$left; it did not say that its qemu was killed"
		if [ -n "$left" ]; then
			say "deafqemu end" "its boot over after 10 s of silence, with a qemu (pid $q) that does not go on SIGTERM${left}" WRONG
		else
			say "deafqemu end" "its boot over after 10 s of silence, the run ended, its qemu (pid $q), deaf to SIGTERM, killed after the bound and said so, and the lock given back" PASS
		fi
	fi
	run_harness_watched deaf-term
	if [ -z "$RUN" ] || ! q=$(first_qemu_of "$RUN"); then
		wait "$JOB"
		say "deafqemu term" "the run never started its qemu (it ended by $(cat "$OUT/deaf-term.ended" 2>/dev/null || echo 'nothing said'), $OUT/deaf-term.out)" "NOT ASKED"
	else
		sleep 2
		kill -s TERM "$RUN"
		if ! ended_within "$RUN" 60; then
			kill -KILL "$q" 2>/dev/null
			ended_within "$RUN" 30 || kill -KILL "$RUN" 2>/dev/null
			wait "$JOB" 2>/dev/null
			say "deafqemu term" "sent SIGTERM with a qemu (pid $q) up that does not go on it, the run WENT ON for 60 s$(leftovers "$q")" WRONG
		else
			wait "$JOB"
			ended=$(cat "$OUT/deaf-term.ended" 2>/dev/null)
			left=$(leftovers "$q")
			[ "$ended" = "signal $(kill -l TERM)" ] ||
				left="$left; it ended by ${ended:-nothing said}, not by signal $(kill -l TERM)"
			grep -q 'did not end [0-9]* s after SIGTERM, and was killed' "$OUT/deaf-term.out" ||
				left="$left; it did not say that its qemu was killed"
			if [ -n "$left" ]; then
				say "deafqemu term" "sent SIGTERM with a qemu (pid $q) up that does not go on it${left}" WRONG
			else
				say "deafqemu term" "sent SIGTERM with a qemu (pid $q) up that does not go on it, the run ended by the signal, its qemu killed after the bound and said so, and the lock given back" PASS
			fi
		fi
	fi
	PATH=$KEPT_PATH
fi

# ── expectcut ──────────────────────────────────────────────────────────
# #943: ablate.sh read an Expect off the raw log, and a WRONG line another
# writer had cut in two at byte 256 read NOT CAUGHT where the harness, reading
# the rejoined log, had seen it whole.  It asks scripts/ablate-match.sh now,
# and this asks that script what ablate.sh asks it, of a log written here: a
# WRONG line cut mid-word by another writer's, marked as the console marks it
# (#757: the halves rejoin byte for byte, the mark and its space taken out),
# with the Expect lying across the cut; and an Expect on no line at all, which
# a reading that matched anything would find too.
if wanted expectcut; then
	cut="$OUT/expectcut.log"
	{
		echo 'cap_test: [39] a line of its own -- ok'
		echo 'cap_test: [40] WRONG — port 16 of 80 refused with 2419 after 2000 ms: the slots o <-cut [t:ffffc00001477170]'
		echo 'proc: pid=164 zombied (task=0x2e006)'
		echo '[t:ffffc00001477170]-> f the ports given back did not come back (#743)'
		echo 'cap_test: [41] the end -- ok'
	} > "$cut"
	printf '%s\n' 'cap_test: \[40\] WRONG . port [0-9]+ of 80 refused .* the ports given back did not come back' > "$OUT/expectcut.across"
	printf '%s\n' 'cap_test: \[42\]' > "$OUT/expectcut.none"
	"$REPO/scripts/ablate-match.sh" "$cut" "$OUT/expectcut.across"
	across=$?
	"$REPO/scripts/ablate-match.sh" "$cut" "$OUT/expectcut.none"
	none=$?
	if [ $across = 2 ] || [ $none = 2 ]; then
		say expectcut "ablate-match.sh could not read the log written here or its patterns ($across, $none)" "NOT ASKED"
	elif [ $across != 0 ]; then
		say expectcut "an Expect lying across a line another writer cut in two did NOT MATCH: the log was read as it came, cut ($cut)" WRONG
	elif [ $none = 0 ]; then
		say expectcut "an Expect on no line of the log MATCHED ($cut)" WRONG
	else
		say expectcut "an Expect lying across a line another writer cut in two matched, the line rejoined, and one on no line did not" PASS
	fi
fi

# ── splitname ──────────────────────────────────────────────────────────
# #975: GCC splits a function in two, or clones it, in one build and not in the
# next, and a backtrace then has <thread_doassign.part.0+0x8b> where an Expect
# asks for <thread_doassign\+0x: 787-doassign-no-recheck read NOT CAUGHT in the
# sweep of 27/12, under TCG and under KVM, with its panic in both logs.  Asked
# of ablate-match.sh over a log written here: the plain name found where the
# line has the compiler's, one with two such names too, the compiler's name
# itself still found, and not found: a function whose name only begins as the
# line's does.
if wanted splitname; then
	split="$OUT/splitname.log"
	{
		echo '  cpu 0 backtrace (addr2line for file and line):'
		echo '    0xffffffff801e051b <thread_doassign.part.0+0x000000000000008b>'
		echo '    0xffffffff801722d7 <task_assign.constprop.0.isra.0+0x0000000000000017>'
	} > "$split"
	bad=
	while IFS='|' read -r want ere; do
		printf '%s\n' "$ere" > "$OUT/splitname.ere"
		"$REPO/scripts/ablate-match.sh" "$split" "$OUT/splitname.ere"
		got=$?
		[ $got = "$want" ] || bad="$bad; $ere answered $got and not $want"
	done <<-'EOF'
		0|<thread_doassign\+0x[0-9a-f]+>
		0|<task_assign\+0x
		0|<thread_doassign\.part\.0\+0x
		1|<thread_do\+0x
		1|<thread_assign\+0x
	EOF
	if [ -n "$bad" ]; then
		say splitname "of a backtrace with <thread_doassign.part.0+0x8b> and <task_assign.constprop.0.isra.0+0x17>${bad} (0 found, 1 not found, $split)" WRONG
	else
		say splitname "a function named by an Expect was found where the backtrace has GCC's name for a part or a clone of it, and that name too, and one whose name only begins the same was not" PASS
	fi
fi

# ── runexpect ─────────────────────────────────────────────────────────
# #1102: ablate.sh read a Run: boot's Expect in the serial log alone, and the
# harness's verdict -- "still waiting for:", "NOTHING ARRIVED for" -- is only
# in what run-x86_64.sh printed: an Expect naming it read NOT CAUGHT whatever
# the tree did, and 526-idle-restores could never be caught.  The probe, as
# abstop's, changes a line of ablations/README.md and so nothing built; its
# Run: line boots entry 6 once, one arm, and its Expect is the line the
# harness prints first on every boot, which is on no line of the log.  The
# boot is CAUGHT, and the line is absent from that boot's log, or the check
# asks nothing: a line in both would be caught by a reading of the log alone.
if wanted runexpect; then
	acc=tcg
	[ ${#KVM[@]} = 0 ] || acc=kvm
	rm -rf "$OUT/runexpect-dir"
	mkdir -p "$OUT/runexpect-dir"
	cp "$REPO/ablations/README.md" "$OUT/runexpect-readme.new"
	echo "runexpect probe of $(date '+%F %T')" >> "$OUT/runexpect-readme.new"
	{
		printf '%s\n' 'Kind: ablation' 'Issue: #1102' \
			"Takes out: nothing -- harness-lifecycle-check.sh's probe for runexpect, whose Expect is a line only run-x86_64.sh prints" \
			"Run: --entry $ENTRY 120" \
			'Expect: ^=== booting disk-x86_64\.img \(watchdog' ''
		diff -u --label a/ablations/README.md --label b/ablations/README.md \
			"$REPO/ablations/README.md" "$OUT/runexpect-readme.new" |
			sed '1i diff --git a/ablations/README.md b/ablations/README.md'
	} > "$OUT/runexpect.patch"
	rm -f "$OUT/runexpect-readme.new"
	# --whole: stopped at its line (#980), the boot would leave a log that ends
	# before the kernel's first, and the line's absence from it would say little.
	UROS_ABLATE_DIR="$OUT/runexpect-dir" UROS_ABLATE_REF_BUILD="$BUILD" \
		"$REPO/scripts/ablate.sh" --whole --boots 1 --accel "$acc" "$OUT/runexpect.patch" \
		> "$OUT/runexpect.out" 2>&1
	rc=$?
	run=$(ls -d "$OUT/runexpect-dir/runs/"*/ 2>/dev/null | tail -n 1)
	log="${run}ablated-$acc-1.log"
	said=$(sed -n "s/^ablate: ablated, $acc, boot 1: \([A-Z][A-Z ]*\) (.*/\1/p" "$OUT/runexpect.out" | head -n 1)
	if [ -z "$said" ]; then
		say runexpect "ablate.sh judged no boot (status $rc, $OUT/runexpect.out)" "NOT ASKED"
	elif [ ! -s "$log" ]; then
		say runexpect "the boot left no log to be read ($log)" "NOT ASKED"
	elif grep -aqE '^=== booting disk-x86_64\.img \(watchdog' "$log"; then
		say runexpect "the harness's first line is in the boot's log as well ($log): a reading of the log alone would catch it, and this asks nothing" "NOT ASKED"
	elif [ "$said" = CAUGHT ]; then
		say runexpect "a Run: ablation whose Expect is a line only run-x86_64.sh prints was CAUGHT, the line on no line of the boot's log" PASS
	else
		say runexpect "a Run: ablation whose Expect is a line only run-x86_64.sh prints read $said: its Expect was read in the log alone ($OUT/runexpect.out)" WRONG
	fi
	# An ablate.sh that stopped short leaves its worktree, which the check
	# removes once the verdict is said.
	for w in "$OUT"/runexpect-dir/runs/*/ablated; do
		[ -d "$w" ] && git -C "$REPO" worktree remove --force "$w" 2>/dev/null
	done
	git -C "$REPO" worktree prune 2>/dev/null
fi

# ── klogloss ───────────────────────────────────────────────────────────
# #1018: run-x86_64.sh's verdict over a log whose kernel log lost bytes on the
# way to the wire.  A boot cannot be made to lose them without changing
# char_server, so the losses are put into the log of one boot of entry 6,
# which must pass as it is -- up to three are made for one that does -- and
# the harness is asked of each log by --judge:
#   pass   one loss in the middle: NOT SEEN WHOLE, exit 4, and the loss named
#          with its line in the log;
#   fail   taskpanic_load's first line without its last, and a loss after it:
#          FAILED on that pair, exit 1, the loss named beside it; and the
#          same log without the loss fails the same way naming none, so that
#          what names it is the loss;
#   widen  the two losses ablations/762-widen-klog-loss.patch makes on
#          purpose, with its two lines: the run passes, exit 0, as the
#          widen's fixed arm must.
if wanted klogloss; then
	# A boot that fails for a reason of its own takes the question away, and
	# under TCG on a slow host the kernel's tick self-test does (#654): on
	# 01/12 one of 1018-loss-not-named's ablated boots read NOT CAUGHT for
	# "asked for 100 ticks in 200 ms and took 79".  So up to three boots, and
	# the first that passes is the one asked; what failed the others is said.
	tries=0 failed_why=""
	while [ $tries -lt 3 ]; do
		tries=$((tries + 1))
		UROS_X86_64_LOG="$OUT/klogloss.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
			--entry "$ENTRY" 120 > "$OUT/klogloss.out" 2>&1
		rc=$?
		[ $rc = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$OUT/klogloss.out" && break
		why=$(grep -m1 -A1 -e '^  FAILED' -e '^  NOT SEEN WHOLE' "$OUT/klogloss.out" | tr -s ' ' | tr '\n' ' ')
		failed_why="$failed_why${failed_why:+; }boot $tries: exit $rc, ${why:-no verdict}"
		cp "$OUT/klogloss.out" "$OUT/klogloss-$tries.out" 2>/dev/null
		rc=1
	done
	[ $rc != 0 ] || [ -z "$failed_why" ] ||
		echo "lifecycle: klogloss: the boot of entry $ENTRY passed at try $tries; before it, $failed_why"
	if [ $rc != 0 ]; then
		say klogloss "no boot of entry $ENTRY passed as it is in $tries ($failed_why), so nothing put into its log could be asked" "NOT ASKED"
	else
		loss="char_server: the kernel's log is missing 4096 bytes here -- the ring overran before they were read (#762)"
		judged() {	# NAME: --judge of OUT/NAME.log, into OUT/NAME.judge; its status in JRC
			"$REPO/scripts/run-x86_64.sh" --judge "$OUT/$1.log" > "$OUT/$1.judge" 2>&1
			JRC=$?
		}
		head_of() {	# NAME: the verdict's first line
			grep -m1 -E '^  (passed|NOT SEEN WHOLE|FAILED)' "$OUT/$1.judge" || echo "no verdict"
		}
		mid=$(( $(wc -l < "$OUT/klogloss.log") / 2 ))

		awk -v n="$mid" -v l="$loss" 'NR == n { print l } { print }' "$OUT/klogloss.log" > "$OUT/klogloss-pass.log"
		judged klogloss-pass
		if [ $JRC = 4 ] && grep -q '^  NOT SEEN WHOLE: reached the end' "$OUT/klogloss-pass.judge" &&
		   grep -qF "line $mid: $loss" "$OUT/klogloss-pass.judge"; then
			say "klogloss pass" "a loss put in at line $mid: NOT SEEN WHOLE, exit 4, the loss named at its line" PASS
		else
			say "klogloss pass" "a loss put in at line $mid: exit $JRC, $(head_of klogloss-pass) ($OUT/klogloss-pass.judge)" WRONG
		fi

		start="taskpanic_load: started"
		grep -av 'taskpanic_load: .*no load' "$OUT/klogloss.log" > "$OUT/klogloss-nopair.log"
		awk -v n="$mid" -v s="$start" 'NR == n { print s } { print }' "$OUT/klogloss-nopair.log" > "$OUT/klogloss-control.log"
		awk -v n="$mid" -v s="$start" -v l="$loss" 'NR == n { print s; print l } { print }' "$OUT/klogloss-nopair.log" > "$OUT/klogloss-fail.log"
		judged klogloss-control
		crc=$JRC
		judged klogloss-fail
		if [ $crc != 1 ] || ! grep -qF "'$start' appeared" "$OUT/klogloss-control.judge"; then
			say "klogloss fail" "the pair's first line without its last did not fail on that pair: exit $crc, $(head_of klogloss-control) ($OUT/klogloss-control.judge)" "NOT ASKED"
		elif grep -q "the kernel's log lost bytes" "$OUT/klogloss-control.judge"; then
			say "klogloss fail" "the failure with no loss in its log named one ($OUT/klogloss-control.judge)" WRONG
		elif [ $JRC = 1 ] && grep -qF "'$start' appeared" "$OUT/klogloss-fail.judge" &&
		     grep -q "the kernel's log lost bytes on the way to the wire" "$OUT/klogloss-fail.judge" &&
		     grep -qF "line $((mid + 1)): $loss" "$OUT/klogloss-fail.judge"; then
			say "klogloss fail" "taskpanic_load's first line without its last, a loss after it: FAILED on the pair, the loss named at its line; without the loss, none named" PASS
		else
			say "klogloss fail" "taskpanic_load's first line without its last, a loss after it: exit $JRC, and the loss at line $((mid + 1)) not named beside the failure ($OUT/klogloss-fail.judge)" WRONG
		fi

		awk -v n="$mid" 'NR == n {
			print "klog: the first write after the flood is refused on purpose (#762)"
			print "char_server: the kernel'"'"'s log is missing 6130 bytes here -- the ring overran before they were read (#762)"
			print "char_server: the kernel'"'"'s log is missing up to 4077 bytes here -- the tty refused the writes they were in (#762)"
			print "klog flood: done -- 320 lines, more than the ring holds (#762)"
		} { print }' "$OUT/klogloss.log" > "$OUT/klogloss-widen.log"
		judged klogloss-widen
		if [ $JRC = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$OUT/klogloss-widen.judge"; then
			say "klogloss widen" "the two losses 762-widen-klog-loss makes on purpose, with its lines: passed, exit 0" PASS
		else
			say "klogloss widen" "the two losses 762-widen-klog-loss makes on purpose, with its lines: exit $JRC, $(head_of klogloss-widen) ($OUT/klogloss-widen.judge)" WRONG
		fi
	fi
fi

# ── longline ───────────────────────────────────────────────────────────
# #802: run-x86_64.sh's verdict over a log with a line longer than the 256
# bytes within which a task's line reaches the wire whole: past them the line
# leaves the console in two holds, and another writer can land between.  The
# line is put into the log of one boot of entry 6, which must pass as it is --
# up to three are made for one that does -- and the harness is asked of each
# log by --judge:
#   task    a task's line of more than 256 bytes in the middle: FAILED, exit
#           1, the line named TOO LONG (#802) -- found by what it says, the
#           rejoined log's numbers being the verdict's;
#   kernel  lines of the kernel's own, as long: passed, exit 0, printf()
#           holding printf_lock for a whole call (scripts/long-lines.awk).
#           One that every boot prints, and the three that no boot of the
#           default kernel on a virtual machine does: the header of a dump of
#           the trap phase profile, which failed every boot of a kernel built
#           with it (#1154), and the metal's two about HWP;
#   qemu    a line of qemu's as long, among its own messages after the guest's
#           output: passed, exit 0 (#965).
if wanted longline; then
	tries=0 failed_why=""
	while [ $tries -lt 3 ]; do
		tries=$((tries + 1))
		UROS_X86_64_LOG="$OUT/longline.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
			--entry "$ENTRY" 120 > "$OUT/longline.out" 2>&1
		rc=$?
		[ $rc = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$OUT/longline.out" && break
		why=$(grep -m1 -A1 -e '^  FAILED' -e '^  NOT SEEN WHOLE' "$OUT/longline.out" | tr -s ' ' | tr '\n' ' ')
		failed_why="$failed_why${failed_why:+; }boot $tries: exit $rc, ${why:-no verdict}"
		cp "$OUT/longline.out" "$OUT/longline-$tries.out" 2>/dev/null
		rc=1
	done
	if [ $rc != 0 ]; then
		say longline "no boot of entry $ENTRY passed as it is in $tries ($failed_why), so nothing put into its log could be asked" "NOT ASKED"
	else
		mid=$(( $(wc -l < "$OUT/longline.log") / 2 ))
		pad=$(printf '%0300d' 0 | tr 0 x)
		task="cap_test: [99] a line put in by harness-lifecycle-check.sh, past the console's 256 bytes: $pad"
		for kern in "UrMach x86-64: " "syscall_profile trap " "hwp: on in " "clock: at bring-up, "; do
			echo "${kern}a line put in by harness-lifecycle-check.sh as the kernel's, past 256 bytes: $pad"
		done > "$OUT/longline-kernel.lines"
		awk -v n="$mid" -v l="$task" 'NR == n { print l } { print }' "$OUT/longline.log" > "$OUT/longline-task.log"
		sed "$((mid - 1))r $OUT/longline-kernel.lines" "$OUT/longline.log" > "$OUT/longline-kernel.log"
		"$REPO/scripts/run-x86_64.sh" --judge "$OUT/longline-task.log" > "$OUT/longline-task.judge" 2>&1
		trc=$?
		"$REPO/scripts/run-x86_64.sh" --judge "$OUT/longline-kernel.log" > "$OUT/longline-kernel.judge" 2>&1
		krc=$?
		awk -v l="qemu-system-x86_64: a line put in by harness-lifecycle-check.sh as qemu's, past 256 bytes: $pad" '
			/^=== qemu.s own messages / { own = 1 }
			/^=== run conditions / {
				if (!own)
					print "=== qemu'"'"'s own messages (its stderr, kept apart while the guest ran, #613) ==="
				print l
			}
			{ print }' "$OUT/longline.log" > "$OUT/longline-qemu.log"
		"$REPO/scripts/run-x86_64.sh" --judge "$OUT/longline-qemu.log" > "$OUT/longline-qemu.judge" 2>&1
		qrc=$?
		if [ $trc = 1 ] && grep -qE '^    TOO LONG \(#802\): line [0-9]+: [0-9]+ bytes: cap_test: \[99\] a line put in by harness-lifecycle-check' "$OUT/longline-task.judge"; then
			say "longline task" "a task's line of more than 256 bytes put in at line $mid: FAILED, exit 1, the line named TOO LONG" PASS
		else
			say "longline task" "a task's line of more than 256 bytes put in at line $mid: exit $trc, $(grep -m1 -E '^  (passed|NOT SEEN WHOLE|FAILED)' "$OUT/longline-task.judge" || echo 'no verdict'), not named TOO LONG ($OUT/longline-task.judge)" WRONG
		fi
		if [ $krc = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$OUT/longline-kernel.judge"; then
			say "longline kernel" "four lines of the kernel's as long put in at line $mid: passed, exit 0" PASS
		else
			why=$(sed -n -E "s/^ *TOO LONG \\(#802\\): line [0-9]+: [0-9]+ bytes: (.*)a line put in by .*/\"\\1\"/p" "$OUT/longline-kernel.judge" | tr '\n' ' ')
			say "longline kernel" "four lines of the kernel's as long put in at line $mid: exit $krc, $(grep -m1 -E '^  (passed|NOT SEEN WHOLE|FAILED)' "$OUT/longline-kernel.judge" || echo 'no verdict'), named TOO LONG: ${why:-none }($OUT/longline-kernel.judge)" WRONG
		fi
		if [ $qrc = 0 ] && grep -aq 'as qemu.s, past 256 bytes' "$OUT/longline-qemu.log" &&
		   grep -q '^  passed: reached the end, nothing unexplained' "$OUT/longline-qemu.judge"; then
			say "longline qemu" "a line of qemu's as long put among its own messages: passed, exit 0" PASS
		else
			say "longline qemu" "a line of qemu's as long put among its own messages: exit $qrc, $(grep -m1 -E '^  (passed|NOT SEEN WHOLE|FAILED)' "$OUT/longline-qemu.judge" || echo 'no verdict') ($OUT/longline-qemu.judge)" WRONG
		fi
	fi
fi

# ── bundleend ──────────────────────────────────────────────────────────
# #1065: a kernel self-test's summary ends only a boot whose last thing it is.
# In the sweeps of 22/11, 29/11 and 02/12 the ablated boots of
# 786-xstate-bv-unmarked, entry 14, ended five seconds in: state_test said
# `1 of 54 checks failed' before any test of the bundle had started, DONE_RE
# took the line, and all_reported, with nothing started, had nothing to wait
# for.  A stand-in in front of the real qemu on PATH prints what such a boot
# printed -- the summary first, then, BUNDLEEND_S seconds later, a test of the
# bundle started and ended and cow_test's summary -- and stays, as qemu does.
#   14  entry 14 loads bootstrap: the run goes on to cow_test's line, and ends
#       there, well before its budget;
#   6   entry 6 carries no bundle, and state_test's summary is its end: the
#       run ends there, before the bundle's lines.
# ⚠️ 25 s, and not fewer: run-x86_64.sh waits up to 10 s for qemu's monitor
# socket before it watches the log (#1040), and a stand-in makes none.  With
# the bundle's lines printed at 10 s the first look at the log found them
# already there beside the summary, and a run that takes the summary for the
# end read the bundle's end with it: the case could not tell the two apart.
BUNDLEEND_S=25
if wanted bundleend; then
	BE=$OUT/bundleend-bin
	mkdir -p "$BE"
	cat > "$BE/qemu-system-x86_64" <<BEEOF
#!/bin/bash
# A guest whose kernel self-test fails before its bundle starts (#1065).
echo "state_test: WRONG — the floating-point image did not survive the round trip through the dispatch (#408)"
echo "state_test: 1 of 54 checks failed"
sleep $BUNDLEEND_S
echo "netname_test: started"
echo "netname_test: 4 of 4 arms passed"
echo "cow_test: started"
echo "cow_test: 3 of 3 arms passed"
while :; do sleep 1 & wait \$!; done
BEEOF
	chmod +x "$BE/qemu-system-x86_64"
	KEPT_PATH=$PATH
	PATH=$BE:$PATH
	for e in 14 6; do
		t0=$(date +%s)
		UROS_X86_64_LOG="$OUT/bundleend-$e.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
			--entry "$e" 120 > "$OUT/bundleend-$e.out" 2>&1
		eval "be_secs_$e=\$(( \$(date +%s) - t0 ))"
	done
	PATH=$KEPT_PATH
	sum=$(grep -ac '^state_test: 1 of 54 checks failed' "$OUT/bundleend-14.log" 2>/dev/null)
	end14=$(grep -ac '^cow_test: 3 of 3 arms passed' "$OUT/bundleend-14.log" 2>/dev/null)
	end6=$(grep -ac '^cow_test: 3 of 3 arms passed' "$OUT/bundleend-6.log" 2>/dev/null)
	sum6=$(grep -ac '^state_test: 1 of 54 checks failed' "$OUT/bundleend-6.log" 2>/dev/null)
	if [ "${sum:-0}" = 0 ] || [ "${sum6:-0}" = 0 ]; then
		say bundleend "the stand-in's summary is not in the logs of the runs ($OUT/bundleend-14.log, $OUT/bundleend-6.log): nothing was asked of them" "NOT ASKED"
	else
		if [ "${end14:-0}" = 1 ] && [ "$be_secs_14" -lt 90 ]; then
			say "bundleend 14" "a kernel self-test's summary first, the bundle's lines $BUNDLEEND_S s later: the run went on to cow_test's line and ended there, after $be_secs_14 s" PASS
		elif [ "${end14:-0}" = 1 ]; then
			say "bundleend 14" "the run read cow_test's line and ended only after $be_secs_14 s, at a budget, not at the bundle's end ($OUT/bundleend-14.out)" WRONG
		else
			say "bundleend 14" "a kernel self-test's summary first: the run ended after $be_secs_14 s, before the bundle's lines, $BUNDLEEND_S s after it ($OUT/bundleend-14.log)" WRONG
		fi
		if [ "${end6:-0}" = 0 ]; then
			say "bundleend 6" "entry 6 carries no bundle: the run ended at the self-test's summary, after $be_secs_6 s" PASS
		else
			say "bundleend 6" "entry 6 carries no bundle, and the run went on past the self-test's summary: $be_secs_6 s, cow_test's line ${end6:-0} time(s) in its log ($OUT/bundleend-6.log)" WRONG
		fi
	fi
fi

# ── censussaid ────────────────────────────────────────────────────────
# #1115: a boot is not over before the quiet census has said its counts once.
# On 06/12 entry 41 ended before the census's first report, and passed; the
# ablation that is caught by that line was not.  A stand-in in front of the real
# qemu on PATH prints callout_test's lines and cow_test's, entry 14's end, and
# CENSUSSAID_S seconds later a report, and stays, as qemu does:
#   waits   the run goes on to the report and ends there, well before its budget;
# and that log, by --judge:
#   unsaid  without the report: FAILED, naming it;
#   halts   without it, and with a kernel test's halt: passed, since such a boot
#           has no report to say.
# And a boot that halts is not over before its console has said its last
# figures, which come after the line that ends the run (#849).  The stand-in
# halts as entry 6 does, and says them CENSUSSAID_S seconds later:
#   halting the run goes on to them and ends there;
#   cut     that log without them, by --judge: FAILED, naming them.
# ⚠️ 25 s, for bundleend's reason: with fewer the first look finds it there.
CENSUSSAID_S=25
CS_HALT='fpu_stress: halting the machine — this boot was the test (#408)'
CS_LAST='UrMach x86-64: console: over this boot the ring was handed over 1 times by the thread that printed, 0 by an idle processor, 0 on the way down; 0 writers paid for room, 0 bytes are still queued (#567)'
if wanted censussaid; then
	CS=$OUT/censussaid-bin
	mkdir -p "$CS"
	cat > "$CS/qemu-system-x86_64" <<CSEOF
#!/bin/bash
# A guest whose census reports after its tests have ended (#1115); and with
# CS_GUEST=halts one that halts, and says its console's last figures after that.
echo "UrMach x86-64: reached 32-bit multiboot entry"
echo "UrMach x86-64: entering setup_main"
echo "callout_test: starting"
echo "callout_test: 8 of 8 arms passed"
echo "startup: first thread"
echo "state_test: NOT ASKED — no calibrated TSC on this machine, so the waits below cannot be bounded (#408, #318)"
if [ "\$CS_GUEST" = halts ]; then
	echo "$CS_HALT"
	sleep $CENSUSSAID_S
	echo "$CS_LAST"
	while :; do sleep 1 & wait \$!; done
fi
echo "cow_test: started"
echo "cow_test: 3 of 3 arms passed"
sleep $CENSUSSAID_S
echo "quiet_census: passes=1 in 0 ms, peak=22 ms, resets=4040 (after 4571 idle passes of cpu 0, 1000 ms)"
while :; do sleep 1 & wait \$!; done
CSEOF
	chmod +x "$CS/qemu-system-x86_64"
	KEPT_PATH=$PATH
	PATH=$CS:$PATH
	t0=$(date +%s)
	UROS_X86_64_LOG="$OUT/censussaid.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
		--entry 14 120 > "$OUT/censussaid.out" 2>&1
	csrc=$?
	cssecs=$(( $(date +%s) - t0 ))
	t0=$(date +%s)
	CS_GUEST=halts UROS_X86_64_LOG="$OUT/censussaid-halting.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
		--entry 6 120 > "$OUT/censussaid-halting.out" 2>&1
	chrc=$?
	chsecs=$(( $(date +%s) - t0 ))
	PATH=$KEPT_PATH
	cs_head() {	# FILE: the verdict's first line
		grep -m1 -E '^  (passed|FAILED|NOT SEEN WHOLE)' "$1" || echo "no verdict"
	}
	if ! grep -aq '^cow_test: 3 of 3 arms passed' "$OUT/censussaid.log" 2>/dev/null; then
		say censussaid "the stand-in's lines are not in the run's log ($OUT/censussaid.log): nothing was asked of it" "NOT ASKED"
	else
		if [ $csrc = 0 ] && [ $cssecs -lt 90 ] && grep -aq '^quiet_census: passes=' "$OUT/censussaid.log" &&
		   grep -q '^  run end:      its end line$' "$OUT/censussaid.log"; then
			say "censussaid waits" "a census that reports $CENSUSSAID_S s after entry 14's end: the run went on to the report and ended there, after $cssecs s" PASS
		else
			say "censussaid waits" "a census that reports $CENSUSSAID_S s after entry 14's end: exit $csrc after $cssecs s, $(grep -ac '^quiet_census: passes=' "$OUT/censussaid.log") report(s) in its log, $(cs_head "$OUT/censussaid.out") ($OUT/censussaid.out)" WRONG
		fi
		grep -av '^quiet_census: ' "$OUT/censussaid.log" > "$OUT/censussaid-unsaid.log"
		sed "s/^callout_test: 8 of 8 arms passed\$/&\n$CS_HALT\n$CS_LAST/" \
			"$OUT/censussaid-unsaid.log" > "$OUT/censussaid-halts.log"
		grep -avF "$CS_LAST" "$OUT/censussaid-halts.log" > "$OUT/censussaid-cut.log"
		for c in unsaid halts cut; do
			"$REPO/scripts/run-x86_64.sh" --judge "$OUT/censussaid-$c.log" > "$OUT/censussaid-$c.judge" 2>&1
			eval "cs_rc_$c=\$?"
		done
		if [ $cs_rc_unsaid = 1 ] && grep -q "^  FAILED: 'callout_test: starting' appeared and 'quiet_census: passes=.* never did" "$OUT/censussaid-unsaid.judge"; then
			say "censussaid unsaid" "that log without the report, by --judge: FAILED, naming it" PASS
		else
			say "censussaid unsaid" "that log without the report, by --judge: exit $cs_rc_unsaid, $(cs_head "$OUT/censussaid-unsaid.judge") ($OUT/censussaid-unsaid.judge)" WRONG
		fi
		if [ $cs_rc_halts = 0 ]; then
			say "censussaid halts" "that log without the report, and with a kernel test's halt, by --judge: passed" PASS
		else
			say "censussaid halts" "that log without the report, and with a kernel test's halt, by --judge: exit $cs_rc_halts, $(cs_head "$OUT/censussaid-halts.judge") ($OUT/censussaid-halts.judge)" WRONG
		fi
		if [ $cs_rc_cut = 1 ] && grep -q "^  FAILED: 'halting the machine' appeared and 'console: over this boot the ring was handed over' never did" "$OUT/censussaid-cut.judge"; then
			say "censussaid cut" "and that one without the console's last figures: FAILED, naming them" PASS
		else
			say "censussaid cut" "and that one without the console's last figures: exit $cs_rc_cut, $(cs_head "$OUT/censussaid-cut.judge") ($OUT/censussaid-cut.judge)" WRONG
		fi
	fi
	if ! grep -aqF "$CS_HALT" "$OUT/censussaid-halting.log" 2>/dev/null; then
		say "censussaid halting" "the stand-in's lines are not in the run's log ($OUT/censussaid-halting.log): nothing was asked of it" "NOT ASKED"
	elif [ $chrc = 0 ] && [ $chsecs -lt 90 ] && grep -aqF "$CS_LAST" "$OUT/censussaid-halting.log" &&
	     grep -q '^  run end:      its end line$' "$OUT/censussaid-halting.log"; then
		say "censussaid halting" "a machine that says its console's last figures $CENSUSSAID_S s after the line that ends entry 6: the run went on to them, and ended after $chsecs s" PASS
	else
		say "censussaid halting" "a machine that says its console's last figures $CENSUSSAID_S s after the line that ends entry 6: exit $chrc after $chsecs s, $(grep -acF "$CS_LAST" "$OUT/censussaid-halting.log") time(s) in its log, $(cs_head "$OUT/censussaid-halting.out") ($OUT/censussaid-halting.out)" WRONG
	fi
fi

# ── noentry ───────────────────────────────────────────────────────────
# #1098: `--entry 73' in a tree whose grub.cfg ended at 72 booted entry 0 and
# passed.  One past the last entry, to each of the two that take the number:
# run-x86_64.sh, which refuses before it builds, and make-disk-x86_64.sh,
# where the number becomes GRUB's default.
if wanted noentry; then
	NE=$(grep -c '^menuentry' "$REPO/uros/src/mach_kernel/x86_64/boot/grub.cfg")
	UROS_X86_64_LOG="$OUT/noentry-run.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
		--entry "$NE" 120 > "$OUT/noentry-run.out" 2>&1
	ner=$?
	UROS_X86_64_BOOT_ENTRY=$NE UROS_BUILD_DIR=$BUILD sh "$REPO/scripts/make-disk-x86_64.sh" \
		> "$OUT/noentry-disk.out" 2>&1
	ned=$?
	if [ $ner = 2 ] && grep -q "entry $NE is not in this tree's grub.cfg, which has $NE entries" "$OUT/noentry-run.out"; then
		say "noentry run" "--entry $NE, one past grub.cfg's last: refused before anything was built, 2, naming its $NE entries" PASS
	else
		say "noentry run" "--entry $NE, one past grub.cfg's last: the run came back $ner and refused nothing ($OUT/noentry-run.out)" WRONG
	fi
	if [ $ned = 2 ] && grep -q "entry $NE is not in .*, which has $NE entries" "$OUT/noentry-disk.out"; then
		say "noentry disk" "entry $NE to make-disk-x86_64.sh: no disk written, 2, naming the $NE entries" PASS
	else
		say "noentry disk" "entry $NE to make-disk-x86_64.sh: it came back $ned and refused nothing ($OUT/noentry-disk.out)" WRONG
	fi
fi

# ── runend ────────────────────────────────────────────────────────────
# #1117: the verdict asks whether the run reached its end.  It asked what the
# log held and never that: a log that stopped where no pair was open passed --
# a boot of entry 73 cut off before its test had started read "passed: reached
# the end, nothing unexplained" -- and so did a run whose qemu left on its own.
# A stand-in in front of the real qemu on PATH prints the kernel's lines of a
# boot of entry 14 -- the multiboot entry, setup_main, the first thread,
# state_test's NOT ASKED, a line that ends an entry with no bundle -- and then:
#   end    cow_test's lines, entry 14's end, and stays, as qemu does: the run
#          ends there and passes, its conditions saying "run end: its end
#          line".  The others are made from it, so it must pass as it is;
#   left   nothing more, and leaves RUNEND_S seconds later: FAILED, the run
#          never reached its end, its qemu having left on its own;
# and end's log without its "run end:", as a log from before #1117 is, by
# --judge:
#   old    as it is: passed, by its end line;
#   oldcut without cow_test's lines: FAILED, no line of it being one entry 14
#          ends at -- state_test's NOT ASKED ends only an entry without a
#          bundle (#1065).  It said "54 of 54 checks passed", which the kernel
#          never says (#1117): its own, for a machine that would not calibrate
#          the TSC, is said here.
# ⚠️ 12 s, past the 10 s run-x86_64.sh waits for qemu's monitor socket (#1040),
# which a stand-in makes none of: left's qemu is gone while the run watches.
RUNEND_S=12
if wanted runend; then
	RB=$OUT/runend-bin
	for c in end left; do
		mkdir -p "$RB/$c"
		{
			echo '#!/bin/bash'
			echo "# A guest of entry 14 whose run is the runend check's $c (#1117)."
			echo 'echo "UrMach x86-64: reached 32-bit multiboot entry"'
			echo 'echo "UrMach x86-64: entering setup_main"'
			echo 'echo "startup: first thread"'
			echo 'echo "state_test: NOT ASKED — no calibrated TSC on this machine, so the waits below cannot be bounded (#408, #318)"'
			if [ $c = end ]; then
				echo 'echo "cow_test: started"'
				echo 'echo "cow_test: 3 of 3 arms passed"'
				echo 'while :; do sleep 1 & wait $!; done'
			else
				echo "sleep $RUNEND_S"
			fi
		} > "$RB/$c/qemu-system-x86_64"
		chmod +x "$RB/$c/qemu-system-x86_64"
		KEPT_PATH=$PATH
		PATH=$RB/$c:$PATH
		UROS_X86_64_LOG="$OUT/runend-$c.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
			--entry 14 120 > "$OUT/runend-$c.out" 2>&1
		eval "runend_rc_$c=\$?"
		PATH=$KEPT_PATH
	done
	runend_head() {	# FILE: the verdict's first line
		grep -m1 -E '^  (passed|FAILED|NOT SEEN WHOLE)' "$1" || echo "no verdict"
	}
	if [ "$runend_rc_end" != 0 ] ||
	   ! grep -q '^  passed: reached the end, nothing unexplained' "$OUT/runend-end.out" ||
	   ! grep -q '^  run end:      its end line$' "$OUT/runend-end.log"; then
		say runend "the stand-in's run to entry 14's end did not pass as it is, saying so in its conditions: exit $runend_rc_end, $(runend_head "$OUT/runend-end.out") ($OUT/runend-end.out), so nothing made from it could be asked" "NOT ASKED"
	else
		say "runend end" "the stand-in's run to cow_test's line: passed, its conditions saying it ended at its end line" PASS
		if [ "$runend_rc_left" = 1 ] &&
		   grep -q '^  FAILED: the run never reached its end -- qemu left on its own, before its end line' "$OUT/runend-left.out"; then
			say "runend left" "a qemu that left on its own before entry 14's end: FAILED, the run never reached its end" PASS
		else
			say "runend left" "a qemu that left on its own before entry 14's end: exit $runend_rc_left, $(runend_head "$OUT/runend-left.out") ($OUT/runend-left.out)" WRONG
		fi
		grep -v '^  run end:      ' "$OUT/runend-end.log" > "$OUT/runend-old.log"
		grep -v -e '^  run end:      ' -e '^cow_test: ' "$OUT/runend-end.log" > "$OUT/runend-oldcut.log"
		"$REPO/scripts/run-x86_64.sh" --judge "$OUT/runend-old.log" > "$OUT/runend-old.judge" 2>&1
		orc=$?
		"$REPO/scripts/run-x86_64.sh" --judge "$OUT/runend-oldcut.log" > "$OUT/runend-oldcut.judge" 2>&1
		crc=$?
		if [ $orc = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$OUT/runend-old.judge"; then
			say "runend old" "end's log without its \"run end:\", as a log from before #1117: passed, by its end line" PASS
		else
			say "runend old" "end's log without its \"run end:\": exit $orc, $(runend_head "$OUT/runend-old.judge") ($OUT/runend-old.judge)" WRONG
		fi
		if [ $crc = 1 ] &&
		   grep -q '^  FAILED: the run never reached its end: no line of the log is one' "$OUT/runend-oldcut.judge"; then
			say "runend oldcut" "end's log without its \"run end:\" and cow_test's lines: FAILED, no line of it one that entry 14 ends at" PASS
		else
			say "runend oldcut" "end's log without its \"run end:\" and cow_test's lines: exit $crc, $(runend_head "$OUT/runend-oldcut.judge") ($OUT/runend-oldcut.judge)" WRONG
		fi
	fi
fi

# ── walkreads ─────────────────────────────────────────────────────────
# #788: the walk reads the kernel's structures by their fields' names, and is
# asked of a boot that stopped, when nothing can be asked again.  A field that
# goes, or is renamed, leaves gdb's "There is no member named" where the thread
# was and no other sign: the wait's timer did it (#1025), and then the two
# clocks of #788, after which a walk told no thread at all.  So a healthy boot
# is walked here: entry 14's, once act_test has begun, with thirty threads and
# more, asleep in every way the walk knows how to read.
#
# #1078: and what a thread asleep in a receive waits on is a record that its
# park leaves, the queue and the port or set.  The walk went by the name of a
# continuation, and no receive has one: a park that wrote half of the record is
# seen here, by an object whose own queue is not the one the thread sleeps on.
# The servers of a healthy boot sleep in ten receives and more.
if wanted walkreads; then
	WR=$OUT/walkreads
	if ! command -v gdb > /dev/null; then
		say walkreads "there is no gdb here" "NOT ASKED"
	else
		ENTRY=14 run_harness walkreads -s
		for _i in $(seq 1 240); do
			grep -aq '^act_test: \[1\]' "$WR.log" 2>/dev/null && break
			kill -0 "$RUN" 2>/dev/null || break
			sleep 0.5
		done
		if ! grep -aq '^act_test: \[1\]' "$WR.log" 2>/dev/null; then
			say walkreads "the boot never came to act_test's first arm ($WR.out)" "NOT ASKED"
		else
			WALK_NM= timeout 120 gdb -batch -x "$REPO/scripts/x86_64-walk-threads.py" \
				"$BUILD/export/uros/boot/mach_kernel" > "$WR.walk.txt" 2>&1
			told=$(grep -c '^  th 0x[0-9a-f]* .* ran=' "$WR.walk.txt")
			lost=$(grep -c 'no member named' "$WR.walk.txt")
			from=$(grep -cE '^      port (set )?0x[0-9a-f]+ active=1 ' "$WR.walk.txt")
			odd=$(grep -cE '^      port .* -- its own queue is |^      receive (on object|queue) ' "$WR.walk.txt")
			if [ "$told" -ge 30 ] && [ "$lost" = 0 ] && [ "$from" -ge 10 ] && [ "$odd" = 0 ]; then
				say walkreads "a live kernel walked: $told threads told, every field there, $from of them asleep in a receive from a port or a set the walk names" PASS
			elif [ "$told" -ge 30 ] && [ "$lost" = 0 ]; then
				say walkreads "a live kernel walked: $told threads told, every field there, but $from receives named by their port or set, for ten and more, and $odd with a record that is not theirs ($WR.walk.txt)" WRONG
			elif [ "$told" = 0 ] && [ "$lost" = 0 ]; then
				say walkreads "gdb told no thread and missed no field: $(tail -n 1 "$WR.walk.txt" | cut -c1-120) ($WR.walk.txt)" "NOT ASKED"
			else
				say walkreads "a live kernel walked: $told threads told, and $lost lines short of a field, the first: $(grep -m1 -o 'unreadable: .*\|There is no member named.*' "$WR.walk.txt" | cut -c1-100) ($WR.walk.txt)" WRONG
			fi
		fi
		kill -s TERM "$RUN" 2>/dev/null
		wait "$RUN" 2>/dev/null
	fi
fi

# ── stayend ───────────────────────────────────────────────────────────
# #1117: a boot that stays up on request ends at its quiet budget once it has
# said so.  -S parks the boot when the kernel's tests are done and idles for
# good, and since the run's end was asked (2d619be3) every run of entry 12 was
# said cut short, its ablations' fixed arms failing every boot.  Stand-ins in
# front of the real qemu, as runend's, print the kernel's first lines and then:
#   stay        entry 12: startup's "staying up on request (-S)", then nothing:
#               passed, its conditions saying it ended at its stay;
#   staycut     entry 12: nothing after the first thread, no stay line: FAILED,
#               cut short (NOTHING ARRIVED) -- a boot that stopped before staying up;
#   stayrestart entry 43, -b with -S: reset's "-b: the machine restarts", the
#               stay line, then nothing and no restart: FAILED, cut short -- a
#               boot that restarts ends at its restart and nowhere else;
# and stay's log with its end written as before the stay was named, "cut
# short: nothing arrived", by --judge:
#   stayold     passed, read as its stay.
STAY_S=20
if wanted stayend; then
	SB=$OUT/stayend-bin
	for c in stay staycut stayrestart; do
		mkdir -p "$SB/$c"
		{
			echo '#!/bin/bash'
			echo "# A guest whose run is the stayend check's $c (#1117)."
			echo 'echo "UrMach x86-64: reached 32-bit multiboot entry"'
			echo 'echo "UrMach x86-64: entering setup_main"'
			[ $c = stayrestart ] &&
				echo 'echo "reset: -b: the machine restarts after the quiet census, the stand-in of the stayend check"'
			# state_test's line when it passes, which is no end line
			# (KERNEL_TEST_DONE_RE takes its failures and NOT ASKED).
			echo 'echo "state_test: PASS — 54 checks on the flavour dispatch: the stand-in of the stayend check"'
			echo 'echo "startup: first thread"'
			[ $c = staycut ] ||
				echo 'echo "startup: staying up on request (-S) — the machine idles here; press Ctrl-\\ on the console for the debugger (#428)"'
			echo 'while :; do sleep 1 & wait $!; done'
		} > "$SB/$c/qemu-system-x86_64"
		chmod +x "$SB/$c/qemu-system-x86_64"
		e=12
		[ $c = stayrestart ] && e=43
		KEPT_PATH=$PATH
		PATH=$SB/$c:$PATH
		UROS_X86_64_LOG="$OUT/stayend-$c.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
			--entry $e $STAY_S > "$OUT/stayend-$c.out" 2>&1
		eval "stayend_rc_$c=\$?"
		PATH=$KEPT_PATH
	done
	stay_head() {	# FILE: the verdict's first line
		grep -m1 -E '^  (passed|FAILED|NOT SEEN WHOLE)' "$1" || echo "no verdict"
	}
	if [ "$stayend_rc_stay" = 0 ] && grep -q '^  passed: reached the end' "$OUT/stayend-stay.out" &&
	   grep -q "^  run end:      its stay (-S), then nothing for ${STAY_S}s\$" "$OUT/stayend-stay.log"; then
		say "stayend stay" "entry 12 quiet after its stay line: passed, its conditions saying it ended at its stay" PASS
	else
		say "stayend stay" "entry 12 quiet after its stay line: exit $stayend_rc_stay, $(stay_head "$OUT/stayend-stay.out"), run end: $(sed -n 's/^  run end:      //p' "$OUT/stayend-stay.log") ($OUT/stayend-stay.out)" WRONG
	fi
	if [ "$stayend_rc_staycut" = 1 ] &&
	   grep -q "^  FAILED: NOTHING ARRIVED for ${STAY_S}s" "$OUT/stayend-staycut.out"; then
		say "stayend staycut" "entry 12 quiet with no stay line: FAILED, cut short" PASS
	else
		say "stayend staycut" "entry 12 quiet with no stay line: exit $stayend_rc_staycut, $(stay_head "$OUT/stayend-staycut.out") ($OUT/stayend-staycut.out)" WRONG
	fi
	if [ "$stayend_rc_stayrestart" = 1 ] &&
	   grep -q "^  FAILED: NOTHING ARRIVED for ${STAY_S}s" "$OUT/stayend-stayrestart.out"; then
		say "stayend stayrestart" "entry 43, -b with -S, quiet after its stay and no restart: FAILED, cut short" PASS
	else
		say "stayend stayrestart" "entry 43, -b with -S, quiet after its stay and no restart: exit $stayend_rc_stayrestart, $(stay_head "$OUT/stayend-stayrestart.out") ($OUT/stayend-stayrestart.out)" WRONG
	fi
	sed "s/^  run end:      its stay (-S), then nothing for /  run end:      cut short: nothing arrived for /" \
		"$OUT/stayend-stay.log" > "$OUT/stayend-old.log"
	if grep -q '^  run end:      cut short: nothing arrived for ' "$OUT/stayend-old.log"; then
		"$REPO/scripts/run-x86_64.sh" --judge "$OUT/stayend-old.log" > "$OUT/stayend-old.judge" 2>&1
		orc=$?
		if [ $orc = 0 ] && grep -q '^  passed: reached the end' "$OUT/stayend-old.judge"; then
			say "stayend stayold" "stay's log with its end written \"cut short: nothing arrived\", as before the stay was named: passed, read as its stay" PASS
		else
			say "stayend stayold" "stay's log with its end written \"cut short: nothing arrived\": exit $orc, $(stay_head "$OUT/stayend-old.judge") ($OUT/stayend-old.judge)" WRONG
		fi
	else
		say "stayend stayold" "stay's log had no stay end to write as before ($OUT/stayend-stay.log)" "NOT ASKED"
	fi
fi

# ── deadline ──────────────────────────────────────────────────────────
# #849: a boot that -b's own deadline ended has not passed, though its restart
# ends the run as the one after the census does.  A stand-in in front of the
# real qemu prints a boot to its restart and leaves, as qemu does with
# -no-reboot:
#   census   entry 43, and the census's word that the boot is over: passed;
#   late     entry 43, and the kernel's own deadline, its seconds read off
#            reset.c, with "the boot has not ended": FAILED, by that line;
#   asked    entry 42, and the seconds that reset_after= asks for there, with
#            the same words: passed.
if wanted deadline; then
	DB=$OUT/deadline-bin
	dl_own=$(sed -n 's/^#define[[:space:]]*RESET_AFTER_DEFAULT[[:space:]]*\([0-9]*\)[^0-9]*.*/\1/p' \
		"$REPO/uros/src/mach_kernel/x86_64/cpu/reset.c" | head -n 1)
	dl_asked=$(sed -n 's/^[[:space:]]*multiboot2 .* -b reset_after=\([0-9]*\) .*/\1/p' \
		"$REPO/uros/src/mach_kernel/x86_64/boot/grub.cfg" | head -n 1)
	for c in census late asked; do
		mkdir -p "$DB/$c"
		s=$dl_own
		e=43
		[ $c = asked ] && s=$dl_asked && e=42
		{
			echo '#!/bin/bash'
			echo "# A guest whose run is the deadline check's $c (#849)."
			echo 'echo "UrMach x86-64: reached 32-bit multiboot entry"'
			echo 'echo "UrMach x86-64: entering setup_main"'
			echo "echo \"reset: -b: the machine restarts after the quiet census, five seconds after a panic, or in $s seconds (#373)\""
			echo 'echo "state_test: PASS — 54 checks on the flavour dispatch: the stand-in of the deadline check"'
			echo 'echo "startup: first thread"'
			if [ $c = census ]; then
				echo 'echo "quiet_census: -b: the boot is over; restarting the machine (#373)"'
			else
				echo "echo \"reset: -b: $s seconds since the scheduler started and the boot has not ended; restarting the machine (#373)\""
			fi
			echo 'sleep 1'
		} > "$DB/$c/qemu-system-x86_64"
		chmod +x "$DB/$c/qemu-system-x86_64"
		KEPT_PATH=$PATH
		PATH=$DB/$c:$PATH
		UROS_X86_64_LOG="$OUT/deadline-$c.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
			--entry $e 20 > "$OUT/deadline-$c.out" 2>&1
		eval "deadline_rc_$c=\$?"
		PATH=$KEPT_PATH
	done
	dl_head() {	# FILE: the verdict's first line
		grep -m1 -E '^  (passed|FAILED|NOT SEEN WHOLE)' "$1" || echo "no verdict"
	}
	if [ -z "$dl_own" ] || [ -z "$dl_asked" ] || [ "$dl_own" = "$dl_asked" ]; then
		say deadline "the kernel's own deadline (${dl_own:-not read}) and the one that entry 42 asks for (${dl_asked:-not read}) are not two numbers, so nothing tells them apart" WRONG
	fi
	for c in census asked; do
		w="entry 43 to the census's own restart"
		[ $c = asked ] && w="entry 42 to the deadline that it asks for, $dl_asked s"
		eval "r=\$deadline_rc_$c"
		if [ "$r" = 0 ] && grep -q '^  passed: reached the end' "$OUT/deadline-$c.out"; then
			say "deadline $c" "$w: passed" PASS
		else
			say "deadline $c" "$w: exit $r, $(dl_head "$OUT/deadline-$c.out") ($OUT/deadline-$c.out)" WRONG
		fi
	done
	if [ "$deadline_rc_late" = 1 ] && grep -q "^    NOT ENDED (#849), -b's deadline restarted it: " "$OUT/deadline-late.out"; then
		say "deadline late" "entry 43 restarted by the kernel's own deadline, $dl_own s: FAILED, by the kernel's line" PASS
	else
		say "deadline late" "entry 43 restarted by the kernel's own deadline, $dl_own s: exit $deadline_rc_late, $(dl_head "$OUT/deadline-late.out") ($OUT/deadline-late.out)" WRONG
	fi
fi

# ── judgeharness ──────────────────────────────────────────────────────
# #1118: six of the merge test's judges took one line of their test's for the
# boot, and never read the harness's verdict: a machine that hung after its
# reset line, cut short by the harness, passed entries 42, 43 and 52, and
# gpu_server's loop of 06/12 would have passed entry 56, bootstrap as init
# with the default bundle.  Each judge is asked by -J over a log holding the
# lines it asks for, beside what the harness prints when it passed a boot and
# when it FAILED one: as it should be, then WRONG.
if wanted judgeharness; then
	JH=$OUT/judgeharness
	mkdir -p "$JH"
	printf '%s\n' "  passed: reached the end, nothing unexplained" > "$JH/passed.out"
	printf '%s\n' "  FAILED: 1 unexplained:" "    gpu_server: WRONG -- a line of another program's" > "$JH/failed.out"
	zone="reset: the zone at 0x1000 reads back as ramoops would read it: signature, start 0 and size 4096 as written, the 512 bytes hashing as written and beginning with the 64 kept before it existed, 0 dropped"
	fadt="reset: writing 0x0f to the FADT's reset register"
	printf '%s\n' "ioapic_race: PASS" > "$JH/ioapic.log"
	printf '%s\n' "msi_race: PASS" > "$JH/msirace.log"
	printf '%s\n' "reset: -b: 20 seconds since the scheduler started" "$fadt" "$zone" > "$JH/restart.log"
	printf '%s\n' "quiet_census: -b: the boot is over; restarting the machine" "$fadt" "$zone" > "$JH/restartcensus.log"
	printf '%s\n' "quiet_census: -b: the boot is over; the machine restarts in 70 seconds, as reset_hold= asks" \
		"UrMach x86-64: the TSC watchdog, 60 windows: from the HPET" \
		"reset: -b: 70.004 seconds since the quiet census by the TSC, as reset_hold= asks; restarting the machine" \
		"$fadt" "$zone" > "$JH/restarthold.log"
	printf '%s\n' "refused_fault_test: PASS" > "$JH/refusedfault.log"
	for k in ioapic msirace restart restartcensus restarthold refusedfault; do
		"$REPO/scripts/merge-test-x86_64.sh" -J "$k" "$JH/passed.out" "$JH/$k.log" 0 kvm 4 \
			> "$JH/$k-passed.judge" 2>&1
		prc=$?
		"$REPO/scripts/merge-test-x86_64.sh" -J "$k" "$JH/failed.out" "$JH/$k.log" 0 kvm 4 \
			> "$JH/$k-failed.judge" 2>&1
		frc=$?
		if [ $prc != 0 ]; then
			say "judgeharness $k" "its lines beside a harness that passed the boot were not as they should be: exit $prc, $(head -n 1 "$JH/$k-passed.judge") -- so a FAILED harness could not be asked" "NOT ASKED"
		elif [ $frc = 1 ] && grep -q -- "-- WRONG" "$JH/$k-failed.judge"; then
			say "judgeharness $k" "its lines beside a harness that FAILED the boot: WRONG, and as it should be beside one that passed it" PASS
		else
			say "judgeharness $k" "its lines beside a harness that FAILED the boot: exit $frc, $(head -n 1 "$JH/$k-failed.judge")" WRONG
		fi
	done
fi

# ── toolsdisk ─────────────────────────────────────────────────────────
# #1120: six tools make a disk of their own, and ran make-disk-x86_64.sh with
# check=True and no handler: a disk not made ended them in a traceback and
# Python's exit 1, which their contracts give to a machine that answered
# wrongly, and which ablate.sh read as a fixed arm FAILED and an ablated one
# NOT CAUGHT.  Each is run here with UROS_GRUB_I386_PC naming no GRUB, which
# make-disk-x86_64.sh refuses and nothing before it reads: exit 2, and the
# tool saying that the disk was not made.  Nothing is booted.
if wanted toolsdisk; then
	TD=$OUT/toolsdisk
	mkdir -p "$TD"
	for t in ush-x86_64.py ps2-input-x86_64.py char-roundtrip.py ddb-chora.py rip-sample.py uart-stall.py; do
		tb=$BUILD
		case $t in
		ush-x86_64.py|ps2-input-x86_64.py)	# #988: they refuse one without their bundle first
			tb=$TD/$t.build
			bundle_build "$tb" ON ;;
		esac
		UROS_GRUB_I386_PC="$TD/no-grub" python3 "$REPO/scripts/$t" --build "$tb" > "$TD/$t.out" 2>&1
		trc=$?
		if [ $trc = 2 ] && grep -q 'make-disk-x86_64.sh could not make the disk' "$TD/$t.out"; then
			say "toolsdisk $t" "a disk make-disk-x86_64.sh could not make: exit 2, the tool saying so" PASS
		else
			say "toolsdisk $t" "a disk make-disk-x86_64.sh could not make: exit $trc, $(grep -m1 -E 'could not|Error|Traceback' "$TD/$t.out" || echo 'nothing said') ($TD/$t.out)" WRONG
		fi
	done
	# And the harness itself, whose status a sweep reads boot by boot: a full
	# file system on omen had it say 1, "the kernel failed", of every boot.
	UROS_GRUB_I386_PC="$TD/no-grub" "$REPO/scripts/run-x86_64.sh" --kvm --entry 14 5 > "$TD/run-x86_64.sh.out" 2>&1
	trc=$?
	if [ $trc = 2 ] && grep -q 'could not make the disks -- nothing was booted' "$TD/run-x86_64.sh.out"; then
		say "toolsdisk run-x86_64.sh" "the disks make-disk-x86_64.sh could not make: exit 2, saying that nothing was booted" PASS
	else
		say "toolsdisk run-x86_64.sh" "the disks make-disk-x86_64.sh could not make: exit $trc, $(grep -m1 -E 'could not|nothing was booted' "$TD/run-x86_64.sh.out" || echo 'nothing said') ($TD/run-x86_64.sh.out)" WRONG
	fi
fi

# ── refstale ──────────────────────────────────────────────────────────
# #1116: ablate.sh configures both arms with the reference build's cached
# options, and a cache keeps what it was given: once #1108 put gpu_server in
# the preset, a build configured before it built the arms without gpu_server,
# and entry 74's patches read NOT CAUGHT, unasked.  A build left by a measure
# of ipc_bench, a release kernel and a bundle with ipc_bench alone, was taken
# too, and act_test's ablations were judged over it.  Four references are
# configured here from this tree's preset, nothing built -- one as it is, one
# with gpu_server off, one with a release kernel, one with ipc_bench alone --
# and ablate.sh --plan is asked of them:
#   preset          204-empty-token-taken, entry 74's, over the preset's:
#                   planned, 0;
#   stale           the same over the second: refused before anything is built,
#   flavour, bench  3, naming the option; and over the third and the fourth;
#   option          a patch whose Option: line names that value, over each of
#   flavour-option  the three: planned, 0 -- 920-log-only-drawn turns
#   bench-option    gpu_server off, 1067-census-in-release wants a release
#                   kernel, 777-bench-receive-too-small ipc_bench alone.
if wanted refstale; then
	RS=$OUT/refstale
	mkdir -p "$RS"
	reference() {	# NAME [-DOPTION=VALUE]: a build of the preset's, and that
		local n=$1; shift
		LC_ALL=C cmake -G Ninja -C "$REPO/uros/cmake/presets/x86_64.cmake" "$@" \
			-S "$REPO/uros" -B "$RS/$n-build" > "$RS/$n-cmake.log" 2>&1
	}
	rs_left=
	reference preset || rs_left="$rs_left preset"
	reference stale -DOSFMK_BUILD_GPU_SERVER=OFF || rs_left="$rs_left stale"
	reference flavour -DUROS_KERNEL_FLAVOR=release || rs_left="$rs_left flavour"
	reference bench -DUROS_BUNDLE_BENCH_ONLY=ON || rs_left="$rs_left bench"
	if [ -n "$rs_left" ]; then
		say refstale "cmake could not configure the references$rs_left ($RS)" "NOT ASKED"
	else
		plan() {	# NAME REFERENCE PATCH [ACCEL]: ablate.sh --plan, into RS/NAME.out; its status in PRC
			(cd "$REPO" && UROS_ABLATE_REF_BUILD="$2" scripts/ablate.sh --plan --ab --accel "${4:-tcg}" \
				"ablations/$3.patch") \
				> "$RS/$1.out" 2>&1
			PRC=$?
		}
		plan preset "$RS/preset-build" 204-empty-token-taken
		if [ $PRC != 0 ]; then
			say refstale "entry 74's 204-empty-token-taken over the preset's reference was not planned: exit $PRC ($RS/preset.out), so the others could not be asked" "NOT ASKED"
		else
			say "refstale preset" "204-empty-token-taken over a reference configured from the preset: planned, 0" PASS
			# NAME, the cache's words and the preset's, what the reference
			# is, the patch whose Option: names it, that patch's
			# accelerator, and what it names
			while IFS='|' read -r n words what opt p acc names; do
				plan $n "$RS/$n-build" 204-empty-token-taken
				if [ $PRC = 3 ] && grep -qF "$words" "$RS/$n.out"; then
					say "refstale $n" "204-empty-token-taken over a reference configured with $what: refused, 3, naming ${words%% *}" PASS
				else
					say "refstale $n" "204-empty-token-taken over a reference configured with $what: exit $PRC, $(grep -m1 -E '^ablate: (plan|the reference)' "$RS/$n.out" || echo 'nothing said') ($RS/$n.out)" WRONG
				fi
				plan $opt "$RS/$n-build" $p $acc
				if [ $PRC = 0 ]; then
					say "refstale $opt" "$p, whose Option: line $names, over that reference: planned, 0" PASS
				else
					say "refstale $opt" "$p, whose Option: line $names, over that reference: exit $PRC ($RS/$opt.out)" WRONG
				fi
			done <<- 'EOF'
			stale|OSFMK_BUILD_GPU_SERVER is OFF in the cache, where the preset says ON|gpu_server off|option|920-log-only-drawn|tcg|turns gpu_server off
			flavour|UROS_KERNEL_FLAVOR is release in the cache, where the preset says development|a release kernel|flavour-option|1067-census-in-release|tcg|wants a release kernel
			bench|UROS_BUNDLE_BENCH_ONLY is ON in the cache, where the preset says OFF|ipc_bench alone in its bundle|bench-option|777-bench-receive-too-small|kvm|wants ipc_bench alone
			EOF
		fi
	fi
fi

# ── fixedexpect ───────────────────────────────────────────────────────
# #1094: an ablation's Expect that a boot of the fixed tree matches calls the
# ablated arm caught whatever the patch takes out.  422-reloc's, any
# "exception_no_server: terminating task", matched every boot of entry 14 once
# act_test [53] faulted its tasks on purpose (06/11), and only a giro's fixed
# arm said so, a month later.  The merge test reads every patch's Expect
# against its fixed boots now; this asks its -E of logs written here -- a boot
# of entry 14 under TCG at four processors with [53]'s line -- and of two
# patches of that entry: one expecting any such line, which must be said
# WRONG, and one expecting what only its defect prints, which must be read
# against that boot, the count says so, and not be said WRONG -- a patch the
# merge test did not read would pass the second question unasked.  And a third:
# a patch expecting the same line as the first, but over a widen, Over: --
# ablate.sh's fixed arm takes the widens of a patch's bases, so its fixed boots
# are not the merge test's, and it must be left unread and counted so: the
# merge test of the union of #1094 at d25c1b3f said WRONG of 659-optout-ignored,
# whose fixed arm has 659-dmar-opts-out in it, on every job.  And a patch the run
# has no boot for costs it no process (#1206): a dozen for each took half a minute
# on OMEGA at the end of every merge test, and mtstop called a stopped one a run
# that went on.  The time is the machine's, so the processes are counted, by
# stand-ins in front of PATH's tools: over sixty patches of an entry no boot was
# made of, as many as over six.  Nothing is booted.
if wanted fixedexpect; then
	FE=$OUT/fixedexpect
	mkdir -p "$FE/logs" "$FE/stale" "$FE/own" "$FE/overwiden"
	{
		echo 'start bootstrap'
		echo 'exception_no_server: terminating task 0xffffc000015107c8 — exception 1, code[0]=0x1 code[1]=0x5300000'
		echo 'act_test: [53] 32 tasks of 4 threads faulted with no exception port, each terminated -- ok'
	} > "$FE/logs/e14-tcg4-full.log"
	printf '%s\n' "  passed: reached the end, nothing unexplained" > "$FE/logs/e14-tcg4.log"
	printf '%s\n' "Kind: ablation" "Issue: #1094" "Takes out: nothing" "Run: --entry 14 600 -smp 4" \
		"Expect: exception_no_server: terminating task" "" "diff --git a/x b/x" \
		> "$FE/stale/9999-any-termination.patch"
	printf '%s\n' "Kind: ablation" "Issue: #1094" "Takes out: nothing" "Run: --entry 14 600 -smp 4" \
		"Expect: bootstrap: '/dev/boot_device/mach_servers/cap_server' task terminated" "" "diff --git a/x b/x" \
		> "$FE/own/9999-its-own-line.patch"
	printf '%s\n' "Kind: widen" "Issue: #1094" "Holds open: nothing" "Premise: none -- a patch of the lifecycle check" \
		"" "diff --git a/x b/x" > "$FE/overwiden/9999-its-widen.patch"
	printf '%s\n' "Kind: ablation" "Issue: #1094" "Takes out: nothing" "Run: --entry 14 600 -smp 4" \
		"Over: 9999-its-widen.patch" "Expect: exception_no_server: terminating task" "" "diff --git a/x b/x" \
		> "$FE/overwiden/9999-over-its-widen.patch"
	"$REPO/scripts/merge-test-x86_64.sh" -E "$FE/logs" "$FE/stale" > "$FE/stale.out" 2>&1
	src=$?
	"$REPO/scripts/merge-test-x86_64.sh" -E "$FE/logs" "$FE/own" > "$FE/own.out" 2>&1
	orc=$?
	"$REPO/scripts/merge-test-x86_64.sh" -E "$FE/logs" "$FE/overwiden" > "$FE/overwiden.out" 2>&1
	wrc=$?
	rm -rf "$FE/bin" "$FE/6" "$FE/60" "$FE/6.ran" "$FE/60.ran"
	mkdir -p "$FE/bin" "$FE/6" "$FE/60"
	for t in awk basename cut grep head sed tail tr; do
		printf '#!/bin/bash\necho %s >> "$UROS_FE_RAN"\nexec %s "$@"\n' "$t" "$(command -v "$t")" > "$FE/bin/$t"
		chmod +x "$FE/bin/$t"
	done
	for n in 6 60; do
		for ((i = 1; i <= n; i++)); do
			printf '%s\n' "Kind: ablation" "Issue: #1206" "Takes out: nothing" "Run: --entry 60 600 -smp 4" \
				"Expect: exception_no_server: terminating task" "" "diff --git a/x b/x" \
				> "$FE/$n/9999-no-boot-$i.patch"
		done
		UROS_FE_RAN="$FE/$n.ran" PATH="$FE/bin:$PATH" \
			"$REPO/scripts/merge-test-x86_64.sh" -E "$FE/logs" "$FE/$n" > "$FE/$n.out" 2>&1
	done
	ran6=$(cat "$FE/6.ran" 2>/dev/null | wc -l) ran60=$(cat "$FE/60.ran" 2>/dev/null | wc -l)
	if [ $src = 2 ] || [ $orc = 2 ] || [ $wrc = 2 ]; then
		say fixedexpect "merge-test -E could not read the logs or the patches written here ($src, $orc, $wrc)" "NOT ASKED"
	elif [ $src != 1 ] || ! grep -q "9999-any-termination's Expect matched the fixed tree's boot of entry 14 tcg -smp 4.* -- WRONG" "$FE/stale.out"; then
		say fixedexpect "an Expect the fixed boot of its entry matches was not said WRONG: exit $src, $(tail -n 1 "$FE/stale.out")" WRONG
	elif [ $orc != 0 ] || grep -q -- "-- WRONG" "$FE/own.out"; then
		say fixedexpect "an Expect only its defect prints was said WRONG of a fixed boot: exit $orc, $(head -n 1 "$FE/own.out")" WRONG
	elif ! grep -q "ablations: 1 patches' Expects read against the fixed tree's 1 boots of their own entries, 0 matched" "$FE/own.out"; then
		say fixedexpect "the patch expecting only its defect's line was not read against the boot written here: $(tail -n 1 "$FE/own.out")" WRONG
	elif [ $wrc != 0 ] || grep -q -- "-- WRONG" "$FE/overwiden.out" ||
	     ! grep -q "ablations: 0 patches' Expects read .*; 1 not read, their arms not this run's boots" "$FE/overwiden.out"; then
		say fixedexpect "a patch over a widen, whose fixed arm has the widen in it, was read against a boot of the tree without it: exit $wrc, $(head -n 1 "$FE/overwiden.out")" WRONG
	elif [ "$ran6" = 0 ] || ! grep -q "; 6 not read, this run having no boot" "$FE/6.out" ||
	     ! grep -q "; 60 not read, this run having no boot" "$FE/60.out"; then
		say fixedexpect "the processes of the patches no boot was made for could not be counted: $ran6 of six patches and $ran60 of sixty, $(tail -n 1 "$FE/60.out")" "NOT ASKED"
	elif [ "$ran60" -gt "$ran6" ]; then
		say fixedexpect "patches that no boot was made for cost the merge test's last step processes of their own: $ran6 over six of them and $ran60 over sixty (#1206)" WRONG
	else
		say fixedexpect "an Expect the fixed boot of its entry matches was said WRONG, one only its defect prints was read against it and not, one over a widen was left unread, and sixty that no boot was made for took no more processes than six" PASS
	fi
fi

# ── tries ──────────────────────────────────────────────────────────────
# #986: a patch with Tries: N is asked up to N boots an ask, until one is
# caught -- a race one boot does not always reach, 924-wake-after-the-lock
# caught in 4 of 6 boots on OMEGA.  The probe is a Script: patch whose script,
# new in the ablated tree, counts its runs beside the log it is given and says
# the line its Expect reads on its second run only; nothing is booted.  Two
# asks of up to three tries: the first is caught at its second try and makes
# no third, the second misses all three and is the run's one miss.  The rows
# must be MISSED TRY, CAUGHT, MISSED TRY, MISSED TRY and NOT CAUGHT, ablate.sh
# must exit 1 and say it caught 1 of 2, and its plan must say 2 to 6 boots.
if wanted tries; then
	rm -rf "$OUT/tries-dir"
	mkdir -p "$OUT/tries-dir"
	{
		printf '%s\n' 'Kind: ablation' 'Issue: #986' \
			"Takes out: nothing -- harness-lifecycle-check.sh's probe for tries, which says its Expect on its second run only" \
			'Tries: 3' 'Script: scripts/tries-probe.sh' 'Expect: ^tries probe: caught' '' \
			'diff --git a/scripts/tries-probe.sh b/scripts/tries-probe.sh' 'new file mode 100755' \
			'--- /dev/null' '+++ b/scripts/tries-probe.sh' '@@ -0,0 +1,6 @@' \
			'+#!/bin/bash' \
			"+# harness-lifecycle-check.sh's probe for tries (#986): its runs, counted beside the log; told --kvm or --tcg, it reads no argument." \
			'+d=$(dirname "${UROS_X86_64_LOG:?}")' \
			'+n=$(( $(cat "$d/tries-probe.count" 2>/dev/null || echo 0) + 1 ))' \
			'+echo "$n" > "$d/tries-probe.count"' \
			'+if [ "$n" = 2 ]; then echo "tries probe: caught, run $n"; else echo "tries probe: run $n, nothing"; fi'
	} > "$OUT/tries.patch"
	plan=$(cd "$REPO" && UROS_ABLATE_DIR="$OUT/tries-dir" UROS_ABLATE_REF_BUILD="$BUILD" \
		scripts/ablate.sh --plan --boots 2 --accel tcg "$OUT/tries.patch" 2>&1)
	UROS_ABLATE_DIR="$OUT/tries-dir" UROS_ABLATE_REF_BUILD="$BUILD" \
		"$REPO/scripts/ablate.sh" --boots 2 --accel tcg "$OUT/tries.patch" > "$OUT/tries.out" 2>&1
	rc=$?
	rows=$(tail -n +2 "$OUT/tries-dir/ablate.csv" 2>/dev/null | awk -F, '{print $7 "=" $13}' | paste -sd' ' -)
	want='1-t1=MISSED TRY 1-t2=CAUGHT 2-t1=MISSED TRY 2-t2=MISSED TRY 2-t3=NOT CAUGHT'
	if [ ! -s "$OUT/tries-dir/ablate.csv" ]; then
		say tries "ablate.sh wrote no row (status $rc, $OUT/tries.out)" "NOT ASKED"
	elif [ "$rows" != "$want" ]; then
		say tries "two asks of up to three tries, of a probe caught on its second run only, made the boots $rows, where $want were wanted (status $rc, $OUT/tries.out)" WRONG
	elif [ $rc != 1 ] || ! grep -q '^ablate: ablated tree caught 1 of 2$' "$OUT/tries.out"; then
		say tries "the boots were right, and ablate.sh said \"$(grep '^ablate: ablated tree caught' "$OUT/tries.out")\" and exit $rc, where one ask caught and one missed is caught 1 of 2 and exit 1" WRONG
	elif ! grep -q '^ablate: plan: .*, 2 to 6 in all$' <<< "$plan"; then
		say tries "the run was right, and its plan did not say 2 to 6 boots: $(tail -n 1 <<< "$plan")" WRONG
	else
		say tries "two asks of up to three tries: the first caught at its second try, with no third, the second missed in three and the one miss -- exit 1, caught 1 of 2, planned as 2 to 6 boots" PASS
	fi
	# An ablate.sh that stopped short leaves its worktree, which the check
	# removes once the verdict is said.
	for w in "$OUT"/tries-dir/runs/*/ablated; do
		[ -d "$w" ] && git -C "$REPO" worktree remove --force "$w" 2>/dev/null
	done
	git -C "$REPO" worktree prune 2>/dev/null
fi

# ── atline ────────────────────────────────────────────────────────────
# #980: an ablated boot is stopped at the first line its Expect matches, which
# is the whole of its verdict.  It ran on to the run's own end, and a boot its
# defect leaves waiting ends at the limit of silence of its Run: line, ten
# minutes and more: 36 caught boots of the sweep of 20/12 ran over five minutes
# past the median of their entry, 7.7 of the sweep's 37.3 hours.  Two pairs
# boot side by side, over stand-ins in front of the real qemu on PATH that
# print the kernel's lines of a boot of entry 14 and then, by the arm and the
# boot their log is named for:
#   fixed      cow_test's lines, the entry's end: PASSED, twice;
#   ablated 1  once the fixed boot beside it has its row, and so ablate.sh
#              looks at this one: half a line, which one of the two Expects
#              matches as it stands and not once it is whole, its rest four
#              seconds later, the defect's line, and nothing more: CAUGHT, its
#              row saying it was stopped at its line, and the defect's line in
#              its log.  Said from the boot's start, the half line was whole
#              before the first look, and 980-half-a-line-stops-it was missed;
#   ablated 2  nothing more: NOT CAUGHT, by the harness's own status, at the
#              limit of silence.
# So ablate.sh exits 1, and no stand-in and no slot's lock is left.  The probe,
# as abstop's, changes a line of ablations/README.md and so nothing built.
at_line_probe() {	# DIR: the probe, DIR/atline.patch
	cp "$REPO/ablations/README.md" "$1/readme.new"
	echo "atline probe of $(date '+%F %T')" >> "$1/readme.new"
	{
		printf '%s\n' 'Kind: ablation' 'Issue: #980' \
			"Takes out: nothing -- harness-lifecycle-check.sh's probe for atline, whose boots are stand-ins'" \
			'Run: --entry 14 20' 'Expect: ^atline: the line of the defect -- WRONG$' 'Expect: ^atline: half a line$' ''
		diff -u --label a/ablations/README.md --label b/ablations/README.md \
			"$REPO/ablations/README.md" "$1/readme.new" |
			sed '1i diff --git a/ablations/README.md b/ablations/README.md'
	} > "$1/atline.patch"
}
if wanted atline; then
	acc=tcg
	[ ${#KVM[@]} = 0 ] || acc=kvm
	AL=$OUT/atline
	rm -rf "$AL"
	mkdir -p "$AL/bin" "$AL/dir"
	{
		echo '#!/bin/bash'
		echo "# A guest of entry 14, as the atline check wants each arm's boots (#980)."
		echo 'echo $$ > "${UROS_X86_64_LOG%.log}.standin"'
		echo 'echo "UrMach x86-64: reached 32-bit multiboot entry"'
		echo 'echo "UrMach x86-64: entering setup_main"'
		echo 'echo "startup: first thread"'
		echo 'echo "state_test: NOT ASKED — no calibrated TSC on this machine, so the waits below cannot be bounded (#408, #318)"'
		echo 'case ${UROS_X86_64_LOG##*/} in'
		echo 'fixed-*)	echo "cow_test: started"; echo "cow_test: 3 of 3 arms passed" ;;'
		echo "ablated-*-1.log) until grep -qs ',fixed,1,' \"\${UROS_X86_64_LOG%/runs/*}/ablate.csv\"; do"
		echo '		echo "atline: the fixed boot beside this one has no row yet"; sleep 1'
		echo '	done'
		echo "	printf 'atline: half a line'; sleep 4; echo ', and its rest'"
		echo '	echo "atline: the line of the defect -- WRONG" ;;'
		echo 'esac'
		echo 'while :; do sleep 1 & wait $!; done'
	} > "$AL/bin/qemu-system-x86_64"
	chmod +x "$AL/bin/qemu-system-x86_64"
	at_line_probe "$AL"
	PATH="$AL/bin:$PATH" UROS_ABLATE_DIR="$AL/dir" UROS_ABLATE_REF_BUILD="$BUILD" \
		UROS_ABLATE_SLOTS="atline-a:0 atline-b:1" \
		"$REPO/scripts/ablate.sh" --ab --boots 2 --accel "$acc" "$AL/atline.patch" > "$AL/atline.out" 2>&1
	rc=$?
	run=$(ls -d "$AL/dir/runs/"*/ 2>/dev/null | tail -n 1)
	al_row() {	# ARM BOOT: its row, VERDICT (HARNESS STATUS)
		tail -n +2 "$AL/dir/ablate.csv" 2>/dev/null |
			awk -F, -v a="$1" -v b="$2" '$6 == a && $7 == b { print $13 " (" $12 ")" }'
	}
	left=""
	for f in "$run"*.standin; do
		[ -s "$f" ] && kill -0 "$(cat "$f")" 2>/dev/null || continue
		left="$left; the stand-in of $(basename "$f" .standin) is STILL RUNNING"
		kill -KILL "$(cat "$f")" 2>/dev/null
	done
	for s in a b; do
		[ -d "$LOCK.slot-atline-$s" ] || continue
		left="$left; the lock of slot atline-$s is STILL THERE"
		rmdir "$LOCK.slot-atline-$s"
	done
	if [ "$(al_row fixed 1)" != "PASSED (0)" ]; then
		say atline "the fixed arm's stand-in, a boot to entry 14's end, was not PASSED: $(al_row fixed 1 | grep . || echo 'no row') (status $rc, $AL/atline.out), so nothing beside it could be asked" "NOT ASKED"
	else
		one=$(al_row ablated 1)
		if [ "$one" != "CAUGHT (stopped at its line)" ]; then
			say "atline stop" "a boot that said its Expect's line and then waited read ${one:-nothing, with no row}, where CAUGHT, stopped at its line, is asked: $(grep -a '^ablate: ablated, .*, boot 1: \|^ablate: ablated, .*could not run' "$AL/atline.out" | head -n 1)$left ($AL/atline.out)" WRONG
		elif ! grep -q '^atline: the line of the defect -- WRONG$' "${run}ablated-$acc-1.log"; then
			say "atline stop" "a boot was stopped at half a line, still being written, which matched an Expect the whole line does not (${run}ablated-$acc-1.log)$left" WRONG
		elif [ -n "$left" ]; then
			say "atline stop" "a boot was stopped at its line and CAUGHT$left" WRONG
		else
			say "atline stop" "a boot that said its Expect's line and then waited was stopped there and CAUGHT, its row saying so, and not at half a line still being written; no qemu and no slot's lock left" PASS
		fi
		two=$(al_row ablated 2)
		if [ "$two" = "NOT CAUGHT (1)" ] && [ "$(al_row fixed 2)" = "PASSED (0)" ] && [ $rc = 1 ] &&
		   grep -q '^ablate: ablated tree caught 1 of 2$' "$AL/atline.out" &&
		   grep -q '^ablate: fixed tree passed 2 of 2$' "$AL/atline.out"; then
			say "atline end" "a boot that never said it ran to its limit of silence and was NOT CAUGHT, and each of the fixed tree's to its own end, PASSED: caught 1 of 2, exit 1" PASS
		else
			say "atline end" "a boot that never said its Expect's line read ${two:-nothing, with no row}, the fixed one beside it $(al_row fixed 2 | grep . || echo nothing), exit $rc, where NOT CAUGHT (1) beside PASSED (0), exit 1, is asked ($AL/atline.out)" WRONG
		fi
	fi
	# An ablate.sh that stopped short leaves its worktrees, which the check
	# removes once the verdict is said.
	for w in "$AL"/dir/runs/*/ablated "$AL"/dir/runs/*/fixed; do
		[ -d "$w" ] && git -C "$REPO" worktree remove --force "$w" 2>/dev/null
	done
	git -C "$REPO" worktree prune 2>/dev/null
fi

# ── atlineplan ────────────────────────────────────────────────────────
# #980: which runs stop a caught boot at its line, by ablate.sh's plan, and why
# the others do not: one of atline's probe does; with --whole it does not, for
# a reader who wants the rest of the boot; and one of a probe that changes
# scripts/ does not: the stop goes through the arm's own run-x86_64.sh, and a
# patch that breaks how it ends would leave the qemu and the lock of every boot
# it caught.
if wanted atlineplan; then
	AP=$OUT/atlineplan
	rm -rf "$AP"
	mkdir -p "$AP/dir"
	at_line_probe "$AP"
	printf '%s\n' 'Kind: ablation' 'Issue: #980' \
		"Takes out: nothing -- harness-lifecycle-check.sh's probe for atlineplan, which changes scripts/" \
		'Run: --entry 14 20' 'Expect: ^never$' '' \
		'diff --git a/scripts/atline-probe b/scripts/atline-probe' 'new file mode 100644' \
		'--- /dev/null' '+++ b/scripts/atline-probe' '@@ -0,0 +1 @@' '+atlineplan' > "$AP/scripts.patch"
	ap_plan() {	# NAME ABLATE-ARGUMENT...: "stopped", or why its plan says a caught boot runs on
		local n=$1
		shift
		UROS_ABLATE_DIR="$AP/dir" UROS_ABLATE_REF_BUILD="$BUILD" "$REPO/scripts/ablate.sh" --plan "$@" > "$AP/$n.plan" 2>&1 ||
			{ echo "refused, $?"; return; }
		sed -n -e 's/^ablate: plan: an ablated boot is stopped at the first line that matches.*/stopped/p' \
			-e 's/^ablate: plan: an ablated boot runs to its end once caught too: \([^,]*\).* (#980)$/\1/p' "$AP/$n.plan" |
			grep . || echo "nothing of it"
	}
	plans="$(ap_plan probe "$AP/atline.patch"); $(ap_plan whole --whole "$AP/atline.patch"); $(ap_plan scripts "$AP/scripts.patch")"
	want="stopped; --whole was given; a patch changes scripts/"
	if [ "$plans" = "$want" ]; then
		say atlineplan "the plan says a caught boot is stopped at its line, and that it runs on with --whole and with a patch that changes scripts/" PASS
	else
		say atlineplan "of atline's probe, of it with --whole and of one that changes scripts/, the plans say \"$plans\", where \"$want\" is asked ($AP/*.plan)" WRONG
	fi
fi

# ── checkall ──────────────────────────────────────────────────────────
# #1191: --check-all asks a part of the patches on each processor and makes
# one answer of theirs, so a part whose answer were lost would pass for patches
# that apply.  Asked over a worktree with this tree's scripts/ and, for its
# ablations/, patches made here, whose places put them in parts of their own
# where there are processors enough:
#   good     six that apply: 0, each said to apply, and "all 6 patches";
#   rotted   with two that do not among them, the second and the seventh: 2, the
#            six said to apply, and both named in the last line;
#   refused  with one that has no Kind: as well, which ablate.sh refuses: 2,
#            the refusal said, and no last line, nothing being known of the
#            patches after it in its part.
if wanted checkall; then
	CK=$OUT/checkall
	rm -rf "$CK"
	mkdir -p "$CK"
	git -C "$REPO" worktree add -q --detach --no-checkout "$CK/tree" HEAD
	cp -a "$REPO/scripts" "$CK/tree/scripts"
	mkdir "$CK/tree/ablations"
	ck_patch() {	# NAME KIND-LINE: a patch that adds a file
		printf '%s\n' "$2" 'Issue: #1191' "Takes out: nothing -- harness-lifecycle-check.sh's, for checkall" \
			'Run: --entry 6 120' 'Expect: ^never$' '' "diff --git a/$1 b/$1" 'new file mode 100644' '--- /dev/null' \
			"+++ b/$1" '@@ -0,0 +1 @@' "+$1" > "$CK/tree/ablations/$1.patch"
	}
	ck_rot() {	# NAME: one whose lines are nowhere in the file it changes
		printf '%s\n' 'Kind: ablation' 'Issue: #1191' "Takes out: nothing -- harness-lifecycle-check.sh's, for checkall" \
			'Run: --entry 6 120' 'Expect: ^never$' '' 'diff --git a/scripts/ablate.sh b/scripts/ablate.sh' \
			'--- a/scripts/ablate.sh' '+++ b/scripts/ablate.sh' '@@ -1 +1 @@' "-no line of it, $1" '+another' \
			> "$CK/tree/ablations/$1.patch"
	}
	ck_ask() {	# NAME: --check-all over the patches there now, its status in CRC
		UROS_ABLATE_DIR="$CK/dir" "$CK/tree/scripts/ablate.sh" --check-all > "$CK/$1.out" 2>&1
		CRC=$?
		CSAID=$(grep -c '^ablate: ck-[a-z]*\.patch applies to ' "$CK/$1.out")
		CLAST=$(sed -n 's/^ablate: \(.* patches of ablations\/ .*\)$/\1/p' "$CK/$1.out" | sed "s/ to [0-9a-f]* -- / to it -- /; s/ to [0-9a-f]*$/ to it/")
	}
	ck_say() {	# NAME WHAT STATUS SAID LAST
		if [ $CRC = "$3" ] && [ "$CSAID" = "$4" ] && [ "$CLAST" = "$5" ]; then
			say "checkall $1" "$2: exit $CRC, $CSAID said to apply, \"${CLAST:-no last line}\"" PASS
		else
			say "checkall $1" "$2: exit $CRC, $CSAID said to apply, \"${CLAST:-no last line}\", where exit $3, $4 and \"${5:-no last line}\" are asked ($CK/$1.out)" WRONG
		fi
	}
	mkdir -p "$CK/dir"
	for k in a c d e f h; do ck_patch "ck-$k" 'Kind: ablation'; done
	ck_ask good
	ck_say good "six patches that apply" 0 6 "all 6 patches of ablations/ still apply to it"
	ck_rot ck-b
	ck_rot ck-g
	ck_ask rotted
	ck_say rotted "two that do not among them" 2 6 \
		"2 of the 8 patches of ablations/ no longer apply to it -- regenerate them: ck-b.patch ck-g.patch"
	ck_patch ck-i 'Kind: neither'
	ck_ask refused
	if [ $CRC = 2 ] && [ -z "$CLAST" ] && grep -q "^ablate: .*/ck-i\.patch: its header has no 'Kind: ablation' or 'Kind: widen' line$" "$CK/refused.out"; then
		say "checkall refused" "one with no Kind: as well: refused, 2, saying it, and no last line" PASS
	else
		say "checkall refused" "one with no Kind: as well: exit $CRC, \"${CLAST:-no last line}\", where 2, the refusal and no last line are asked ($CK/refused.out)" WRONG
	fi
	git -C "$REPO" worktree remove --force "$CK/tree" 2>/dev/null
	git -C "$REPO" worktree prune 2>/dev/null
fi

# ── suiteruns ──────────────────────────────────────────────────────────
# #1046: suite-i386.sh took each -r for the whole list, so a second one
# replaced the first, and a run asked for smoke-kvm-1 and smoke-tcg-1 booted
# smoke-tcg-1 alone and said "1 of 1 runs passed".  Its --plan says the runs
# a command line asks for and boots nothing: one -r with both names is the
# reference, and one -r per name must plan the same two in the same order.
if wanted suiteruns; then
	SR=$OUT/suiteruns
	mkdir -p "$SR"
	want='suite-i386: plan: 2 run(s), in order: smoke-kvm-1 smoke-tcg-1'
	one=$("$REPO/scripts/suite-i386.sh" --plan -r "smoke-kvm-1 smoke-tcg-1" 2> "$SR/one.err"); r1=$?
	two=$("$REPO/scripts/suite-i386.sh" --plan -r smoke-kvm-1 -r smoke-tcg-1 2> "$SR/two.err"); r2=$?
	if [ $r1 != 0 ] || [ "$one" != "$want" ]; then
		say suiteruns "one -r with both names planned \"$one\", exit $r1 ($SR/one.err), so the reference one -r per name is set against is missing" "NOT ASKED"
	elif [ $r2 = 0 ] && [ "$two" = "$want" ]; then
		say suiteruns "one -r per name planned the two runs one -r with both planned, in the same order: smoke-kvm-1 smoke-tcg-1" PASS
	else
		say suiteruns "-r smoke-kvm-1 -r smoke-tcg-1 planned \"$two\", exit $r2, where one -r with both names planned smoke-kvm-1 smoke-tcg-1 ($SR/two.err)" WRONG
	fi
fi

# ── i386judge ──────────────────────────────────────────────────────────
# #704: suite-i386.sh failed a bundle boot on a few forms of FAIL alone, and
# four lines the i386 userland prints when something failed passed its net;
# nor did anything ask hello_dyn and dlopen_test, which hello_server spawns,
# for the lines that say they ran.  A log of a few lines that --judge passes
# is written here -- a release build's, which an empty cache saying so stands
# for, so that the self-tests' lines need not be written out, and with no
# block server, so that no disk is asked.  Each of the four lines appended to
# it must make --judge say FAILED and say the line unexplained; so must the
# log without hello_dyn's line that it reached main, and without dlopen_test's
# PASS, saying the spawn never reported.  A count of none, "3 PASS, 0 FAIL",
# is in the passing log.  Nothing is booted.
if wanted i386judge; then
	IJ=$OUT/i386judge
	mkdir -p "$IJ/release-build"
	echo 'UROS_KERNEL_FLAVOR:STRING=release' > "$IJ/release-build/CMakeCache.txt"
	printf '%s\n' \
		'pthread_test: ALL 23 TESTS PASSED' \
		'cap_test: ALL TESTS PASSED' \
		'(hello_server): exec tests: started' \
		'(hello_server): spawned /hello_dyn pid=7 task=0x1b03' \
		'hello_dyn: reached main via ld-musl' \
		'(hello_server): spawned /dlopen_test pid=8 task=0x1c03' \
		'dlopen_test: PASS — dlopen end-to-end works' \
		'(hello_server): exec tests: 4 of 4 arms passed' \
		'(hello_server): console: a NUL in the middle of this line went out' \
		'(hello_server): console: a line of 155 characters, more than the 80 bytes musl formats at a time unbuffered, with a conversion after them: this one (#764)' \
		'  protected payload: 3 PASS, 0 FAIL' \
		'=== Benchmark complete ===' > "$IJ/passing.log"
	judge() {	# LOG: suite-i386.sh --judge's output in JOUT, its status in JRC
		JOUT=$(UROS_BUILD_DIR="$IJ/release-build" "$REPO/scripts/suite-i386.sh" --judge "$1" 2>&1)
		JRC=$?
	}
	judge "$IJ/passing.log"
	if [ $JRC != 0 ]; then
		say i386judge "the log written to pass did not, exit $JRC: $(tail -n 1 <<< "$JOUT") ($IJ/passing.log)" "NOT ASKED"
	else
		n=0
		for line in '  stress: 3 PASS, 2 FAIL' 'dlopen_test: FAIL dlopen(/lib/libfoo.so) returned NULL' \
			'(hello_server): POSIX fs smoke FAIL' '  proc: list MISSED pid=7 — FAIL'; do
			n=$((n + 1))
			{ cat "$IJ/passing.log"; printf '%s\n' "$line"; } > "$IJ/with-$n.log"
			judge "$IJ/with-$n.log"
			if [ $JRC = 1 ] && grep -qF "unexplained: $line" <<< "$JOUT"; then
				say "i386judge with $n" "\"$line\" appended to a passing log: FAILED, the line said unexplained" PASS
			else
				say "i386judge with $n" "\"$line\" appended to a passing log: exit $JRC, $(tail -n 1 <<< "$JOUT"), the line not said unexplained ($IJ/with-$n.log)" WRONG
			fi
		done
		for gone in hello_dyn dlopen_test; do
			case $gone in
			hello_dyn)	cut='hello_dyn: reached main via ld-musl' ;;
			*)		cut='dlopen_test: PASS' ;;
			esac
			grep -avF "$cut" "$IJ/passing.log" > "$IJ/without-$gone.log"
			judge "$IJ/without-$gone.log"
			if [ $JRC = 1 ] && grep -qF "started and never reported: (hello_server): spawned /$gone pid=" <<< "$JOUT"; then
				say "i386judge without $gone" "a passing log without \"$cut\": FAILED, $gone spawned and never reported" PASS
			else
				say "i386judge without $gone" "a passing log without \"$cut\": exit $JRC, $(tail -n 1 <<< "$JOUT"), not said spawned and never reported ($IJ/without-$gone.log)" WRONG
			fi
		done
		# #1012: the exec tests' report spread among ush's banner, three
		# bytes of it to two of the banner, as xfile_write's NOT ASKED was
		# on 26/11 -- --judge must say it never reported and say it mixed
		# with another writer's bytes; and the log without the report at
		# all must say it never reported and no mix.
		python3 -I - "$IJ/passing.log" "$IJ/mixed.log" <<'PY'
import sys
report = b'(hello_server): exec tests: 4 of 4 arms passed'
banner = '\r\nush v0.1.0 — Uros shell (#275.5)\r\nush$ '.encode()
out = []
for line in open(sys.argv[1], 'rb').read().split(b'\n'):
    if line == report:
        mix, i, j = b'', 0, 0
        while i < len(report) or j < len(banner):
            mix += report[i:i + 3] + banner[j:j + 2]
            i, j = i + 3, j + 2
        line = mix
    out.append(line)
open(sys.argv[2], 'wb').write(b'\n'.join(out))
PY
		judge "$IJ/mixed.log"
		if [ $JRC = 1 ] && grep -qF "started and never reported: (hello_server): exec tests" <<< "$JOUT" &&
		   grep -qF "a report mixed with another writer's bytes: (hello_server): exec tests" <<< "$JOUT"; then
			say "i386judge mixed" "a passing log with the exec tests' report spread among ush's banner: FAILED, never reported and mixed with another writer's bytes" PASS
		else
			say "i386judge mixed" "a passing log with the exec tests' report spread among ush's banner: exit $JRC, $(tail -n 1 <<< "$JOUT"), not said mixed ($IJ/mixed.log)" WRONG
		fi
		grep -avF '(hello_server): exec tests: 4 of 4 arms passed' "$IJ/passing.log" > "$IJ/without-report.log"
		judge "$IJ/without-report.log"
		if [ $JRC = 1 ] && grep -qF "started and never reported: (hello_server): exec tests" <<< "$JOUT" &&
		   ! grep -qF "mixed with another writer's bytes" <<< "$JOUT"; then
			say "i386judge without the report" "a passing log without the exec tests' report: FAILED, never reported, and no mix said" PASS
		else
			say "i386judge without the report" "a passing log without the exec tests' report: exit $JRC, $(tail -n 1 <<< "$JOUT"), not as asked ($IJ/without-report.log)" WRONG
		fi
	fi
fi

# ── slots ──────────────────────────────────────────────────────────────
# #1130: runs in slots boot side by side, each qemu on processors of its own,
# and a run in a slot and a run with the machine to itself keep each other out.
#   pair   two runs in slots a and b at once: both must pass, each saying its
#          slot in its conditions, each on images in the build's slot
#          directory -- one on the build's own images, the other's qemu would
#          refuse to open them;
#   apart  a run with the machine to itself, beside a run in slot a held at
#          -S: refused, 2, a slot being in flight;
#   alone  a run in slot c, beside a run with the machine to itself held at
#          -S: refused, 2.
# Slot a takes the machine's first two processors and b the next two, or one
# each on a machine of two or three.
if wanted slots; then
	SL=$OUT/slots
	mkdir -p "$SL"
	np=$(nproc)
	ca="" cb=""
	if [ "$np" -ge 4 ]; then ca=0-1 cb=2-3; elif [ "$np" -ge 2 ]; then ca=0 cb=1; fi
	slot_run() {	# NAME SLOT CORES [QEMU-ARGS...]: run-x86_64.sh in a slot, in the background, its pid in SRUN
		local name=$1 slot=$2 cores=$3
		shift 3
		UROS_X86_64_SLOT=$slot UROS_X86_64_CORES=$cores UROS_X86_64_LOG="$SL/$name.log" \
			"$REPO/scripts/run-x86_64.sh" "${KVM[@]}" --entry "$ENTRY" 120 "$@" > "$SL/$name.out" 2>&1 &
		SRUN=$!
		STARTED+=("$SRUN")
	}
	if [ -z "$ca" ]; then
		say slots "one processor: no two slots to give" "NOT ASKED"
	else
		# The slots' images, left by an earlier run, would answer for these.
		rm -rf "$BUILD/slot-a" "$BUILD/slot-b"
		slot_run a a "$ca"
		pa=$SRUN
		slot_run b b "$cb"
		pb=$SRUN
		wait "$pa"
		ra=$?
		wait "$pb"
		rb=$?
		if [ $ra = 0 ] && [ $rb = 0 ] && grep -aq '^  slot:         a, ' "$SL/a.log.joined" &&
		   grep -aq '^  slot:         b, ' "$SL/b.log.joined" &&
		   [ -f "$BUILD/slot-a/disk-x86_64.img" ] && [ -f "$BUILD/slot-b/disk-x86_64.img" ]; then
			say "slots pair" "two runs of entry $ENTRY in slots a ($ca) and b ($cb) at once: both passed, each saying its slot, each on images of its own" PASS
		else
			why=$(grep -ah 'FAILED\|refusing\|Failed to get' "$SL/a.out" "$SL/b.out" "$SL/a.log.joined" "$SL/b.log.joined" 2>/dev/null | head -n 1)
			say "slots pair" "two runs of entry $ENTRY in slots a and b at once: exit $ra and $rb${why:+, $why} ($SL)" WRONG
		fi
		slot_run held a "$ca" "${PAUSED[@]}"
		ph=$SRUN
		if ! first_qemu_of "$ph" > /dev/null; then
			say "slots apart" "the run in slot a held at -S never started its qemu" "NOT ASKED"
		else
			UROS_X86_64_LOG="$SL/alone-refused.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" --entry "$ENTRY" 120 \
				> "$SL/alone-refused.out" 2>&1
			rx=$?
			if [ $rx = 2 ] && grep -aq 'a run in a slot is in flight' "$SL/alone-refused.out"; then
				say "slots apart" "a run with the machine to itself, beside a run in slot a held at -S: refused, 2, a slot being in flight" PASS
			else
				say "slots apart" "a run with the machine to itself, beside a run in slot a held at -S: exit $rx, $(tail -n 1 "$SL/alone-refused.out") ($SL)" WRONG
			fi
		fi
		kill -TERM "$ph" 2>/dev/null
		ended_within "$ph" 30 || kill -KILL "$ph" 2>/dev/null
		wait "$ph" 2>/dev/null
		UROS_X86_64_LOG="$SL/alone.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" --entry "$ENTRY" 120 "${PAUSED[@]}" \
			> "$SL/alone.out" 2>&1 &
		pe=$!
		STARTED+=("$pe")
		if ! first_qemu_of "$pe" > /dev/null; then
			say "slots alone" "the run with the machine to itself held at -S never started its qemu" "NOT ASKED"
		else
			slot_run slot-refused c "$cb"
			wait "$SRUN"
			ry=$?
			if [ $ry = 2 ] && grep -aq 'a run with the machine to itself is in flight' "$SL/slot-refused.out"; then
				say "slots alone" "a run in slot c, beside a run with the machine to itself held at -S: refused, 2" PASS
			else
				say "slots alone" "a run in slot c, beside a run with the machine to itself held at -S: exit $ry, $(tail -n 1 "$SL/slot-refused.out") ($SL)" WRONG
			fi
		fi
		kill -TERM "$pe" 2>/dev/null
		ended_within "$pe" 30 || kill -KILL "$pe" 2>/dev/null
		wait "$pe" 2>/dev/null
	fi
fi

# ── slotsstop ──────────────────────────────────────────────────────────
# #1130: ablations-in-slots.sh stopped by a signal passes it on to every
# ablate.sh in flight and begins no other.  Its trap killed the jobs and went
# on, and the ablations that boot alone ran in the foreground, so a stop was
# taken only once that ablate.sh had ended, and the next began: a giro stopped
# on OMEGA on 11/12 went on to two more.  The tree's script is copied beside a
# stand-in ablate.sh, which it takes for its tree's: a plan that sends each
# patch alone, and a run that says it began, waits 30 s, and says it was
# stopped when sent SIGTERM.  Nothing is built or booted.  The script is sent
# SIGTERM, it alone, while the first runs: it must exit 130 within 15 s, the
# first having said it was stopped and the second never begun.
if wanted slotsstop; then
	SS=$OUT/slotsstop
	rm -rf "$SS"
	mkdir -p "$SS/scripts" "$SS/out"
	cp "$REPO/scripts/ablations-in-slots.sh" "$SS/scripts/"
	cat > "$SS/scripts/ablate.sh" <<'STANDIN'
#!/bin/bash
# harness-lifecycle-check.sh's stand-in for ablate.sh (slotsstop, #1130).
patch=${*: -1}
name=$(basename "$patch" .patch)
case " $* " in
*" --plan "*)
	echo "ablate: plan: the slots given are not used: a Screen: or Script: patch's boot is another tool's, which takes the machine whole (#1130)"
	exit 0 ;;
esac
trap 'echo "ablate: stopped by SIGTERM"; exit 143' TERM
: > "$(dirname "$0")/../began-$name"
for i in $(seq 30); do sleep 1; done
echo "ablate: ablated tree caught 1 of 1"
STANDIN
	chmod +x "$SS/scripts/ablate.sh"
	printf 'Kind: ablation\n' > "$SS/first.patch"
	printf 'Kind: ablation\n' > "$SS/second.patch"
	# A job of this script's, its PID the script's own: setsid would fork
	# here, and the PID be that of a parent already gone.
	"$SS/scripts/ablations-in-slots.sh" --cores 0 --out "$SS/out" \
		"$SS/first.patch" "$SS/second.patch" > "$SS/run.out" 2>&1 < /dev/null &
	ss=$!
	STARTED+=("$ss")
	for i in $(seq 1 100); do
		[ -e "$SS/began-first" ] && break
		sleep 0.1
	done
	if [ ! -e "$SS/began-first" ]; then
		say slotsstop "the first stand-in never began ($SS/run.out)" "NOT ASKED"
	else
		kill -TERM "$ss" 2>/dev/null
		if ended_within "$ss" 15; then
			wait "$ss"
			src=$?
			first=$(grep -q 'stopped by SIGTERM' "$SS/out/first.out" 2>/dev/null && echo stopped || echo 'not stopped')
			second=$([ -e "$SS/began-second" ] && echo begun || echo 'never begun')
			if [ $src = 130 ] && [ "$first" = stopped ] && [ "$second" = 'never begun' ]; then
				say slotsstop "sent SIGTERM while its first ablation ran: exit 130, the first stopped, the second never begun" PASS
			else
				say slotsstop "sent SIGTERM while its first ablation ran: exit $src, the first $first, the second $second ($SS/run.out)" WRONG
			fi
		else
			say slotsstop "sent SIGTERM while its first ablation ran, still running 15 s later, the second $([ -e "$SS/began-second" ] && echo begun || echo 'not begun yet') ($SS/run.out)" WRONG
		fi
		# what a script that did not stop leaves: it, and the stand-in it waits on
		for c in $(ps -o pid= --ppid "$ss" 2>/dev/null); do
			kill -KILL "$c" 2>/dev/null
		done
		kill -KILL "$ss" 2>/dev/null
		wait "$ss" 2>/dev/null
	fi
fi

# #1165: a run's Script: lines are one command, which one patch of the run
# has.  ablate.sh took them from every patch, a base's first, and a widen with
# the same line as the ablation over it handed the script its own path:
# 1165-terminal-action-skipped and 1165-ush-spawns-without-the-terminal ended
# with status 2 at their first boot.  Patches made here, each a new file of its
# own, so that they apply to any tree: a widen with `Script:
# scripts/self-test-words.py', an ablation over it with the same line, whose
# --plan and --check must both be refused, 2, naming the two; an ablation over
# the same widen with no Script: line, as 1009-uart-ring-wait-by-the-clock-alone
# is, which must be planned; and that one with an ablation of its own lines
# beside it, two chains, which --check asks each alone and must pass.  The
# script named is never run: nothing is built or booted.  It is one of the
# tree's, which names --kvm and --tcg, as ablate.sh asks of every Script: since
# #1118: scripts/onecommand-probe.sh, which no tree has, would be refused.
if wanted onecommand; then
	OC=$OUT/onecommand
	rm -rf "$OC"
	mkdir -p "$OC/dir"
	oc_patch() {	# NAME KIND HEADER-LINE...
		local n=$1 k=$2
		shift 2
		printf '%s\n' "Kind: $k" "Issue: #1165" "$@" "" \
			"diff --git a/onecommand-$n b/onecommand-$n" "new file mode 100644" \
			"--- /dev/null" "+++ b/onecommand-$n" "@@ -0,0 +1 @@" "+$n" > "$OC/$n.patch"
	}
	oc_patch 9999-oc-widen widen "Holds open: nothing -- the widen of the onecommand check" \
		"Premise: none -- nothing is booted" "Script: scripts/self-test-words.py"
	oc_patch 9999-oc-doubled ablation "Over: 9999-oc-widen.patch" \
		"Takes out: nothing -- an ablation of the onecommand check, with the Script: line its widen has" \
		"Script: scripts/self-test-words.py" "Expect: ^onecommand probe"
	oc_patch 9999-oc-held ablation "Over: 9999-oc-widen.patch" \
		"Takes out: nothing -- an ablation of the onecommand check, whose widen has its Script: line" \
		"Expect: ^onecommand probe"
	oc_patch 9999-oc-alone ablation \
		"Takes out: nothing -- an ablation of the onecommand check, with a Script: line and no base" \
		"Script: scripts/self-test-words.py" "Expect: ^onecommand probe"
	oc_ablate() {	# OUTPUT-NAME ABLATE-ARGUMENT...
		local o=$1
		shift
		(cd "$REPO" && UROS_ABLATE_DIR="$OC/dir" UROS_ABLATE_REF_BUILD="$BUILD" \
			scripts/ablate.sh "$@") > "$OC/$o.out" 2>&1
	}
	both='^ablate: 9999-oc-widen.patch and 9999-oc-doubled.patch both have Script: lines'
	oc_ablate plan --plan "$OC/9999-oc-doubled.patch"
	r=$?
	if [ $r = 2 ] && grep -q "$both" "$OC/plan.out"; then
		say "onecommand plan" "--plan of an ablation over a widen, each with the same Script: line: refused, 2, naming both" PASS
	else
		say "onecommand plan" "--plan of an ablation over a widen, each with the same Script: line: it came back $r without naming the two ($OC/plan.out)" WRONG
	fi
	oc_ablate check --check "$OC/9999-oc-doubled.patch"
	r=$?
	if [ $r = 2 ] && grep -q "$both" "$OC/check.out"; then
		say "onecommand check" "--check of an ablation over a widen, each with the same Script: line: refused, 2, naming both" PASS
	else
		say "onecommand check" "--check of an ablation over a widen, each with the same Script: line: it came back $r without naming the two ($OC/check.out)" WRONG
	fi
	oc_ablate held --plan "$OC/9999-oc-held.patch"
	r=$?
	if [ $r = 0 ] && grep -q '^ablate: plan: scripts/self-test-words.py is run, given: *$' "$OC/held.out"; then
		say "onecommand held" "--plan of an ablation whose widen alone has the Script: line: planned, 0, the script given nothing" PASS
	else
		say "onecommand held" "--plan of an ablation whose widen alone has the Script: line: it came back $r ($OC/held.out)" WRONG
	fi
	oc_ablate chains --check "$OC/9999-oc-held.patch" "$OC/9999-oc-alone.patch"
	r=$?
	if [ $r = 0 ]; then
		say "onecommand chains" "--check of two chains given together, each with one patch of Script: lines: each checked alone, 0" PASS
	else
		say "onecommand chains" "--check of two chains given together, each with one patch of Script: lines: it came back $r ($OC/chains.out)" WRONG
	fi
fi

# #1117: scripts/bundle-pairs.py, which ci/job.sh and the merge test ask before
# they boot, asked of the tree, which must pass, and of bundles and a harness
# made here: a bundle with a test no pair names must be refused, 1, naming it;
# and a pair whose lines say its test by another name counts only when its
# fourth argument names the program, as dma_reclaim_test's and hal_bar_test's
# do.  Nothing is built or booted.
if wanted bundlepairs; then
	BP=$OUT/bundlepairs
	rm -rf "$BP"
	mkdir -p "$BP"
	bp() {	# OUTPUT-NAME ARGUMENT...
		local o=$1
		shift
		python3 "$REPO/scripts/bundle-pairs.py" "$@" > "$BP/$o.out" 2>&1
	}
	bp tree
	r=$?
	if [ $r = 0 ] && grep -q '^bundle-pairs: every program of [1-9][0-9]* bundle(s), ' "$BP/tree.out"; then
		say "bundlepairs tree" "every program of the tree's bundles: $(sed -n 's/^bundle-pairs: every program of \([0-9]* bundle(s), [0-9]* in all\).*/\1/p' "$BP/tree.out"), each paired or no test, 0" PASS
	else
		say "bundlepairs tree" "the tree's bundles: it came back $r -- $(grep -c -- '-- WRONG' "$BP/tree.out") program(s) with no pair: $(sed -n 's/^bundle-pairs: \([a-z0-9_]*\), .*/\1/p' "$BP/tree.out" | tr '\n' ' ')($BP/tree.out)" WRONG
	fi
	printf '%s\n' "name_server name_server" "cap_server cap_server" "-H bp9999_pairless_test bp9999_pairless_test" > "$BP/unpaired.conf"
	bp unpaired --conf "$BP/unpaired.conf"
	r=$?
	if [ $r = 1 ] && grep -q '^bundle-pairs: bp9999_pairless_test, .* -- WRONG' "$BP/unpaired.out"; then
		say "bundlepairs unpaired" "a bundle starting a test no pair names: refused, 1, naming it" PASS
	else
		say "bundlepairs unpaired" "a bundle starting a test no pair names: it came back $r without naming it ($BP/unpaired.out)" WRONG
	fi
	printf '%s\n' "cap_server cap_server" "bp9999_renamed_test bp9999_renamed_test" > "$BP/renamed.conf"
	printf '%s\n' "must_report 'bp9999: started' 'bp9999: [0-9]* of [0-9]* arms passed' \\" \
		"	'A test whose lines say it by another name.' \\" "	'bp9999_renamed_test'" > "$BP/named.sh"
	printf '%s\n' "must_report 'bp9999: started' 'bp9999: [0-9]* of [0-9]* arms passed' \\" \
		"	'A test whose lines say it by another name.'" > "$BP/unnamed.sh"
	bp named --conf "$BP/renamed.conf" --harness "$BP/named.sh"
	r=$?
	bp unnamed --conf "$BP/renamed.conf" --harness "$BP/unnamed.sh"
	s=$?
	if [ $r = 0 ] && [ $s = 1 ] && grep -q '^bundle-pairs: bp9999_renamed_test, .* -- WRONG' "$BP/unnamed.out"; then
		say "bundlepairs renamed" "a pair whose lines say its test by another name: paired, 0, with its fourth argument the program's name; refused, 1, without it" PASS
	else
		say "bundlepairs renamed" "a pair whose lines say its test by another name: $r with its fourth argument the program's name, $s without ($BP/named.out, $BP/unnamed.out)" WRONG
	fi
fi

# ── endwrong ──────────────────────────────────────────────────────────
# #1117: a test's own failure ends its pair, and a WRONG is shown as one.
# preempt_test's, fpu_stress's, state_test's and ast_test's pairs ended at
# PASS alone, and sig_test's at its count of no failures, so a test that ended
# in its own failure was said never to have ended; and must_report exits
# before the list of unexplained lines, so its WRONG was in no line of the
# verdict.  A stand-in in front of the real qemu prints a boot of entry 14 to
# its end, as runend's end does, and its log, with a test's lines put in after
# state_test's, is judged by --judge.  The lines are the kernel's and the
# programs' own, from their logs or their sources:
#   pass         each of the five started and passed: passed;
#   sig          sig_test's FAIL and its count of one failure,
#   signoproc    sig_test's WRONG when proc_server never came, and no count,
#   preempt, fpu, state, ast   the test's start and its WRONG, fpu_stress's and
#                state_test's with their summaries of failures: FAILED, the
#                failure among the unexplained lines and no pair said unended;
#   fpufour      fpu_stress started with four threads, and nothing more: FAILED,
#                never ended -- a start a count in its pattern did not see;
#   stateflavour state_test's second half started, and only the flavour
#                dispatch's PASS, of a count `PASS — 11' took: FAILED, never
#                ended;
#   quiet        act_test started, an arm's WRONG, and nothing more: FAILED,
#                never ended, the WRONG beneath as unexplained.
if wanted endwrong; then
	EW=$OUT/endwrong
	mkdir -p "$EW/bin"
	{
		echo '#!/bin/bash'
		echo '# A guest of entry 14 whose log the endwrong check makes its own from (#1117).'
		echo 'echo "UrMach x86-64: reached 32-bit multiboot entry"'
		echo 'echo "UrMach x86-64: entering setup_main"'
		echo 'echo "startup: first thread"'
		echo 'echo "state_test: PASS — 54 checks on the flavour dispatch: counts, refusals, and 44 words of registers out and back (#408)"'
		echo 'echo "cow_test: started"'
		echo 'echo "cow_test: 3 of 3 arms passed"'
		echo 'while :; do sleep 1 & wait $!; done'
	} > "$EW/bin/qemu-system-x86_64"
	chmod +x "$EW/bin/qemu-system-x86_64"
	KEPT_PATH=$PATH
	PATH=$EW/bin:$PATH
	UROS_X86_64_LOG="$EW/base.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
		--entry 14 120 > "$EW/base.out" 2>&1
	ew_rc_base=$?
	PATH=$KEPT_PATH
	ew_head() {	# FILE: the verdict's first line
		grep -m1 -E '^  (passed|FAILED|NOT SEEN WHOLE)' "$1" || echo "no verdict"
	}
	ew_make() {	# NAME LINE...: the base's log with LINEs after state_test's
		local n=$1
		shift
		awk -v extra="$(printf '%s\n' "$@")" '{ print } /^state_test: / { print extra }' \
			"$EW/base.log" > "$EW/$n.log"
	}
	EW_PRE_START='preempt_test: starting — three threads bound to processor 0, clock hpet at 100 Hz'
	EW_FPU_START='fpu_stress: 3 threads on processor 1, one vector pattern each, watched from processor 3 (XSAVEOPT/XRSTOR)'
	EW_STATE_START='state_test: the target is parked on processor 0 with TH_RUN clear; asking it for its registers'
	EW_AST_START='ast_test: arming AST_APC inside the assert_wait window on processor 0, 20 times — an unfixed kernel cannot finish the first (#463)'
	EW_SIG_START='=== sig_test (proc_server v0.2.0/v0.3.0/v0.4.0 / #238 + #239 + #240) ==='
	if [ "$ew_rc_base" != 0 ] ||
	   ! grep -q '^  passed: reached the end, nothing unexplained' "$EW/base.out"; then
		say endwrong "the stand-in's run to entry 14's end did not pass as it is: exit $ew_rc_base, $(ew_head "$EW/base.out") ($EW/base.out), so nothing made from it could be asked" "NOT ASKED"
	else
		ew_make pass "$EW_PRE_START" \
			'preempt_test: PASS — processor 0 was taken from a running thread and given to another 201 times in 200 ticks, where a slice of 10000 us promises about 200 (#723)' \
			"$EW_FPU_START" \
			'fpu_stress: PASS — 3 threads shared processor 1 for a second, each with a pattern of its own in the 256 bits of all sixteen vector registers, and each read its own back (XSAVEOPT/XRSTOR)' \
			"$EW_STATE_START" \
			'state_test: PASS — 11 checks through thread_get_state and thread_set_state on a stopped thread: the caller refused, the target held, and the registers out and back (#408)' \
			"$EW_AST_START" \
			"ast_test: PASS — AST_APC was still pending after an interrupt's return to ring 0 on processor 0 in 20 of 20 windows with a wait outstanding, and in 20 at preemption level zero (#463)" \
			"$EW_SIG_START" '=== sig_test: 15 PASS, 0 FAIL ==='
		ew_make sig "$EW_SIG_START" '  FAIL: SIGXCPU did not end a task with no signal port (line 446)' \
			'=== sig_test: 14 PASS, 1 FAIL ==='
		ew_make signoproc "$EW_SIG_START" '  sig_test: proc_server never appeared -- WRONG'
		ew_make preempt "$EW_PRE_START" \
			'preempt_test: WRONG — processor 0 changed hands 50 times in 200 ticks, where a slice of 10000 us promises about 200 (#723)'
		ew_make fpu "$EW_FPU_START" \
			'fpu_stress: WRONG — thread 2 held pattern 0x0202020202020202 and read back differences 0x00000000000000ff: vector state did not survive being taken off the processor (#408)' \
			'fpu_stress: 1 of 3 threads came back wrong'
		ew_make state "$EW_STATE_START" \
			'state_test: WRONG — a kernel thread with no user frame reported registers through thread_get_state (#408)' \
			"state_test: WRONG — the refused thread_get_state wrote into the caller's buffer (#408)" \
			'state_test: 2 of 11 checks through the entry points failed'
		ew_make ast "$EW_AST_START" \
			"ast_test: WRONG — 3 of 20 rounds after thirty seconds, armed 4 times: the probe is wedged, which is this defect's quiet face (#463)"
		ew_make fpufour 'fpu_stress: 4 threads on processor 1, one vector pattern each, watched from processor 3 (XSAVEOPT/XRSTOR)'
		ew_make stateflavour "$EW_STATE_START"
		sed -i 's/^state_test: PASS — 54 checks on the flavour dispatch/state_test: PASS — 112 checks on the flavour dispatch/' \
			"$EW/stateflavour.log"
		ew_make quiet 'act_test: started (#475, #474)' \
			'act_test: [42] the message came back as id 42, 48 bytes — WRONG (#870)'
		for n in pass sig signoproc preempt fpu state ast fpufour stateflavour quiet; do
			"$REPO/scripts/run-x86_64.sh" --judge "$EW/$n.log" > "$EW/$n.judge" 2>&1
			eval "ew_rc_$n=\$?"
		done
		if [ "$ew_rc_pass" = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$EW/pass.judge"; then
			say "endwrong pass" "the five started and passed: passed" PASS
		else
			say "endwrong pass" "the five started and passed: exit $ew_rc_pass, $(ew_head "$EW/pass.judge") ($EW/pass.judge)" WRONG
		fi
		for n in sig signoproc preempt fpu state ast; do
			case $n in
			sig)	what="sig_test's FAIL and its count of one failure"
				want='=== sig_test: 14 PASS, 1 FAIL ===' ;;
			signoproc) what="sig_test's WRONG when proc_server never came"
				want='sig_test: proc_server never appeared -- WRONG' ;;
			preempt) what="preempt_test started and its WRONG"
				want='preempt_test: WRONG — processor 0 changed hands 50 times' ;;
			fpu)	what="fpu_stress started, its WRONG and its summary"
				want='fpu_stress: WRONG — thread 2 held pattern' ;;
			state)	what="state_test's second half started, its WRONGs and its summary"
				want='state_test: WRONG — a kernel thread with no user frame' ;;
			ast)	what="ast_test started and its WRONG"
				want='ast_test: WRONG — 3 of 20 rounds after thirty seconds' ;;
			esac
			eval "rc=\$ew_rc_$n"
			if [ "$rc" = 1 ] && grep -q '^  FAILED: [0-9]* unexplained:$' "$EW/$n.judge" &&
			   grep -qF -- "$want" "$EW/$n.judge" && ! grep -q 'never did' "$EW/$n.judge"; then
				say "endwrong $n" "$what: FAILED, the failure among the unexplained lines" PASS
			else
				say "endwrong $n" "$what: exit $rc, $(ew_head "$EW/$n.judge") ($EW/$n.judge)" WRONG
			fi
		done
		if [ "$ew_rc_fpufour" = 1 ] &&
		   grep -q "^  FAILED: 'fpu_stress: .* never did" "$EW/fpufour.judge"; then
			say "endwrong fpufour" "fpu_stress started with four threads, and nothing more: FAILED, never ended" PASS
		else
			say "endwrong fpufour" "fpu_stress started with four threads, and nothing more: exit $ew_rc_fpufour, $(ew_head "$EW/fpufour.judge") ($EW/fpufour.judge)" WRONG
		fi
		if [ "$ew_rc_stateflavour" = 1 ] &&
		   grep -q "^  FAILED: 'state_test: the target is parked' appeared and .* never did" "$EW/stateflavour.judge"; then
			say "endwrong stateflavour" "state_test's second half started, and only the flavour dispatch's PASS of 112: FAILED, never ended" PASS
		else
			say "endwrong stateflavour" "state_test's second half started, and only the flavour dispatch's PASS of 112: exit $ew_rc_stateflavour, $(ew_head "$EW/stateflavour.judge") ($EW/stateflavour.judge)" WRONG
		fi
		if [ "$ew_rc_quiet" = 1 ] &&
		   grep -q "^  FAILED: 'act_test: started' appeared and .* never did" "$EW/quiet.judge" &&
		   grep -q '^          and 1 unexplained (#1117):$' "$EW/quiet.judge" &&
		   grep -qF -- 'act_test: [42] the message came back as id 42, 48 bytes — WRONG (#870)' "$EW/quiet.judge"; then
			say "endwrong quiet" "act_test started, an arm's WRONG and nothing more: FAILED, never ended, the WRONG beneath" PASS
		else
			say "endwrong quiet" "act_test started, an arm's WRONG and nothing more: exit $ew_rc_quiet, $(ew_head "$EW/quiet.judge"), the WRONG $(grep -qF -- 'the message came back as id 42' "$EW/quiet.judge" && echo shown || echo 'not shown') ($EW/quiet.judge)" WRONG
		fi
	fi
fi

# ── flavourlog ────────────────────────────────────────────────────────
# #1117: the build's flavour (#485) is read from the log.  The verdict read it
# from the cache of the build beside the harness that judged, so one log had
# two verdicts on two machines: ~/uros-tests/1037/x86-release.log passed live,
# and judged beside a development build it failed on #1000's pair.  A stand-in
# in front of the real qemu prints a boot of entry 14 to its end, as runend's
# end does, and the run's conditions must say its build's flavour.  A copy of
# its log in which bootstrap loads a program, and no self-test a development
# build makes says a line, is given conditions that say development, that say
# release and that say nothing, and each is judged by --judge beside two
# builds that are a cache each, one development and one release:
#   cond          the run's conditions say the flavour of the build this
#                 check is given;
#   devdev devrel development in the log: FAILED beside either, the same
#                 pair unended;
#   reldev relrel release in the log: passed beside either, the verdict
#                 saying that a release build was asked nothing only a
#                 development build makes;
#   olddev oldrel nothing in the log: judged by the build beside it, FAILED
#                 and passed, the verdict saying where it read the flavour.
if wanted flavourlog; then
	FL=$OUT/flavourlog
	mkdir -p "$FL/bin" "$FL/development-build" "$FL/release-build"
	echo 'UROS_KERNEL_FLAVOR:STRING=development' > "$FL/development-build/CMakeCache.txt"
	echo 'UROS_KERNEL_FLAVOR:STRING=release' > "$FL/release-build/CMakeCache.txt"
	{
		echo '#!/bin/bash'
		echo '# A guest of entry 14 whose log the flavourlog check makes its own from (#1117).'
		echo 'echo "UrMach x86-64: reached 32-bit multiboot entry"'
		echo 'echo "UrMach x86-64: entering setup_main"'
		echo 'echo "startup: first thread"'
		echo 'echo "state_test: PASS — 54 checks on the flavour dispatch: counts, refusals, and 44 words of registers out and back (#408)"'
		echo 'echo "cow_test: started"'
		echo 'echo "cow_test: 3 of 3 arms passed"'
		echo 'while :; do sleep 1 & wait $!; done'
	} > "$FL/bin/qemu-system-x86_64"
	chmod +x "$FL/bin/qemu-system-x86_64"
	KEPT_PATH=$PATH
	PATH=$FL/bin:$PATH
	UROS_X86_64_LOG="$FL/base.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
		--entry 14 120 > "$FL/base.out" 2>&1
	fl_rc_base=$?
	PATH=$KEPT_PATH
	fl_head() {	# FILE: the verdict's first line
		grep -m1 -E '^  (passed|FAILED|NOT SEEN WHOLE)' "$1" || echo "no verdict"
	}
	fl_want=$(sed -n 's/^UROS_KERNEL_FLAVOR:[A-Z]*=//p' "$BUILD/CMakeCache.txt" 2>/dev/null)
	fl_want=${fl_want:-development}
	if [ "$fl_rc_base" != 0 ] ||
	   ! grep -q '^  passed: reached the end, nothing unexplained' "$FL/base.out"; then
		say flavourlog "the stand-in's run to entry 14's end did not pass as it is: exit $fl_rc_base, $(fl_head "$FL/base.out") ($FL/base.out), so nothing made from it could be asked" "NOT ASKED"
	else
		fl_said=$(sed -n 's/^  flavour:      //p' "$FL/base.log" | tail -n 1)
		if [ "${fl_said%%[ ,:]*}" = "$fl_want" ]; then
			say "flavourlog cond" "the run's conditions say its build's flavour, $fl_want: \"$fl_said\"" PASS
		else
			say "flavourlog cond" "the run's conditions say ${fl_said:-no flavour}, where its build's cache says $fl_want ($FL/base.log)" WRONG
		fi
		# The copies: bootstrap loads a program, and the field is written
		# anew after the build's, or not at all.
		for f in dev rel old; do
			awk -v f=$f '
				/^  flavour:      / { next }
				{ print }
				/^state_test: / { print "bootstrap: loading /dev/boot_device/mach_servers/cap_server" }
				/^  build:        / && f == "dev" { print "  flavour:      development, the stand-in of the flavourlog check" }
				/^  build:        / && f == "rel" { print "  flavour:      release, the stand-in of the flavourlog check" }
			' "$FL/base.log" > "$FL/$f.log"
			for b in development release; do
				UROS_BUILD_DIR="$FL/$b-build" "$REPO/scripts/run-x86_64.sh" --judge "$FL/$f.log" \
					> "$FL/$f-$b.judge" 2>&1
				eval "fl_rc_${f}_$b=\$?"
			done
		done
		fl_dd=$(fl_head "$FL/dev-development.judge")
		fl_dr=$(fl_head "$FL/dev-release.judge")
		if [ "$fl_rc_dev_development" = 1 ] && [ "$fl_rc_dev_release" = 1 ] &&
		   printf '%s\n' "$fl_dd" | grep -q "^  FAILED: 'bootstrap: loading \[^0-9\]' appeared and .* never did" &&
		   [ "$fl_dd" = "$fl_dr" ]; then
			say "flavourlog devdev devrel" "development in the log: FAILED beside a development build and beside a release one, the same pair unended" PASS
		else
			say "flavourlog devdev devrel" "development in the log: exit $fl_rc_dev_development beside a development build, $fl_dd; exit $fl_rc_dev_release beside a release one, $fl_dr ($FL/dev-*.judge)" WRONG
		fi
		fl_rel_said='^  a release build, as its conditions say: '
		if [ "$fl_rc_rel_development" = 0 ] && [ "$fl_rc_rel_release" = 0 ] &&
		   grep -q '^  passed: reached the end, nothing unexplained' "$FL/rel-development.judge" &&
		   grep -q '^  passed: reached the end, nothing unexplained' "$FL/rel-release.judge" &&
		   grep -q "$fl_rel_said" "$FL/rel-development.judge" &&
		   grep -q "$fl_rel_said" "$FL/rel-release.judge"; then
			say "flavourlog reldev relrel" "release in the log: passed beside a development build and beside a release one, the verdict saying a release build is asked nothing only a development one makes" PASS
		else
			say "flavourlog reldev relrel" "release in the log: exit $fl_rc_rel_development beside a development build, $(fl_head "$FL/rel-development.judge"); exit $fl_rc_rel_release beside a release one, $(fl_head "$FL/rel-release.judge") ($FL/rel-*.judge)" WRONG
		fi
		if [ "$fl_rc_old_development" = 1 ] && [ "$fl_rc_old_release" = 0 ] &&
		   grep -q "^  flavour: development, read from $FL/development-build's cache" "$FL/old-development.judge" &&
		   grep -q "^  flavour: release, read from $FL/release-build's cache" "$FL/old-release.judge"; then
			say "flavourlog olddev oldrel" "nothing in the log: judged by the build beside it, FAILED and passed, the verdict saying where it read the flavour" PASS
		else
			say "flavourlog olddev oldrel" "nothing in the log: exit $fl_rc_old_development beside a development build, $(fl_head "$FL/old-development.judge"); exit $fl_rc_old_release beside a release one, $(fl_head "$FL/old-release.judge"); the source said: $(grep -c '^  flavour: .*, read from ' "$FL"/old-*.judge | tr '\n' ' ')" WRONG
		fi
	fi
fi

# ── i386flavour ───────────────────────────────────────────────────────
# #1117: suite-i386.sh's --judge read the flavour from the cache beside it as
# run-x86_64.sh's did, and the i386 suite's logs are run-qemu.sh's, whose
# conditions say it now.  i386judge's passing log, which says none of the
# self-tests bootstrap and the name server make in a development build, is
# given conditions:
#   reldev  that say release, judged beside a development build: PASSED;
#   devrel  that say development, beside a release one: FAILED, bootstrap's
#           self-test of notifications never said;
#   old     none, beside a release build: PASSED, saying the flavour was read
#           from that build's cache.
if wanted i386flavour; then
	I8=$OUT/i386flavour
	mkdir -p "$I8/development-build" "$I8/release-build"
	echo 'UROS_KERNEL_FLAVOR:STRING=development' > "$I8/development-build/CMakeCache.txt"
	echo 'UROS_KERNEL_FLAVOR:STRING=release' > "$I8/release-build/CMakeCache.txt"
	printf '%s\n' \
		'pthread_test: ALL 23 TESTS PASSED' \
		'cap_test: ALL TESTS PASSED' \
		'(hello_server): exec tests: started' \
		'(hello_server): spawned /hello_dyn pid=7 task=0x1b03' \
		'hello_dyn: reached main via ld-musl' \
		'(hello_server): spawned /dlopen_test pid=8 task=0x1c03' \
		'dlopen_test: PASS — dlopen end-to-end works' \
		'(hello_server): exec tests: 4 of 4 arms passed' \
		'(hello_server): console: a NUL in the middle of this line went out' \
		'(hello_server): console: a line of 155 characters, more than the 80 bytes musl formats at a time unbuffered, with a conversion after them: this one (#764)' \
		'  protected payload: 3 PASS, 0 FAIL' \
		'=== Benchmark complete ===' > "$I8/lines"
	for f in rel dev; do
		case $f in
		rel)	fw=release ;;
		*)	fw=development ;;
		esac
		{
			echo '=== run conditions (#516) ==='
			echo '  target:       i386'
			echo "  flavour:      $fw, the stand-in of the i386flavour check"
			echo '=== end run conditions ==='
			cat "$I8/lines"
		} > "$I8/$f.log"
	done
	i8_judge() {	# NAME LOG BUILD
		UROS_BUILD_DIR="$I8/$3-build" "$REPO/scripts/suite-i386.sh" --judge "$2" > "$I8/$1.out" 2>&1
		eval "i8_rc_$1=\$?"
	}
	i8_judge reldev "$I8/rel.log" development
	i8_judge devrel "$I8/dev.log" release
	i8_judge old "$I8/lines" release
	if [ "$i8_rc_reldev" = 0 ] && grep -q ': PASSED$' "$I8/reldev.out"; then
		say "i386flavour reldev" "release in the log, beside a development build: PASSED" PASS
	else
		say "i386flavour reldev" "release in the log, beside a development build: exit $i8_rc_reldev, $(tail -n 1 "$I8/reldev.out") ($I8/reldev.out)" WRONG
	fi
	if [ "$i8_rc_devrel" = 1 ] &&
	   grep -q "never said: bootstrap: making the four notifications it does not ask for" "$I8/devrel.out"; then
		say "i386flavour devrel" "development in the log, beside a release build: FAILED, bootstrap's self-test of notifications never said" PASS
	else
		say "i386flavour devrel" "development in the log, beside a release build: exit $i8_rc_devrel, $(tail -n 1 "$I8/devrel.out") ($I8/devrel.out)" WRONG
	fi
	if [ "$i8_rc_old" = 0 ] && grep -q "flavour release, read from $I8/release-build's cache" "$I8/old.out"; then
		say "i386flavour old" "no conditions, beside a release build: PASSED, saying where it read the flavour" PASS
	else
		say "i386flavour old" "no conditions, beside a release build: exit $i8_rc_old, $(tail -n 1 "$I8/old.out"), the source $(grep -q "read from $I8/release-build's cache" "$I8/old.out" && echo said || echo 'not said') ($I8/old.out)" WRONG
	fi
fi

# ── keyedpairs ────────────────────────────────────────────────────────
# #1117: a pair whose lines name a device is asked of each device apart.  It
# was asked by grep, start and end anywhere in the log, so one chora's "drives
# the device" closed every chora's claim -- with --testdev, crash_probe's five
# "did not take the device" closed it on every boot -- and the HAL's stop of
# one driver closed a stop of another.  A stand-in in front of the real qemu
# prints a boot of entry 14 to its end, as runend's end does, and the HAL's and
# the choras' lines of a boot of #964's entry 70 under KVM at four processors
# (~/uros-tests/964/boot-passo4-e70-amd-kvm-4.log), put in after state_test's,
# are judged by --judge -- all but its "/" is served, which opens pairs on the
# disk's pools that a boot of that tree had no line for:
#   pass     as that boot said them: passed;
#   two      without crash_probe's five ends: FAILED, its device unended;
#   again    without its fifth: FAILED, its device with five starts and four
#            ends -- the HAL starts a chora again, and it claims again;
#   stops    with a stop of edu's driver the HAL never ended: FAILED, the HAL
#            stopping a driver, edu's device unended;
#   card     with a second card the HAL decided otherwise at its scan:
#            FAILED, the HAL on the network card, that card's device unended;
#   load     a chora whose module did not load and nothing else: passed, the
#            line chora says taken as its end -- the pair asked for "modules/
#            ... did not load", which chora has not said since it was given
#            its module, and another chora's end stood in for it.
# And live, stand-ins whose chora on the card drives it and whose crash_probe
# claimed its device:
#   loop     and never ended: the run does not end at cow_test's line, which
#            ends entry 14, and is cut short, waiting for crash_probe's device;
#   loopend  and ended: the run ends at that line, and passes.
KEYED_S=20
if wanted keyedpairs; then
	KP=$OUT/keyedpairs
	mkdir -p "$KP"
	kp_stand_in() {	# NAME LINE...: a guest of entry 14 printing LINEs before cow_test's
		local n=$1
		shift
		mkdir -p "$KP/bin-$n"
		{
			echo '#!/bin/bash'
			echo "# A guest of entry 14 whose run is the keyedpairs check's $n (#1117)."
			echo 'echo "UrMach x86-64: reached 32-bit multiboot entry"'
			echo 'echo "UrMach x86-64: entering setup_main"'
			echo 'echo "startup: first thread"'
			echo 'echo "state_test: PASS — 54 checks on the flavour dispatch: counts, refusals, and 44 words of registers out and back (#408)"'
			for l in "$@"; do
				printf 'echo %q\n' "$l"
			done
			echo 'echo "cow_test: started"'
			echo 'echo "cow_test: 3 of 3 arms passed"'
			echo 'while :; do sleep 1 & wait $!; done'
		} > "$KP/bin-$n/qemu-system-x86_64"
		chmod +x "$KP/bin-$n/qemu-system-x86_64"
		KEPT_PATH=$PATH
		PATH=$KP/bin-$n:$PATH
		UROS_X86_64_LOG="$KP/$n.log" "$REPO/scripts/run-x86_64.sh" "${KVM[@]}" \
			--entry 14 "$KEYED_S" > "$KP/$n.out" 2>&1
		eval "kp_rc_$n=\$?"
		PATH=$KEPT_PATH
	}
	kp_head() {	# FILE: the verdict's first line
		grep -m1 -E '^  (passed|FAILED|NOT SEEN WHOLE)' "$1" || echo "no verdict"
	}
	kp_stand_in base
	if [ "$kp_rc_base" != 0 ] ||
	   ! grep -q '^  passed: reached the end, nothing unexplained' "$KP/base.out"; then
		say keyedpairs "the stand-in's run to entry 14's end did not pass as it is: exit $kp_rc_base, $(kp_head "$KP/base.out") ($KP/base.out), so nothing made from it could be asked" "NOT ASKED"
	else
		# #964's lines, as that boot said them.
		CRASH_CLAIM='crash_probe@00:07.0: claimed 00:07.0, 1b36:0005 of class 0x00ff00'
		CRASH_END='crash_probe@00:07.0: crash_probe did not take the device'
		{
			echo "hal: 00:02.0 8086:10d3 class 020000: no module of the bundle's net declares it; the disk's are read once \"/\" is served"
			echo 'hal: 00:06.0 1234:11e8 class 00ff00: misc/edu_probe.so declares it, and its chora is started'
			echo 'hal: 00:07.0 1b36:0005 class 00ff00: misc/crash_probe.so declares it, and its chora is started'
			echo "$CRASH_CLAIM"
			echo 'edu_probe@00:06.0: claimed 00:06.0, 1234:11e8 of class 0x00ff00'
			echo "$CRASH_END"
			echo 'edu_probe@00:06.0: edu_probe drives the device'
			for i in 1 2 3 4; do
				echo 'hal: the chora of 00:07.0 has ended (#964)'
				echo "hal: the chora of 00:07.0, misc/crash_probe.so, is started again in $((100 << (i - 1))) ms, after $i start(s) (#964)"
				echo "hal: the chora of 00:07.0 is started again: start $((i + 1)) (#964)"
				echo "$CRASH_CLAIM"
				echo "$CRASH_END"
			done
			echo 'hal: the chora of 00:07.0 has ended (#964)'
			echo 'hal: the chora of 00:07.0 died soon after each of its last 5 starts: it is not started again (#964)'
			echo 'hal: 00:02.0 8086:10d3 class 020000: net/chora_probe.so, on the disk, declares it, and its chora is started'
			echo 'chora_probe@00:02.0: claimed 00:02.0, 8086:10d3 of class 0x020000'
			echo 'chora_probe@00:02.0: chora_probe drives the device'
			echo 'hal: the chora of 00:02.0 has ended (#964)'
			echo 'hal: the chora of 00:02.0, net/chora_probe.so, is started again in 100 ms, after 1 start(s) (#964)'
			echo 'hal: the chora of 00:02.0 is started again: start 2 (#964)'
			echo 'chora_probe@00:02.0: claimed 00:02.0, 8086:10d3 of class 0x020000'
			echo 'chora_probe@00:02.0: chora_probe drives the device'
			echo 'hal: the chora of 00:02.0 is stopped on request, after 2 start(s) (#964)'
			echo 'hal: the chora of 00:02.0 has ended (#964)'
			echo 'hal: the chora of 00:02.0 was stopped on request: it is not started again (#964)'
			echo 'hal: the chora of 00:02.0 is started on request, with net/chora_probe.so: start 3 (#964)'
			echo 'chora_probe@00:02.0: claimed 00:02.0, 8086:10d3 of class 0x020000'
			echo 'chora_probe@00:02.0: chora_probe drives the device'
		} > "$KP/lines-964"
		kp_make() {	# NAME LINES-FILE: the base's log with the lines after state_test's
			awk -v f="$2" '{ print } /^state_test: / { while ((getline l < f) > 0) print l }' \
				"$KP/base.log" > "$KP/$1.log"
		}
		cp "$KP/lines-964" "$KP/lines-pass"
		grep -vxF "$CRASH_END" "$KP/lines-964" > "$KP/lines-two"
		awk -v e="$CRASH_END" '$0 == e { n++; if (n == 5) next } { print }' "$KP/lines-964" > "$KP/lines-again"
		{ cat "$KP/lines-964"; echo 'hal: the chora of 00:06.0 is stopped on request, after 1 start(s) (#964)'; } > "$KP/lines-stops"
		{ cat "$KP/lines-964"; echo 'hal: 00:03.0 8086:100e class 020000: net/chora_probe.so declares it, and its chora is started'; } > "$KP/lines-card"
		printf '%s\n' 'host_bridge_wrong_ops@00:00.0: claimed 00:00.0, 8086:29c0 of class 0x060000' \
			'host_bridge_wrong_ops@00:00.0: misc/host_bridge_wrong_ops.so, the module it was given, did not load' \
			> "$KP/lines-load"
		for n in pass two again stops card load; do
			kp_make $n "$KP/lines-$n"
			"$REPO/scripts/run-x86_64.sh" --judge "$KP/$n.log" > "$KP/$n.judge" 2>&1
			eval "kp_rc_$n=\$?"
		done
		for n in pass load; do
			eval "rc=\$kp_rc_$n"
			case $n in
			pass)	what="#964's HAL and choras as that boot said them" ;;
			*)	what="a chora whose module did not load, and nothing else" ;;
			esac
			if [ "$rc" = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$KP/$n.judge"; then
				say "keyedpairs $n" "$what: passed" PASS
			else
				say "keyedpairs $n" "$what: exit $rc, $(kp_head "$KP/$n.judge") ($KP/$n.judge)" WRONG
			fi
		done
		for n in two again stops card; do
			case $n in
			two)	what="without crash_probe's five ends"
				pair="'@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\\.[0-7]: claimed '"
				dev='00:07.0, 5 start(s) and 0 end(s)' ;;
			again)	what="without crash_probe's fifth end"
				pair="'@[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\\.[0-7]: claimed '"
				dev='00:07.0, 5 start(s) and 4 end(s)' ;;
			stops)	what="with a stop of edu's driver the HAL never ended"
				pair="'hal: the chora of [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\\.[0-7] is stopped on request'"
				dev='00:06.0, 1 start(s) and 0 end(s)' ;;
			card)	what="with a second card the HAL decided otherwise at its scan"
				pair="'hal: [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]\\.[0-7] 8086:\\(100e\\|10d3\\) class 0200[0-9a-f][0-9a-f]: '"
				dev='00:03.0, 1 start(s) and 0 end(s)' ;;
			esac
			eval "rc=\$kp_rc_$n"
			if [ "$rc" = 1 ] &&
			   grep -qF -- "  FAILED: $pair appeared and" "$KP/$n.judge" &&
			   grep -q -- ' never did, for each of these (#1117):$' "$KP/$n.judge" &&
			   grep -qxF -- "            $dev" "$KP/$n.judge"; then
				say "keyedpairs $n" "$what: FAILED, naming $dev" PASS
			else
				say "keyedpairs $n" "$what: exit $rc, $(kp_head "$KP/$n.judge") ($KP/$n.judge)" WRONG
			fi
		done
		# Live: the run's own loop.
		CARD_CLAIM='chora_probe@00:02.0: claimed 00:02.0, 8086:10d3 of class 0x020000'
		CARD_END='chora_probe@00:02.0: chora_probe drives the device'
		kp_stand_in loop "$CARD_CLAIM" "$CRASH_CLAIM" "$CARD_END"
		kp_stand_in loopend "$CARD_CLAIM" "$CRASH_CLAIM" "$CARD_END" "$CRASH_END"
		if [ "$kp_rc_loop" = 1 ] &&
		   grep -q "^  FAILED: NOTHING ARRIVED for ${KEYED_S}s" "$KP/loop.out" &&
		   grep -qF -- ', of 00:07.0, 1 start(s) and 0 end(s)' "$KP/loop.out"; then
			say "keyedpairs loop" "crash_probe claimed its device and never ended beside the card's chora that did: not ended at entry 14's end line, cut short, waiting for 00:07.0" PASS
		else
			say "keyedpairs loop" "crash_probe claimed its device and never ended beside the card's chora that did: exit $kp_rc_loop, $(kp_head "$KP/loop.out"), $(grep -c ', of 00:07.0, ' "$KP/loop.out") line(s) waiting for 00:07.0 ($KP/loop.out)" WRONG
		fi
		if [ "$kp_rc_loopend" = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$KP/loopend.out" &&
		   grep -q '^  run end:      its end line$' "$KP/loopend.log"; then
			say "keyedpairs loopend" "crash_probe and the card's chora each ended: the run ended at its end line, and passed" PASS
		else
			say "keyedpairs loopend" "crash_probe and the card's chora each ended: exit $kp_rc_loopend, $(kp_head "$KP/loopend.out"), run end: $(sed -n 's/^  run end:      //p' "$KP/loopend.log") ($KP/loopend.out)" WRONG
		fi
	fi
fi

# ── minors ────────────────────────────────────────────────────────────
# #1117's lesser holes, each fixed and asked here.  Stand-ins in front of the
# real qemu print a boot of entry 14 to its end, as runend's end does, and:
#   cutend      its end line, cow_test's count, cut by another writer (#757),
#               its rest a line later: the run ends at it and passes -- the
#               loop read the ends on the log as written, waited out its quiet
#               budget and said the run cut short;
#   accel       given -accel tcg, -accel kvm and -machine pc,accel=kvm: the
#               conditions say TCG, KVM and KVM -- any -accel was said KVM,
#               and -machine's accel= was not read;
#   header      accelkvm's verdict counts lines of the machine-dependent
#               boot, which it called self-tests;
#   gpusession  gpu_server in the bundle, bootfb driving the display, and
#               gpu_server's session said fifteen seconds after the end line,
#               past the ten run-x86_64.sh waits for qemu's monitor (#1040):
#               the run waits for it, ends and passes -- it ended at the end
#               line, and #1108's check failed it for a session about to come;
#   gpustuck    gpu_server in the bundle and no word on its display: the run
#               waits for it, and is cut short naming it;
# and by --judge, accelkvm's log with a task the kernel killed:
#   death53     at act_test [53]'s address, as [53] kills them: passed;
#   deathnear   at 0x53000001, an address [53]'s only begins: FAILED, the
#               death unexplained -- the exclusion was a substring;
#   programsaid musl_test [15] and [52] saying that their program ended, and
#               each program's lines: passed;
#   execsilent  [15] saying so and not a word of /hello_exec: FAILED, naming
#               its last line (#1123);
#   piesilent   [52] and /hello_pie, the same.
MINOR_S=20
if wanted minors; then
	MN=$OUT/minors
	mkdir -p "$MN"
	mn_stand_in() {	# NAME SCRIPT-LINES-FILE [ARGS...]: a guest of entry 14
		local n=$1 f=$2
		shift 2
		mkdir -p "$MN/bin-$n"
		{
			echo '#!/bin/bash'
			echo "# A guest of entry 14 whose run is the minors check's $n (#1117)."
			echo 'echo "UrMach x86-64: reached 32-bit multiboot entry"'
			echo 'echo "UrMach x86-64: entering setup_main"'
			echo 'echo "startup: first thread"'
			echo 'echo "state_test: PASS — 54 checks on the flavour dispatch: counts, refusals, and 44 words of registers out and back (#408)"'
			cat "$f"
			echo 'while :; do sleep 1 & wait $!; done'
		} > "$MN/bin-$n/qemu-system-x86_64"
		chmod +x "$MN/bin-$n/qemu-system-x86_64"
		KEPT_PATH=$PATH
		PATH=$MN/bin-$n:$PATH
		UROS_X86_64_LOG="$MN/$n.log" "$REPO/scripts/run-x86_64.sh" ${MN_ACC[@]+"${MN_ACC[@]}"} \
			--entry 14 "$MINOR_S" "$@" > "$MN/$n.out" 2>&1
		eval "mn_rc_$n=\$?"
		PATH=$KEPT_PATH
	}
	mn_head() {	# FILE: the verdict's first line
		grep -m1 -E '^  (passed|FAILED|NOT SEEN WHOLE)' "$1" || echo "no verdict"
	}
	printf '%s\n' 'echo "cow_test: started"' 'echo "cow_test: 3 of 3 arms passed"' > "$MN/end.sh"
	{
		echo 'echo "cow_test: started"'
		echo 'echo "cow_test: 3 of 3 ar <-cut [t:ffffc0000aaa0000]"'
		echo 'echo "lock_smoke: 1000 acquire/release cycles, counter ok (#303)"'
		echo 'echo "[t:ffffc0000aaa0000]-> ms passed"'
	} > "$MN/cutend.sh"
	{
		echo 'echo "=== gpu_server (skeleton, #194) ==="'
		echo 'echo "bootfb@00:02.0: claimed 00:02.0, 1234:1111 of class 0x030000"'
		echo 'echo "bootfb@00:02.0: bootfb drives the device"'
		echo 'echo "cow_test: started"'
		echo 'echo "cow_test: 3 of 3 arms passed"'
		echo 'sleep 15'
		echo "echo \"gpu_server: display: bootfb@00:02.0's session, 1280x800x32, 160x50 characters on 4 surfaces, drawn here and presented there (#970)\""
	} > "$MN/gpusession.sh"
	{
		echo 'echo "=== gpu_server (skeleton, #194) ==="'
		echo 'echo "cow_test: started"'
		echo 'echo "cow_test: 3 of 3 arms passed"'
	} > "$MN/gpustuck.sh"
	MN_ACC=("${KVM[@]}")
	mn_stand_in cutend "$MN/cutend.sh"
	# The three of the accelerator are given their accelerator by their own
	# words alone: the lifecycle's --kvm, which comes first, would be the one
	# each says -- acceltcg said KVM under ablate.sh's KVM arm, and accelkvm
	# and accelmachine asked nothing there (#1117, the giro of 22/12).
	MN_ACC=()
	mn_stand_in acceltcg "$MN/end.sh" -accel tcg
	mn_stand_in accelkvm "$MN/end.sh" -accel kvm
	mn_stand_in accelmachine "$MN/end.sh" -machine pc,accel=kvm
	MN_ACC=("${KVM[@]}")
	mn_stand_in gpusession "$MN/gpusession.sh"
	mn_stand_in gpustuck "$MN/gpustuck.sh"
	if [ "$mn_rc_cutend" = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$MN/cutend.out" &&
	   grep -q '^  run end:      its end line$' "$MN/cutend.log"; then
		say "minors cutend" "the end line cut by another writer: the run ended at it, and passed" PASS
	else
		say "minors cutend" "the end line cut by another writer: exit $mn_rc_cutend, $(mn_head "$MN/cutend.out"), run end: $(sed -n 's/^  run end:      //p' "$MN/cutend.log") ($MN/cutend.out)" WRONG
	fi
	for c in acceltcg:'TCG (asked for on the command line: -accel tcg)' \
		 accelkvm:'KVM (asked for on the command line)' \
		 accelmachine:'KVM (asked for on the command line)'; do
		n=${c%%:*}
		want=${c#*:}
		said=$(sed -n 's/^  accelerator:  //p' "$MN/$n.log" | head -n 1)
		if [ "$said" = "$want" ]; then
			say "minors $n" "the conditions say \"$said\"" PASS
		else
			say "minors $n" "the conditions say \"${said:-nothing}\", where \"$want\" is asked ($MN/$n.log)" WRONG
		fi
	done
	if grep -q '^=== verdict: [0-9]* lines of the machine-dependent boot, under ' "$MN/accelkvm.out"; then
		say "minors header" "the verdict counts lines of the machine-dependent boot, and says so" PASS
	else
		say "minors header" "the verdict's header: $(grep -m1 '^=== verdict' "$MN/accelkvm.out" || echo none) ($MN/accelkvm.out)" WRONG
	fi
	if [ "$mn_rc_gpusession" = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$MN/gpusession.out" &&
	   grep -q '^  run end:      its end line$' "$MN/gpusession.log"; then
		say "minors gpusession" "gpu_server's session said after the end line: waited for, and passed" PASS
	else
		say "minors gpusession" "gpu_server's session said after the end line: exit $mn_rc_gpusession, $(mn_head "$MN/gpusession.out") ($MN/gpusession.out)" WRONG
	fi
	if [ "$mn_rc_gpustuck" = 1 ] && grep -q "^  FAILED: NOTHING ARRIVED for ${MINOR_S}s" "$MN/gpustuck.out" &&
	   grep -q 'still waiting for: gpu_server: ' "$MN/gpustuck.out"; then
		say "minors gpustuck" "gpu_server's word on its display never said: waited for, cut short, named" PASS
	else
		say "minors gpustuck" "gpu_server's word on its display never said: exit $mn_rc_gpustuck, $(mn_head "$MN/gpustuck.out") ($MN/gpustuck.out)" WRONG
	fi
	if [ "$mn_rc_accelkvm" = 0 ]; then
		for d in death53:0x5300000 deathnear:0x53000001; do
			n=${d%%:*}
			a=${d#*:}
			awk -v a="$a" '{ print } /^state_test: / { print "exception_no_server: terminating task 0xffffc0000149ccf8 — exception 1, code[0]=0x1 code[1]=" a }' \
				"$MN/accelkvm.log" > "$MN/$n.log"
			"$REPO/scripts/run-x86_64.sh" --judge "$MN/$n.log" > "$MN/$n.judge" 2>&1
			eval "mn_rc_$n=\$?"
		done
		if [ "$mn_rc_death53" = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$MN/death53.judge"; then
			say "minors death53" "a task killed at act_test [53]'s address, as [53] kills them: passed" PASS
		else
			say "minors death53" "a task killed at act_test [53]'s address: exit $mn_rc_death53, $(mn_head "$MN/death53.judge") ($MN/death53.judge)" WRONG
		fi
		if [ "$mn_rc_deathnear" = 1 ] && grep -q '^  FAILED: 1 unexplained:$' "$MN/deathnear.judge" &&
		   grep -qF 'code[1]=0x53000001' "$MN/deathnear.judge"; then
			say "minors deathnear" "a task killed at 0x53000001, which [53]'s address only begins: FAILED, the death unexplained" PASS
		else
			say "minors deathnear" "a task killed at 0x53000001: exit $mn_rc_deathnear, $(mn_head "$MN/deathnear.judge") ($MN/deathnear.judge)" WRONG
		fi
		mn_programs() {	# NAME PROGRAM...: the judge's exit, those programs having said their lines
			local n=$1 x="musl_test: started"
			shift
			case " $* " in *" exec "*) x+="|hello_exec: hello from exec_server v0.4.0|hello_exec: AUXV AT_PAGESZ (tag=6) = 0x0000000000001000|hello_exec: AUXV end" ;; esac
			x+="|musl_test: [15] /hello_exec ended by itself, status 0x9; told to wait, it was there 20 ms after its fork and was killed, status 0x9"
			case " $* " in *" pie "*) x+="|hello_pie: started, its ELF header at 0x0000000056555000|hello_pie: 4 of 4 pointers relocated" ;; esac
			x+="|musl_test: [52] /hello_pie ended by itself, status 0x9|musl_test: 72 of 72 arms passed"
			awk -v x="$x" '{ print } /^state_test: / { k = split(x, l, "|"); for (i = 1; i <= k; i++) print l[i] }' \
				"$MN/accelkvm.log" > "$MN/$n.log"
			"$REPO/scripts/run-x86_64.sh" --judge "$MN/$n.log" > "$MN/$n.judge" 2>&1
		}
		mn_programs programsaid exec pie
		mn_rc=$?
		if [ "$mn_rc" = 0 ] && grep -q '^  passed: reached the end, nothing unexplained' "$MN/programsaid.judge"; then
			say "minors programsaid" "musl_test's two programs ended, and said their last lines: passed" PASS
		else
			say "minors programsaid" "musl_test's two programs ended, and said their last lines: exit $mn_rc, $(mn_head "$MN/programsaid.judge") ($MN/programsaid.judge)" WRONG
		fi
		for d in execsilent:pie:/hello_exec:'hello_exec: AUXV end' piesilent:exec:/hello_pie:'hello_pie: '; do
			IFS=: read -r n said p last <<< "$d"
			mn_programs "$n" "$said"
			mn_rc=$?
			if [ "$mn_rc" = 1 ] && grep -qF "$p ended by itself' appeared and '$last" "$MN/$n.judge"; then
				say "minors $n" "$p ended and never said its last line: FAILED, naming it" PASS
			else
				say "minors $n" "$p ended and never said its last line: exit $mn_rc, $(mn_head "$MN/$n.judge") ($MN/$n.judge)" WRONG
			fi
		done
	else
		say "minors death53 deathnear programsaid execsilent piesilent" "accelkvm's run did not pass, so no log was made from it" "NOT ASKED"
	fi
fi

# ── alonecpus ─────────────────────────────────────────────────────────
# #1118: alone_ok read -smp's first field for the processors a board has, so
# entry 37's socket1 rows, -smp 1,sockets=2,... with a processor added on
# socket 1 (#663), passed a boot that lost it as one processor's NOT ASKED;
# entry 14's socket1 row was judged "harness", and nothing asked after its
# second processor; and where the harness did not pass a boot, wakee's note
# named wakee_test's NOT ASKED (the comment of 09/12).  Each judge is asked by
# -J over a log holding the run's cpu field and the kernel's count of the
# processors online, as a boot of entry 14's socket1 row said them:
#   one       wakee_test's NOT ASKED of one processor at -smp 1: as it should
#             be, NOT ASKED;
#   socket1   the same at entry 37's -smp, a processor added and both
#             online: WRONG, a board of two;
#   harness   at -smp 1, the harness having failed the boot: WRONG, the note
#             saying the harness did not pass it;
#   online    "harness" at entry 14's socket1 -smp, both processors online: as
#             it should be;
#   lost      the same with one online: WRONG, naming the board's two;
#   reachlost "reach" at entry 37's, one processor online, reach's NOT ASKED
#             of one processor said: WRONG.
if wanted alonecpus; then
	AC=$OUT/alonecpus
	mkdir -p "$AC"
	printf '%s\n' "  passed: reached the end, nothing unexplained" > "$AC/passed.out"
	printf '%s\n' "  FAILED: 1 unexplained:" "    irq_claim_test: [19] WRONG -- a line of another program's" > "$AC/failed.out"
	ac_log() {	# NAME SOCKET1(0|1) ONLINE LINE...: a log with the run's cpu field
		local n=$1 s1=$2 on=$3
		shift 3
		{
			echo '=== run conditions (#516) ==='
			if [ "$s1" = 1 ]; then
				echo '  cpu:          -cpu max, and -device max-x86_64-cpu,socket-id=1,core-id=0,thread-id=0 (#663)'
			else
				echo '  cpu:          -cpu max'
			fi
			echo '=== end run conditions ==='
			echo "UrMach x86-64: woke $((on - 1)) processors, $((on - 1)) reported in — $on online"
			printf '%s\n' "$@"
		} > "$AC/$n.log"
	}
	WAKEE_ALONE='wakee_test: NOT ASKED — 1 processor(s), the stand-in of the alonecpus check'
	ac_log one 0 1 "$WAKEE_ALONE"
	ac_log socket1 1 2 "$WAKEE_ALONE"
	ac_log harness 0 1 "$WAKEE_ALONE"
	ac_log online 1 2 'UrMach x86-64:   awake, number:apic id: 1:64'
	ac_log lost 1 1
	ac_log reachlost 1 1 'UrMach x86-64: entries for 32-bit apic ids, the stand-in of the alonecpus check' \
		'UrMach x86-64: where an interrupt arrives: NOT ASKED, one processor, the stand-in of the alonecpus check'
	ac_judge() {	# NAME KIND HARNESS-OUT ENTRY SMP
		"$REPO/scripts/merge-test-x86_64.sh" -J "$2" "$AC/$3.out" "$AC/$1.log" "$4" kvm "$5" > "$AC/$1.judge" 2>&1
		eval "ac_rc_$1=\$?"
	}
	ac_judge one wakee passed 66 1
	ac_judge socket1 wakee passed 37 1,sockets=2,cores=256,maxcpus=512
	ac_judge harness wakee failed 66 1
	ac_judge online harness passed 14 1,sockets=2,cores=64,maxcpus=128
	ac_judge lost harness passed 14 1,sockets=2,cores=64,maxcpus=128
	ac_judge reachlost reach passed 37 1,sockets=2,cores=256,maxcpus=512
	for c in 'one:0:as it should be (NOT ASKED: one processor)' \
		 'socket1:1:WRONG (NOT ASKED as one processor says it, on a board of 2)' \
		 'harness:1:WRONG (NOT ASKED on one processor, and the harness did not pass the boot)' \
		 'online:0:as it should be' \
		 "lost:1:WRONG (1 processors online of the board's 2, the one --socket1-cpu adds among them #663)" \
		 "reachlost:1:WRONG (1 processors online of the board's 2, the one --socket1-cpu adds among them #663)"; do
		n=${c%%:*}
		rest=${c#*:}
		want_rc=${rest%%:*}
		want=${rest#*:}
		eval "rc=\$ac_rc_$n"
		said=$(tail -n 1 "$AC/$n.judge")
		if [ "$rc" = "$want_rc" ] && [ "${said#*-- }" = "$want" ]; then
			say "alonecpus $n" "$said" PASS
		else
			say "alonecpus $n" "exit $rc, \"$said\", where exit $want_rc and \"$want\" are asked ($AC/$n.judge)" WRONG
		fi
	done
fi

# ── boardcpus ─────────────────────────────────────────────────────────
# #1122: a processor that the kernel never counted fails nothing by itself.  The
# kernel says WRONG of one that it woke and that never reported in; one that it
# numbered wrong, or left out of the firmware's list, makes a smaller machine,
# and every test goes by that.  So run-x86_64.sh asks qemu's monitor for the
# board's processors and its verdict holds the kernel's line to them
# (cpus-online.sh).  By --judge, over a log of a few lines that passes without
# that line:
#   four       a board of four, 3 woken and 4 online: passed, saying so;
#   lost       the same board, 2 woken and 3 online: FAILED, naming 3 of 4;
#   conjured   a board of two, 2 woken and 3 online: FAILED;
#   apart      a board of three, one not woken for its APIC id: passed;
#   left       a board of seventy, six past the table: passed;
#   older      a log that records no board: passed, saying so;
#   unasked    a board that the monitor was not asked of: FAILED, the harness's;
#   early      a boot that had not come to its processors: nothing said here.
if wanted boardcpus; then
	BC=$OUT/boardcpus
	mkdir -p "$BC"
	bc_log() {	# NAME BOARD KERNEL'S, each empty for no line
		{
			echo 'UrMach x86-64: reached 32-bit multiboot entry'
			[ -z "$3" ] || echo "UrMach x86-64: woke $3"
			echo 'UrMach x86-64: entering setup_main'
			echo 'startup: first thread'
			echo 'state_test: NOT ASKED — no calibrated TSC on this machine, so the waits below cannot be bounded (#408, #318)'
			echo 'cow_test: started'
			echo 'cow_test: 3 of 3 arms passed'
			echo '=== run conditions (#516) ==='
			[ -z "$2" ] || echo "  processors:   $2"
			echo '  entry:        14'
			echo '  run end:      its end line'
			echo '=== end run conditions ==='
		} > "$BC/$1.log"
	}
	bc_log four "4, from qemu's monitor (#1122)" '3 processors, 3 reported in — 4 online'
	bc_log lost "4, from qemu's monitor (#1122)" '2 processors, 2 reported in — 3 online'
	bc_log conjured "2, from qemu's monitor (#1122)" '2 processors, 2 reported in — 3 online'
	bc_log apart "3, from qemu's monitor (#1122)" '1 processors, 1 reported in — 2 online, 1 not woken, their ids above what xAPIC mode names (#659)'
	bc_log left "70, from qemu's monitor (#1122)" '63 processors, 63 reported in — 64 online, 6 more left out past the table of 64 (#663)'
	bc_log older '' '3 processors, 3 reported in — 4 online'
	bc_log unasked "not asked: qemu's monitor socket was not there 10 s after qemu started" '3 processors, 3 reported in — 4 online'
	bc_log early "4, from qemu's monitor (#1122)" ''
	for c in "four:0:processors: the board's 4 are accounted for, 4 of them online (#1122)" \
		 "lost:1:FAILED: the kernel has 3 of the 4 processors qemu put on the board (#1122)." \
		 "conjured:1:FAILED: the kernel has 3 of the 2 processors qemu put on the board (#1122)." \
		 "apart:0:processors: the board's 3 are accounted for, 2 of them online (#1122)" \
		 "left:0:processors: the board's 70 are accounted for, 64 of them online (#1122)" \
		 "older:0:processors: the board's not recorded -- this log predates #1122, so none was required" \
		 "unasked:1:FAILED: the kernel's processors could not be held to the board (cpus-online.sh, exit 2):" \
		 "early:0:"; do
		n=${c%%:*}
		rest=${c#*:}
		want_rc=${rest%%:*}
		want=${rest#*:}
		"$REPO/scripts/run-x86_64.sh" --judge "$BC/$n.log" > "$BC/$n.judge" 2>&1
		rc=$?
		said=$(grep -m1 -E '^  (processors: |FAILED: the kernel)' "$BC/$n.judge")
		if [ $rc = "$want_rc" ] && [ "${said#  }" = "$want" ]; then
			say "boardcpus $n" "exit $rc, ${want:-nothing said of the processors}" PASS
		else
			say "boardcpus $n" "exit $rc, \"$said\", where exit $want_rc and \"$want\" are asked ($BC/$n.judge)" WRONG
		fi
	done
fi

# ── flagtook ──────────────────────────────────────────────────────────
# #1118: an entry that exists for a flag passed "harness" whether its flag took
# effect or not -- a test that never starts opens no pair, and a mode never
# turned on is the default.  The merge test's harness judge asks each such
# entry for the lines that say its flag took effect.  By -J over logs of a few
# lines, the kernel's own, beside a harness that passed the boot:
#   46on 46off   x2APIC turned on by -2 under a hypervisor, and not said;
#   7on 7off     state_test's second half under -G started, and only its
#                first half, which every boot says;
#   1on 1off     the debugger armed by -r, and not said;
#   45on 45off   -H, iommu=interrupts and -C each said, and the burn-in not;
#   14           entry 14, which exists for no flag: as it should be.
if wanted flagtook; then
	FT=$OUT/flagtook
	mkdir -p "$FT"
	printf '%s\n' "  passed: reached the end, nothing unexplained" > "$FT/passed.out"
	FIRST_HALF='state_test: PASS — 54 checks on the flavour dispatch: counts, refusals, and 44 words of registers out and back (#408)'
	printf '%s\n' 'UrMach x86-64: local apic in x2APIC mode, turned on by -2 under a hypervisor (#659)' > "$FT/46on.log"
	printf '%s\n' 'UrMach x86-64: local apic in xAPIC mode' > "$FT/46off.log"
	printf '%s\n' "$FIRST_HALF" 'state_test: the target is parked on processor 0 with TH_RUN clear; asking it for its registers' > "$FT/7on.log"
	printf '%s\n' "$FIRST_HALF" > "$FT/7off.log"
	printf '%s\n' 'UrMach x86-64: the debugger is armed (-r): a fault or a Debugger() call stops at its prompt instead of halting (#428)' > "$FT/1on.log"
	printf '%s\n' 'UrMach x86-64: entering setup_main (#458)' > "$FT/1off.log"
	printf '%s\n' 'clock_event: lapic-oneshot available, skipped by -H' \
		'UrMach x86-64: dma isolation is off — iommu=interrupts asked for it: a driver can reach ALL of physical memory through its device (#619)' \
		'clock_event: burn-in hpet — 100 ticks in 1 s, expected 100 (0 per mille)' > "$FT/45on.log"
	grep -v 'burn-in' "$FT/45on.log" > "$FT/45off.log"
	printf '%s\n' "$FIRST_HALF" > "$FT/14.log"
	for c in 46on:46:0: '46off:46:1:-2' 7on:7:0: '7off:7:1:-G' 1on:1:0: '1off:1:1:-r' 45on:45:0: '45off:45:1:-C' 14:14:0:; do
		IFS=: read -r n e want_rc fl <<< "$c"
		"$REPO/scripts/merge-test-x86_64.sh" -J harness "$FT/passed.out" "$FT/$n.log" "$e" kvm 4 > "$FT/$n.judge" 2>&1
		rc=$?
		said=$(tail -n 1 "$FT/$n.judge")
		if [ "$want_rc" = 0 ]; then
			want="merge-test: -J harness -- as it should be"
		else
			want="merge-test: -J harness -- WRONG (nothing said that $fl took effect, which this entry exists for #1118)"
		fi
		if [ "$rc" = "$want_rc" ] && [ "$said" = "$want" ]; then
			say "flagtook $n" "entry $e: $said" PASS
		else
			say "flagtook $n" "entry $e: exit $rc, \"$said\", where exit $want_rc and \"$want\" are asked ($FT/$n.judge)" WRONG
		fi
	done
fi

# ── enginestate ───────────────────────────────────────────────────────
# #619: isolation is the default, and a boot that lost it passes every test, so
# run-x86_64.sh's verdict asks the two lines the kernel ends its IOMMU part with
# what the run's conditions and grub.cfg make them.  By --judge, over a log of a
# few lines that passes without them:
#   on         an engine, entry 14, both on: passed;
#   off        an engine, entry 81, iommu=off, both off as it asks: passed;
#   none       no engine, entry 14, both off for that: passed;
#   declined   an engine, DMA off for the firmware's own reason: passed;
#   metal      no conditions, and nothing said of either: passed;
#   lost       an engine, entry 14, DMA off, which nobody asked: FAILED;
#   blamed     an engine, entry 14, a remapping off that says iommu= asked for
#              it, and nothing did: FAILED;
#   deaf       an engine, entry 81, both on: FAILED;
#   conjured   no engine, DMA on: FAILED;
#   unsaid     an engine, entry 14, neither line: FAILED.
if wanted enginestate; then
	ES=$OUT/enginestate
	mkdir -p "$ES"
	es_on='IS ON — every pin and message-signalled slot through an entry this kernel wrote'
	es_asked='is off — iommu= asked for it'
	es_dma='IS ON — a claimed device reaches what its driver is granted, and nothing else (#619)'
	es_tail=': a driver can reach ALL of physical memory through its device (#619)'
	es_log() {	# NAME BOARD ENTRY REMAPPING ISOLATION, each empty for no line
		{
			echo 'UrMach x86-64: reached 32-bit multiboot entry'
			echo 'UrMach x86-64: 42 iommu words decoded and encoded, 0 wrong'
			echo 'UrMach x86-64: 9 iommu fault records decoded, 0 wrong'
			echo 'UrMach x86-64: 9 fault-drain cases on fabricated engines, 0 wrong'
			echo 'UrMach x86-64: 9 fault-log cases, 0 wrong'
			[ -z "$4" ] || echo "UrMach x86-64: interrupt remapping $4"
			[ -z "$5" ] || echo "UrMach x86-64: dma isolation $5"
			echo 'UrMach x86-64: entering setup_main'
			echo 'startup: first thread'
			echo 'state_test: NOT ASKED — no calibrated TSC on this machine, so the waits below cannot be bounded (#408, #318)'
			echo 'cow_test: started'
			echo 'cow_test: 3 of 3 arms passed'
			[ -z "$2" ] || echo "  iommu:        $2"
			echo "  entry:        $3"
			echo '  run end:      its end line'
		} > "$ES/$1.log"
	}
	es_log on intel 14 "$es_on" "$es_dma"
	es_log off intel 81 "$es_asked" "is off — iommu=off asked for it$es_tail"
	es_log none none 14 'is off — no engine remaps here (#619)' "is off — this machine has no remapping hardware, or its firmware does not say so$es_tail"
	es_log declined intel 14 "$es_on" "is off — the firmware asking for no dma remapping$es_tail"
	es_log metal '' 14 '' ''
	es_log lost intel 14 "$es_on" "is off — an engine did not turn on$es_tail"
	es_log blamed intel 14 "$es_asked" "$es_dma"
	es_log deaf intel 81 "$es_on" "$es_dma"
	es_log conjured none 14 'is off — no engine remaps here (#619)' "$es_dma"
	es_log unsaid intel 14 '' ''
	for c in on:0: off:0: none:0: declined:0: metal:0: 'lost:1:dma isolation' 'blamed:1:interrupt remapping' 'deaf:1:dma isolation' 'conjured:1:dma isolation' 'unsaid:1:dma isolation'; do
		IFS=: read -r n want_rc what <<< "$c"
		"$REPO/scripts/run-x86_64.sh" --judge "$ES/$n.log" > "$ES/$n.judge" 2>&1
		rc=$?
		want="  passed: reached the end, nothing unexplained"
		[ "$want_rc" = 0 ] ||
			want="  FAILED: $what is not what this board and this command line make it (#619)."
		if [ $rc = "$want_rc" ] && grep -qxF -- "$want" "$ES/$n.judge"; then
			say "enginestate $n" "exit $rc,${want#* }" PASS
		else
			say "enginestate $n" "exit $rc, \"$(grep -m1 -E '^  (passed|FAILED|NOT SEEN WHOLE)' "$ES/$n.judge")\", where exit $want_rc and \"$want\" are asked ($ES/$n.judge)" WRONG
		fi
	done
fi

# ── judgecounts ───────────────────────────────────────────────────────
# #1118: three judges asked one line where the question is a count.  hpetgaps
# asked cpu 5's window-0 line, and a boot that lost cpu 3 or 4 of the gapped
# topology passed; restart took "writing ... to the FADT's reset register",
# said before the write, for a reset that worked, where "reset: still running"
# after it says it did nothing and 0xcf9 restarted the machine instead; char
# printed char_test's count and did not compare it, and an arm that says NOT
# ASKED is taken off it, so 2 of 2 passed without [3], the COM1 ownership
# check the char build exists for.  By -J over logs of the kernel's and the
# test's own lines, as boots of entries 22, 42 and 14 @char said them, beside
# a harness that passed the boot.
if wanted judgecounts; then
	JC=$OUT/judgecounts
	mkdir -p "$JC"
	printf '%s\n' "  passed: reached the end, nothing unexplained" > "$JC/passed.out"
	for c in 0 1 2 3 4 5; do
		echo "clock_event: cpu $c took 101 ticks in window 0, 1004 per mille of nominal by the TSC, 1005 by the PM timer"
	done > "$JC/gapsall.log"
	grep -v 'cpu 3 took' "$JC/gapsall.log" > "$JC/gapsno3.log"
	zone="reset: the zone at 0x1000 reads back as ramoops would read it: signature, start 0 and size 4096 as written, the 512 bytes hashing as written and beginning with the 64 kept before it existed, 0 dropped"
	printf '%s\n' "reset: -b: 20 seconds since the scheduler started" "$zone" \
		"reset: writing 0x0f to the FADT's reset register" > "$JC/restartok.log"
	{ cat "$JC/restartok.log"; echo "reset: still running 100 ms after the FADT's register was written"; \
	  echo "reset: port 0xcf9, 0x02 then 0x06"; } > "$JC/restartstill.log"
	printf '%s\n' 'console: COM1 handed over to its driver' \
		"char_server: forwarding the kernel's klog to the tty it now owns" \
		'char_test: [1] this line left through char_server' \
		'char_test: [2] NOT ASKED — nothing was typed in 40 tries, so the input path was never exercised' > "$JC/charhead"
	{ cat "$JC/charhead"; echo 'char_test: [3] COM1 0x3ff is refused to this task, COM2 0x2ff too until this task claims it, and then it is written'; \
	  echo 'char_test: 3 of 3 arms passed'; } > "$JC/charok.log"
	{ cat "$JC/charhead"; echo 'char_test: [3] NOT ASKED — no uart module attached on COM2'; \
	  echo 'char_test: 2 of 2 arms passed'; } > "$JC/char3.log"
	{ cat "$JC/charhead"; echo 'char_test: [3] WRONG — COM1 was written by this task'; \
	  echo 'char_test: 2 of 3 arms passed -- WRONG'; } > "$JC/charcount.log"
	jc() {	# NAME KIND ENTRY SMP WANTED-RC WANTED-TAIL
		"$REPO/scripts/merge-test-x86_64.sh" -J "$2" "$JC/passed.out" "$JC/$1.log" "$3" kvm "$4" > "$JC/$1.judge" 2>&1
		local rc=$? said
		said=$(tail -n 1 "$JC/$1.judge")
		if [ "$rc" = "$5" ] && [ "${said#*-- }" = "$6" ]; then
			say "judgecounts $1" "$said" PASS
		else
			say "judgecounts $1" "exit $rc, \"$said\", where exit $5 and \"$6\" are asked ($JC/$1.judge)" WRONG
		fi
	}
	jc gapsall hpetgaps 22 6,sockets=2,cores=3 0 'as it should be'
	jc gapsno3 hpetgaps 22 6,sockets=2,cores=3 1 "WRONG (no window-0 line of cpu 3, of the board's 6)"
	jc restartok restart 42 4 0 'as it should be'
	jc restartstill restart 42 4 1 "WRONG (the reset it wrote did not take: reset: still running 100 ms after the FADT's register was written)"
	jc charok char 14 4 0 'as it should be (char_test: 3 of 3 arms passed)'
	jc char3 char 14 4 1 'WRONG (char_test did not ask [3]: char_test: 2 of 2 arms passed)'
	jc charcount char 14 4 1 'WRONG (char_test: 2 of 3 arms passed, an arm it asked did not pass)'
fi

# ── gaveup ────────────────────────────────────────────────────────────
# #1189: with no other processor inside the kernel for two minutes -t panics by
# itself, and the judges of entries 53 and 55 took that panic for the one they
# wait for, the debugger's report under it being as good as the other's.  So a
# boot at one processor that taskpanic_load's spinner had for good passed, 32
# times on Actions by their lengths.  By -J over the lines of two boots of
# entry 55 on 24/12: one that -t stopped inside the kernel, and one that
# stalled, whose load said its end and whose task never came to it -- and the
# same with bootstrap's line that it had.
if wanted gaveup; then
	GU=$OUT/gaveup
	mkdir -p "$GU"
	printf '%s\n' "  FAILED: the machine had panicked (#624):" > "$GU/failed.out"
	held="its first hold; the panic waits for another processor inside the kernel on a task's thread (#688)"
	report() {	# CPU THREAD: the head of the debugger's report, as far as the processor at its prompt
		printf '%s\n' "ddb: panic" "ddb: the backtrace, as \`t' prints it (#750)" \
			"  0xffffffff801b6885 <panic+0x0000000000000175>" \
			"  0xffffffff801629fe <clock_event_tick+0x000000000000017e>" \
			"ddb: the processors, as \`p' prints them" \
			"  cpu $1  at the prompt" "  thread $2  state R......."
	}
	{ echo "startup: 2 processors in the scheduler"; echo "clock_event: -t holds cpu 1 in a task's code, $held"; \
	  echo "panic(cpu 0): task_panic: asked for with -t, on a task's thread inside the kernel, with cpu 1 held in a task's code until the stop (#688)"; \
	  report 0 0xffffc0000147b8a0; \
	  printf '%s\n' "  cpu 1  parked at 0xffffffff8016306a <clock_event_tick+0x00000000000007ea>" \
		"  thread 0xffffc000014b0b80  state R......." "ddb: cpu 1, as \`P 1' prints it" \
		"  rip    0xffffffff8016306a <clock_event_tick+0x00000000000007ea>" \
		"  rbp    0xffffc0001fa2ff70  r8     0x00000006d727927d  r9     0x000000000004a62c" \
		"  cs     0x0000000000000008  ss     0x0000000000000000" \
		"  0xffffffff801795f6 <trap_dispatch+0x00000000000000c6>" "ddb> "; } > "$GU/asked.log"
	stalled() {	# [LINE]: the boot that gave up, LINE after the load's own end
		echo "startup: 1 processors in the scheduler"
		echo "clock_event: -t holds cpu 0 in a task's code, $held"
		echo "taskpanic_load: 30 s of load and -t did not ask: NOT ASKED, on one processor no other comes inside the kernel while it is held (#705)"
		echo "taskpanic_load: no load"
		[ $# = 0 ] || echo "$1"
		echo "panic(cpu 0): task_panic: asked for with -t, in a task's code on cpu 0, and no other processor came inside the kernel on a task's thread while one was held: the stop's way is not asked (#688)"
		report 0 0xffffc000014c85d0
		echo "ddb> "
	}
	stalled > "$GU/stalled.log"
	stalled "bootstrap: '/dev/boot_device/mach_servers/taskpanic_load' task terminated" > "$GU/late.log"
	gave="-t gave up, the boot not at its end after two minutes of holds"
	for k in taskpanic:53 ddbreport:55; do
		for c in "asked:0:as it should be" \
			 "stalled:1:WRONG ($gave, nor taskpanic_load's task, whose load is 30 seconds)" \
			 "late:1:WRONG ($gave, and taskpanic_load's task had ended)"; do
			n=${c%%:*}
			rest=${c#*:}
			"$REPO/scripts/merge-test-x86_64.sh" -J "${k%:*}" "$GU/failed.out" "$GU/$n.log" "${k#*:}" kvm 1 \
				> "$GU/${k%:*}-$n.judge" 2>&1
			rc=$?
			said=$(tail -n 1 "$GU/${k%:*}-$n.judge")
			if [ "$rc" = "${rest%%:*}" ] && [ "${said#*-- }" = "${rest#*:}" ]; then
				say "gaveup ${k%:*} $n" "$said" PASS
			else
				say "gaveup ${k%:*} $n" "exit $rc, \"$said\", where exit ${rest%%:*} and \"${rest#*:}\" are asked" WRONG
			fi
		done
	done
fi

# ── notstarted ────────────────────────────────────────────────────────
# #1118: the merge test said every status 2 "did not run", and ush-x86_64.py's
# 2 is also a boot that never reached its prompt -- one that ran, whose machine
# answered nothing, and which ush's judge judges.  not_started() says why a run
# was not made, or nothing; taken from the merge test as it stands and asked
# of three last lines a runner leaves.
if wanted notstarted; then
	NS=$OUT/notstarted
	mkdir -p "$NS"
	def=$(sed -n '/^not_started() {/,/^}/p' "$REPO/scripts/merge-test-x86_64.sh")
	if [ -z "$def" ]; then
		say notstarted "the merge test has no not_started()" WRONG
	else
		eval "$def"
		printf '%s\n' "run-x86_64.sh: the build in /x failed -- nothing was booted" > "$NS/run.out"
		printf '%s\n' "ush-x86_64: no kernel at /x/mach_kernel" > "$NS/ushrefused.out"
		printf '%s\n' "ush-x86_64: the boot never reached 'ush\$ ' in 600s: the log stopped" > "$NS/ushunreached.out"
		for c in 'run:run-x86_64.sh:run-x86_64.sh did not start: the build in /x failed -- nothing was booted' \
			 'ushrefused:ush-x86_64.py:ush-x86_64.py did not start: no kernel at /x/mach_kernel' \
			 'ushunreached:ush-x86_64.py:'; do
			n=${c%%:*}
			rest=${c#*:}
			r=${rest%%:*}
			want=${rest#*:}
			said=$(not_started "$r" "$NS/$n.out")
			if [ "$said" = "$want" ]; then
				say "notstarted $n" "${said:-judged, a run that was made}" PASS
			else
				say "notstarted $n" "\"${said:-nothing}\", where \"${want:-nothing}\" is asked" WRONG
			fi
		done
	fi
fi

# ── acceltold ─────────────────────────────────────────────────────────
# #1118: ablate.sh said only --kvm, under KVM, to a Script:, and the merge
# test, which reads a letter a flag, refused it: the 19 ablations that ran it
# said "Accel: tcg", the arm told nothing, and 13 booted under KVM by an -a
# of their own.  Now every Script: is told its arm's accelerator, --kvm or
# --tcg.  Nothing is booted:
#   mtacc       the merge test's -C, which says under which accelerators a run
#               would boot: nothing, both; --kvm, kvm; --tcg, tcg; --tcg with
#               -a both, both; --kvm with -a tcg and --kvm with --tcg, exit 2;
#   plan        ablate.sh's plan of 765-char-test-uncounted under KVM shows
#               the merge test run with --kvm, and of 769's under TCG, --tcg;
#   unnamed     a probe whose Script: names neither flag -- rejoin-lines.awk,
#               which takes no argument -- is refused at its plan, exit 2;
#   unnamedcheck the same refused by --check, exit 2, as ci/job.sh and the
#               merge test ask every patch;
#   added       a widen that adds the script its Script: line names, which
#               names both flags, and an ablation over it: planned, 0, the
#               script read as the arms have it, not as REV has it;
#   dropped     an ablation over that widen whose patch takes --tcg out of the
#               script: refused, 2, as the ablated arm has it;
#   ablatedonly an ablation that adds the script itself, as tries' probe does:
#               planned, 0, the ablated arm alone running it; with --ab,
#               refused, 2, the fixed arm, which runs it then, having none.
if wanted acceltold; then
	AT=$OUT/acceltold
	mkdir -p "$AT"
	M=$REPO/scripts/merge-test-x86_64.sh
	at_bad=""
	for c in ':0:tcg kvm' '--kvm:0:kvm' '--tcg:0:tcg' '--tcg -a both:0:tcg kvm' '--kvm -a tcg:2:' '--kvm --tcg:2:'; do
		args=${c%%:*}
		rest=${c#*:}
		want_rc=${rest%%:*}
		want=${rest#*:}
		# shellcheck disable=SC2086
		"$M" $args -C -s 1 -e 48 > "$AT/mt.out" 2>&1
		rc=$?
		said=$(sed -n 's/^merge-test: plan: under //p' "$AT/mt.out" | tail -n 1)
		if [ "$rc" != "$want_rc" ] || [ "$said" != "$want" ]; then
			at_bad="${at_bad:+$at_bad; }'${args:-nothing}' exit $rc under '${said:-none}', where exit $want_rc under '${want:-none}'"
		fi
	done
	if [ -z "$at_bad" ]; then
		say "acceltold mtacc" "the merge test under both, kvm, tcg and both as asked, and the two contradictions refused" PASS
	else
		say "acceltold mtacc" "$at_bad" WRONG
	fi
	"$REPO/scripts/ablate.sh" --accel kvm --plan "$REPO/ablations/765-char-test-uncounted.patch" > "$AT/plan-kvm.out" 2>&1
	"$REPO/scripts/ablate.sh" --accel tcg --plan "$REPO/ablations/769-merge-test-names-a-rotted-patch.patch" > "$AT/plan-tcg.out" 2>&1
	if grep -q '^ablate: plan: under kvm, as scripts/merge-test-x86_64.sh --kvm -e 14 -G$' "$AT/plan-kvm.out" &&
	   grep -q '^ablate: plan: under tcg, as scripts/merge-test-x86_64.sh --tcg -e 0 -G$' "$AT/plan-tcg.out"; then
		say "acceltold plan" "ablate.sh's plan runs the merge test with --kvm under KVM and with --tcg under TCG" PASS
	else
		say "acceltold plan" "the plans say: $(grep -h 'under [a-z]*, as' "$AT"/plan-*.out | tr '\n' ' ' || echo nothing) ($AT)" WRONG
	fi
	# The probe: ablations/README.md with one line more, run by a Script: that
	# names neither flag.
	cp "$REPO/ablations/README.md" "$AT/readme.new"
	echo "acceltold probe" >> "$AT/readme.new"
	{
		printf '%s\n' 'Kind: ablation' 'Issue: #1118' \
			"Takes out: nothing -- harness-lifecycle-check.sh's probe for acceltold, whose Script: names neither --kvm nor --tcg" \
			'Script: scripts/rejoin-lines.awk' 'Expect: never' ''
		diff -u --label a/ablations/README.md --label b/ablations/README.md \
			"$REPO/ablations/README.md" "$AT/readme.new" |
			sed '1i diff --git a/ablations/README.md b/ablations/README.md'
	} > "$AT/probe.patch"
	"$REPO/scripts/ablate.sh" --accel tcg --plan "$AT/probe.patch" > "$AT/probe.out" 2>&1
	prc=$?
	unnamed='scripts/rejoin-lines.awk, as the (fixed|ablated) arm has it over [0-9a-f]*, is told its arm.s accelerator, --kvm or --tcg, and names no --kvm'
	if [ $prc = 2 ] && grep -E -q "$unnamed" "$AT/probe.out"; then
		say "acceltold unnamed" "a Script: naming neither flag: refused at its plan, exit 2, saying so" PASS
	else
		say "acceltold unnamed" "a Script: naming neither flag: exit $prc, $(tail -n 1 "$AT/probe.out") ($AT/probe.out)" WRONG
	fi
	"$REPO/scripts/ablate.sh" --check "$AT/probe.patch" > "$AT/probe-check.out" 2>&1
	prc=$?
	if [ $prc = 2 ] && grep -E -q "$unnamed" "$AT/probe-check.out"; then
		say "acceltold unnamedcheck" "a Script: naming neither flag: refused by --check, exit 2, saying so" PASS
	else
		say "acceltold unnamedcheck" "a Script: naming neither flag: --check exit $prc, $(tail -n 1 "$AT/probe-check.out") ($AT/probe-check.out)" WRONG
	fi
	# A widen that adds the script, which no tree has, and two ablations
	# over it: one that adds a file of its own, one that takes --tcg out of
	# the script.  New files each, so that they apply to any tree.
	at_new() {	# NAME KIND FILE LINE HEADER-LINE...
		local n=$1 k=$2 f=$3 l=$4
		shift 4
		printf '%s\n' "Kind: $k" "Issue: #1118" "$@" "" \
			"diff --git a/$f b/$f" "new file mode 100644" \
			"--- /dev/null" "+++ b/$f" "@@ -0,0 +1 @@" "+$l" > "$AT/$n.patch"
	}
	probe_line="# acceltold's probe, told --kvm or --tcg: it is never run"
	at_new 9999-at-widen widen scripts/acceltold-probe.sh "$probe_line" \
		"Holds open: nothing -- acceltold's widen, which adds the script its Script: line names" \
		"Premise: none -- nothing is booted" "Script: scripts/acceltold-probe.sh"
	at_new 9999-at-added ablation acceltold-added added "Over: 9999-at-widen.patch" \
		"Takes out: nothing -- acceltold's probe over a widen that adds its script" "Expect: never"
	printf '%s\n' "Kind: ablation" "Issue: #1118" "Over: 9999-at-widen.patch" \
		"Takes out: nothing -- acceltold's probe that takes --tcg out of the script its widen adds" \
		"Expect: never" "" \
		"diff --git a/scripts/acceltold-probe.sh b/scripts/acceltold-probe.sh" \
		"--- a/scripts/acceltold-probe.sh" "+++ b/scripts/acceltold-probe.sh" "@@ -1 +1 @@" \
		"-$probe_line" "+# acceltold's probe, told --kvm: it is never run" > "$AT/9999-at-dropped.patch"
	"$REPO/scripts/ablate.sh" --accel tcg --plan "$AT/9999-at-added.patch" > "$AT/added.out" 2>&1
	prc=$?
	if [ $prc = 0 ] && grep -q '^ablate: plan: under tcg, as scripts/acceltold-probe.sh --tcg$' "$AT/added.out"; then
		say "acceltold added" "a Script: its widen adds, naming both flags: planned, 0, under tcg with --tcg" PASS
	else
		say "acceltold added" "a Script: its widen adds, naming both flags: exit $prc, $(tail -n 1 "$AT/added.out") ($AT/added.out)" WRONG
	fi
	"$REPO/scripts/ablate.sh" --accel tcg --plan "$AT/9999-at-dropped.patch" > "$AT/dropped.out" 2>&1
	prc=$?
	if [ $prc = 2 ] && grep -q 'scripts/acceltold-probe.sh, as the ablated arm has it over [0-9a-f]*, is told its arm.s accelerator, --kvm or --tcg, and names no --tcg' "$AT/dropped.out"; then
		say "acceltold dropped" "a Script: whose ablation takes --tcg out of it: refused, 2, as the ablated arm has it" PASS
	else
		say "acceltold dropped" "a Script: whose ablation takes --tcg out of it: exit $prc, $(tail -n 1 "$AT/dropped.out") ($AT/dropped.out)" WRONG
	fi
	at_new 9999-at-alone ablation scripts/acceltold-alone.sh "$probe_line" \
		"Takes out: nothing -- acceltold's probe whose ablation adds its script, as tries' probe does" \
		"Script: scripts/acceltold-alone.sh" "Expect: never"
	"$REPO/scripts/ablate.sh" --accel tcg --plan "$AT/9999-at-alone.patch" > "$AT/alone.out" 2>&1
	prc=$?
	"$REPO/scripts/ablate.sh" --accel tcg --ab --plan "$AT/9999-at-alone.patch" > "$AT/alone-ab.out" 2>&1
	arc=$?
	if [ $prc = 0 ] && grep -q '^ablate: plan: under tcg, as scripts/acceltold-alone.sh --tcg$' "$AT/alone.out" &&
	   [ $arc = 2 ] && grep -q "scripts/acceltold-alone.sh, a Script:, is no file of the fixed arm's tree over [0-9a-f]*, which runs it" "$AT/alone-ab.out"; then
		say "acceltold ablatedonly" "a Script: its ablation adds: planned, 0, with the ablated arm alone; refused, 2, with --ab" PASS
	else
		say "acceltold ablatedonly" "a Script: its ablation adds: exit $prc, $(tail -n 1 "$AT/alone.out"); with --ab exit $arc, $(tail -n 1 "$AT/alone-ab.out") ($AT)" WRONG
	fi
fi

# ── notasked ──────────────────────────────────────────────────────────
# #1010: this script's header says 0 is every check PASS, and it exited 0 with
# checks NOT ASKED: ablate.sh passed the fixed arm of 986's four ablations on a
# tries that asked nothing (omen, 22/12).  Four boot scripts beside it say NOT
# ASKED "is not a pass either".  Nothing is booted:
#   exit    this script run on one processor with slots alone, which has no two
#           slots to give there and says NOT ASKED: 4;
#   name    a check's name it does not have, beside one it has: refused, 2,
#           naming it, before anything is asked;
#   census  census-release-check.sh over a build that says development, which it
#           asks nothing of: 4.
if wanted notasked; then
	NA=$OUT/notasked
	rm -rf "$NA"
	mkdir -p "$NA/dev"
	one=$(taskset -cp $$ 2>/dev/null | sed -n 's/.*: \([0-9]*\).*/\1/p')
	if [ -z "$one" ]; then
		say "notasked exit" "no taskset to run on one processor with" "NOT ASKED"
	else
		taskset -c "$one" "$REPO/scripts/harness-lifecycle-check.sh" --only slots --out "$NA/one" > "$NA/one.out" 2>&1
		r=$?
		if ! grep -q '^lifecycle: slots: one processor: .* -- NOT ASKED$' "$NA/one.out"; then
			say "notasked exit" "slots on one processor did not say NOT ASKED: exit $r ($NA/one.out)" "NOT ASKED"
		elif [ $r = 4 ]; then
			say "notasked exit" "a run whose one check was NOT ASKED: exit 4, not a pass" PASS
		else
			say "notasked exit" "a run whose one check was NOT ASKED: exit $r, where 4 is asked ($NA/one.out)" WRONG
		fi
	fi
	"$REPO/scripts/harness-lifecycle-check.sh" --only bundlepairs,nosuchcheck --out "$NA/name" > "$NA/name.out" 2>&1
	r=$?
	if [ $r = 2 ] && grep -q 'nosuchcheck' "$NA/name.out" && ! grep -q '^lifecycle: bundlepairs' "$NA/name.out"; then
		say "notasked name" "a check's name this script does not have: refused, 2, naming it, nothing asked" PASS
	else
		say "notasked name" "a check's name this script does not have: exit $r, $(tail -n 1 "$NA/name.out" | cut -c1-90) ($NA/name.out)" WRONG
	fi
	echo 'UROS_KERNEL_FLAVOR:STRING=development' > "$NA/dev/CMakeCache.txt"
	UROS_BUILD_DIR="$NA/dev" "$REPO/scripts/census-release-check.sh" --out "$NA/census" > "$NA/census.out" 2>&1
	r=$?
	if [ $r = 4 ] && grep -q -e '-- NOT ASKED$' "$NA/census.out"; then
		say "notasked census" "census-release-check.sh over a development build, of which nothing is asked: exit 4, not a pass" PASS
	else
		say "notasked census" "census-release-check.sh over a development build, of which nothing is asked: exit $r, where 4 is asked ($NA/census.out)" WRONG
	fi
fi

# ── unaskedarm ────────────────────────────────────────────────────────
# #1010: ablate.sh over Script: probes that say a check was NOT ASKED and exit
# 4, as this script does.  Each is a widen that adds the probe and an ablation
# over it, so that both arms have it; nothing is booted, and each run builds
# its arms:
#   arms     its one check NOT ASKED in both arms, no Premise:, with --ab: the
#            fixed boot NOT ASKED, neither passed nor failed, the ablated one
#            NOT ASKABLE, exit 4 -- 986's four read NOT CAUGHT beside a fixed
#            tree that passed;
#   alone    the same without --ab: the ablated boot NOT ASKED, exit 4, not 0;
#   premise  two checks, the one the ablation breaks and another NOT ASKED, and
#            a Premise: naming the first's PASS: the fixed boot PASSED, the
#            ablated one CAUGHT, exit 0;
#   job      what ci/job.sh's sweep says of each, ci/sweep-verdict.sh's: that
#            reason, and not a premise's, of arms and of alone, and of premise
#            that it was caught.
if wanted unaskedarm; then
	UA=$OUT/unaskedarm
	rm -rf "$UA"
	mkdir -p "$UA/arms" "$UA/alone" "$UA/premise"
	ua_note="# harness-lifecycle-check.sh's probe for unaskedarm (#1010): told --kvm or --tcg, it reads no argument."
	{
		printf '%s\n' 'Kind: widen' 'Issue: #1010' \
			"Holds open: nothing -- unaskedarm's widen, which adds the probe its Script: line names" \
			'Premise: none -- nothing is booted' 'Script: scripts/unasked-probe.sh' '' \
			'diff --git a/scripts/unasked-probe.sh b/scripts/unasked-probe.sh' 'new file mode 100755' \
			'--- /dev/null' '+++ b/scripts/unasked-probe.sh' '@@ -0,0 +1,4 @@' '+#!/bin/bash' "+$ua_note" \
			'+echo "probe: its one check -- NOT ASKED"' '+exit 4'
	} > "$UA/9999-ua-widen.patch"
	printf '%s\n' 'Kind: ablation' 'Issue: #1010' 'Over: 9999-ua-widen.patch' \
		"Takes out: nothing -- unaskedarm's probe whose one check is NOT ASKED in both arms" 'Expect: ^never$' '' \
		'diff --git a/unaskedarm b/unaskedarm' 'new file mode 100644' '--- /dev/null' '+++ b/unaskedarm' \
		'@@ -0,0 +1 @@' '+unaskedarm' > "$UA/9999-ua-arms.patch"
	{
		printf '%s\n' 'Kind: widen' 'Issue: #1010' \
			"Holds open: nothing -- unaskedarm's widen, whose probe has two checks" \
			'Premise: none -- nothing is booted' 'Script: scripts/unasked-probe2.sh' '' \
			'diff --git a/scripts/unasked-probe2.sh b/scripts/unasked-probe2.sh' 'new file mode 100755' \
			'--- /dev/null' '+++ b/scripts/unasked-probe2.sh' '@@ -0,0 +1,5 @@' '+#!/bin/bash' "+$ua_note" \
			'+echo "probe: the check it stands on -- PASS"' '+echo "probe: another -- NOT ASKED"' '+exit 4'
	} > "$UA/9999-ua-widen2.patch"
	{
		printf '%s\n' 'Kind: ablation' 'Issue: #1010' 'Over: 9999-ua-widen2.patch' \
			"Takes out: nothing -- unaskedarm's probe whose first check the ablated arm breaks" \
			'Premise: ^probe: the check it stands on -- PASS$' 'Expect: ^probe: the check it stands on -- WRONG$' '' \
			'diff --git a/scripts/unasked-probe2.sh b/scripts/unasked-probe2.sh' \
			'--- a/scripts/unasked-probe2.sh' '+++ b/scripts/unasked-probe2.sh' '@@ -1,5 +1,5 @@' ' #!/bin/bash' " $ua_note" \
			'-echo "probe: the check it stands on -- PASS"' '+echo "probe: the check it stands on -- WRONG"' \
			' echo "probe: another -- NOT ASKED"' '-exit 4' '+exit 1'
	} > "$UA/9999-ua-premise.patch"
	ua_run() {	# NAME ABLATE-ARGUMENT...
		local n=$1
		shift
		UROS_ABLATE_DIR="$UA/$n" UROS_ABLATE_REF_BUILD="$BUILD" \
			"$REPO/scripts/ablate.sh" --boots 1 --accel tcg "$@" > "$UA/$n.out" 2>&1
		echo $? > "$UA/$n.rc"
	}
	ua_run arms --ab "$UA/9999-ua-arms.patch" &
	ua_pids=$!
	ua_run alone "$UA/9999-ua-arms.patch" &
	ua_pids="$ua_pids $!"
	ua_run premise --ab "$UA/9999-ua-premise.patch" &
	ua_pids="$ua_pids $!"
	# shellcheck disable=SC2086
	wait $ua_pids
	ua_rows() {	# NAME: its rows, ARM=VERDICT
		tail -n +2 "$UA/$1/ablate.csv" 2>/dev/null | awk -F, '{print $6 "=" $13}' | paste -sd';' -
	}
	while IFS='|' read -r n want_rc want_rows what; do
		r=$(cat "$UA/$n.rc" 2>/dev/null)
		rows=$(ua_rows "$n")
		if [ -z "$rows" ]; then
			say "unaskedarm $n" "ablate.sh wrote no row (status ${r:-none}, $UA/$n.out)" "NOT ASKED"
		elif [ "$r" = "$want_rc" ] && [ "$rows" = "$want_rows" ]; then
			say "unaskedarm $n" "$what: $rows, exit $r" PASS
		else
			say "unaskedarm $n" "$what: $rows, exit $r, where $want_rows, exit $want_rc, is asked ($UA/$n.out)" WRONG
		fi
	done <<-EOF
	arms|4|fixed=NOT ASKED;ablated=NOT ASKABLE|a check NOT ASKED in both arms
	alone|4|ablated=NOT ASKED|a check NOT ASKED in the ablated arm, run alone
	premise|0|fixed=PASSED;ablated=CAUGHT|a check NOT ASKED beside the one its Premise: names
	EOF
	ua_said() {	# NAME: what a sweep says of that run
		"$REPO/scripts/ci/sweep-verdict.sh" "$(cat "$UA/$1.rc")" "$UA/$1.out"
	}
	if [ -z "$(ua_rows alone)" ] || [ -z "$(ua_rows arms)" ] || [ -z "$(ua_rows premise)" ]; then
		say "unaskedarm job" "a run has no row, so what a sweep says of it could not be looked at" "NOT ASKED"
	elif [[ $(ua_said alone) == "1 not askable: a check of its script said NOT ASKED "* ]] &&
	     [[ $(ua_said arms) == "1 not askable: a check of its script said NOT ASKED "* ]] &&
	     [[ $(ua_said premise) == "0 CAUGHT, caught 1 of 1, by: "* ]]; then
		say "unaskedarm job" "a sweep says of both runs that were not asked that a check of theirs was NOT ASKED, and of the one that was that it was caught" PASS
	else
		say "unaskedarm job" "a sweep says \"$(ua_said alone)\" and \"$(ua_said arms)\" of the runs that were not asked, and \"$(ua_said premise)\" of the one that was ($UA)" WRONG
	fi
fi

# ── fixedarm ──────────────────────────────────────────────────────────
# #1119: what ablate.sh says of its fixed arm.  Nothing is booted or built: the
# script is asked in a repository made here, whose run-x86_64.sh and
# fbcons-readback.py say what the arm's own files do, boot/*.log for the log and
# any boot/*.fail for the status 1, and cmake, ninja and objcopy are stand-ins.
# So a patch is a file that it adds, and an arm is told by the files it has:
#   fails    the fixed boot fails inside a widen's window, before the widen's
#            line: FAILED, exit 1, the premise that it lacks said beside it.
#            It read NO PREMISE, which asks nothing of the tree;
#   lacks    it passes without the premise: NO PREMISE, exit 4, as before;
#   base     a patch over another ablation brings the fixed arm in without
#            --ab, with that one in it: the harness fails the boot for what the
#            base takes out, which passes, and the patch is caught by its own
#            line.  558-pvlock read CAUGHT for five weeks by its base's;
#   same     its Expect matches its base's line too: FAILED, exit 1;
#   other    the boot with the base in it fails, and not as the base does:
#            FAILED, exit 1;
#   without  a patch that says Fixed without: its base has it left out;
#   nowhy    and one that gives no reason is refused, 2;
#   nobase   as is one that names a patch it does not go over;
#   screen   a premise that is on a Screen: boot's wire and not in what the
#            script printed is there: PASSED;
#   quoted   and one that is a text the script is asked for, which its report
#            quotes whether it is there or not, is refused, 2;
#   stale    a catch in a boot that the harness passed says that it is one;
#   before   the older tree's fixed arm fails by the line that catches the patch
#            there: whether the newer one lost the catch is not told, where it
#            was said LOST;
#   accel    --accel '' is refused, 2, where it made no boot and ended with 0;
#   unsaid   a patch over one that is asked under one accelerator alone, and that
#            does not say so in its own header, is refused by --check, 2: the
#            sweep picks a patch's accelerators from there, and never asked it.
if wanted fixedarm; then
	FA=$OUT/fixedarm
	rm -rf "$FA"
	mkdir -p "$FA/bin" "$FA/ref" "$FA/repo/scripts" "$FA/repo/boot" "$FA/repo/ablations"
	cp "$REPO/scripts/ablate.sh" "$REPO/scripts/ablate-match.sh" "$REPO/scripts/rejoin-lines.awk" "$FA/repo/scripts/"
	cat > "$FA/repo/scripts/run-x86_64.sh" <<-'EOF'
	#!/bin/bash
	cd "$(dirname "$0")/.." || exit 2
	cat boot/*.log > "$UROS_X86_64_LOG"
	! ls boot/*.fail > /dev/null 2>&1
	EOF
	cat > "$FA/repo/scripts/fbcons-readback.py" <<-'EOF'
	import glob, os, sys
	os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
	with open(os.path.join(sys.argv[sys.argv.index("--out") + 1],
	                       "fbcons-readback.log"), "w") as wire:
	    for f in sorted(glob.glob("boot/*.log")):
	        wire.write(open(f).read())
	bad = glob.glob("boot/*.fail")
	print("the screen is", "not as asked" if bad else "as asked")
	sys.exit(1 if bad else 0)
	EOF
	printf '#!/bin/bash\nmkdir -p "$4"\n' > "$FA/bin/cmake"
	printf '#!/bin/bash\nmkdir -p "$2/export/uros/boot" && echo > "$2/export/uros/boot/mach_kernel"\n' > "$FA/bin/ninja"
	printf '#!/bin/bash\necho > "${!#}"\n' > "$FA/bin/objcopy"
	chmod +x "$FA/bin/"* "$FA/repo/scripts/run-x86_64.sh"
	printf '%s\n' 'CMAKE_GENERATOR:INTERNAL=Ninja' 'CMAKE_BUILD_TYPE:STRING=' > "$FA/ref/CMakeCache.txt"
	echo 'the boot of the tree' > "$FA/repo/boot/tree.log"
	fa_patch() {	# NAME LINE FAILS HEADER-LINE...: a patch that adds a boot's line
		local n=$1 line=$2 fails=$3 f="$FA/repo/ablations/$1.patch"
		shift 3
		{
			printf '%s\n' "$@" '' "diff --git a/boot/$n.log b/boot/$n.log" 'new file mode 100644' \
				'--- /dev/null' "+++ b/boot/$n.log" '@@ -0,0 +1 @@' "+$line"
			[ "$fails" = 0 ] || printf '%s\n' "diff --git a/boot/$n.fail b/boot/$n.fail" 'new file mode 100644' \
				'--- /dev/null' "+++ b/boot/$n.fail" '@@ -0,0 +1 @@' '+1'
		} > "$f"
	}
	fa_over() {	# NAME LINE BASE EXPECT [HEADER-LINE...]: an ablation over BASE
		local n=$1 line=$2 base=$3 expect=$4
		shift 4
		fa_patch "$n" "$line" 1 'Kind: ablation' 'Issue: #1119' 'Takes out: nothing' "Over: $base.patch" "$@" "Expect: $expect"
	}
	fa_run='Run: --entry 14 60'
	fa_patch w-fell 'panic: inside the window' 1 'Kind: widen' 'Issue: #1119' 'Holds open: a window that the tree falls into' \
		'Premise: ^the window was open$'
	fa_over a-fails 'its own defect -- WRONG' w-fell '^its own defect -- WRONG$' "$fa_run"
	fa_patch w-shut 'the window stayed shut' 0 'Kind: widen' 'Issue: #1119' 'Holds open: nothing' 'Premise: ^the window was open$'
	fa_over a-lacks 'its own defect -- WRONG' w-shut '^its own defect -- WRONG$' "$fa_run"
	fa_patch b-caught 'the defect of its base -- WRONG' 1 'Kind: ablation' 'Issue: #1119' 'Takes out: nothing' "$fa_run" \
		'Expect: ^the defect of its base -- WRONG$'
	fa_over a-base 'its own defect -- WRONG' b-caught '^its own defect -- WRONG$'
	fa_over a-same 'its own defect -- WRONG' b-caught '-- WRONG$'
	fa_patch b-other 'something else -- WRONG' 1 'Kind: ablation' 'Issue: #1119' 'Takes out: nothing' "$fa_run" \
		'Expect: ^the defect of its base -- WRONG$'
	fa_over a-other 'its own defect -- WRONG' b-other '^its own defect -- WRONG$'
	fa_over a-without 'its own defect -- WRONG' b-caught '^its own defect -- WRONG$' 'Fixed without: b-caught.patch -- it ends each boot'
	fa_over a-nowhy 'its own defect -- WRONG' b-caught '^its own defect -- WRONG$' 'Fixed without: b-caught.patch'
	fa_over a-nobase 'its own defect -- WRONG' b-caught '^its own defect -- WRONG$' 'Fixed without: b-other.patch -- it ends each boot'
	fa_patch a-screen 'its own defect -- WRONG' 1 'Kind: ablation' 'Issue: #1119' 'Takes out: nothing' 'Screen: --entry=14' \
		'Premise: ^the boot of the tree$' 'Expect: ^the screen is not as asked$'
	fa_patch a-quoted 'its own defect -- WRONG' 1 'Kind: ablation' 'Issue: #1119' 'Takes out: nothing' 'Screen: --entry=14' \
		'Screen: --expect=the boot of the tree' 'Premise: the boot of the tree' 'Expect: ^the screen is not as asked$'
	fa_patch a-stale 'a line of a good boot' 0 'Kind: ablation' 'Issue: #1119' 'Takes out: nothing' "$fa_run" \
		'Expect: ^a line of a good boot$'
	fa_patch w-kvm 'the window was open' 0 'Kind: widen' 'Issue: #1119' 'Holds open: a window under KVM' 'Accel: kvm' \
		'Premise: ^the window was open$'
	fa_over a-unsaid 'its own defect -- WRONG' w-kvm '^its own defect -- WRONG$' "$fa_run"
	fa_patch a-before 'nothing' 0 'Kind: ablation' 'Issue: #1119' 'Takes out: nothing' "$fa_run" 'Expect: ^a line of the older tree$'
	fa_git() {
		git -C "$FA/repo" -c user.name=lifecycle -c user.email=lifecycle@localhost -c commit.gpgsign=false "$@"
	}
	{
		fa_git init -q . && echo 'a line of the older tree' > "$FA/repo/boot/older.log" && fa_git add -A &&
			fa_git commit -q -m older && fa_git tag older && fa_git rm -q boot/older.log && fa_git commit -q -m newer
	} > "$FA/git.out" 2>&1
	while IFS='|' read -r n patch want_rc want_rows want opts; do
		read -r -a fa_opts <<< "$opts"
		mkdir -p "$FA/$n"
		PATH="$FA/bin:$PATH" UROS_ABLATE_DIR="$FA/$n" UROS_ABLATE_REF_BUILD="$FA/ref" UROS_ABLATE_SLOTS="" \
			"$FA/repo/scripts/ablate.sh" --whole "${fa_opts[@]/#NONE/}" "$FA/repo/ablations/$patch.patch" > "$FA/$n.out" 2>&1
		r=$?
		rows=$(tail -n +2 "$FA/$n/ablate.csv" 2>/dev/null | awk -F, '{print $6 "=" $13}' | paste -sd';' -)
		if [ ! -s "$FA/git.out" ] && [ "$r" = "$want_rc" ] && [ "$rows" = "$want_rows" ] && grep -qF -e "$want" "$FA/$n.out"; then
			say "fixedarm $n" "${rows:-refused}, exit $r, \"$want\"" PASS
		elif [ -s "$FA/git.out" ]; then
			say "fixedarm $n" "no repository to ask in: $(head -n 1 "$FA/git.out")" "NOT ASKED"
		else
			say "fixedarm $n" "${rows:-no row}, exit $r, where ${want_rows:-no row}, exit $want_rc and \"$want\" are asked ($FA/$n.out)" WRONG
		fi
	done <<-'EOF'
	fails|a-fails|1|fixed=FAILED;ablated=CAUGHT|no line of it matches the premise: ^the window was open$|
	lacks|a-lacks|4|fixed=NO PREMISE;ablated=CAUGHT|the premise was missing in 1 of 1 fixed boot(s)|
	base|a-base|0|fixed=PASSED;ablated=CAUGHT|the harness failed it for the defect of its base, b-caught.patch: the defect of its base -- WRONG|
	same|a-same|1|fixed=FAILED;ablated=CAUGHT|the Expect matches the fixed tree: the defect of its base -- WRONG|
	other|a-other|1|fixed=FAILED;ablated=CAUGHT|fixed tree passed 0 of 1|
	without|a-without|0|fixed=PASSED;ablated=CAUGHT| + 0 patches), kernel .text|--ab
	nowhy|a-nowhy|2||Fixed without: names a base and gives its reason|--check
	nobase|a-nobase|2||Fixed without: names b-other.patch, which is no ablation that it goes over|--check
	screen|a-screen|0|fixed=PASSED;ablated=CAUGHT|by: the screen is not as asked|
	quoted|a-quoted|2||the premise is no more than that: the boot of the tree|--check
	stale|a-stale|0|ablated=CAUGHT|by a line of a boot that the harness passed: a line of a good boot|
	before|a-before|1|fixed=PASSED;ablated=NOT CAUGHT;fixed=FAILED;ablated=CAUGHT|the ablated tree caught 1 of 1 beside a fixed tree that FAILED|--ab --before older
	accel|a-stale|2||--accel takes tcg and kvm, not ''|--accel NONE
	unsaid|a-unsaid|2||a-unsaid.patch goes over w-kvm.patch, which shows something only under kvm (its Accel:)|--check
	EOF
fi

# ── hostkind ──────────────────────────────────────────────────────────
# #1184: KVM on GitHub's Intel runners, which are guests themselves, stopped at
# every boot given -overcommit cpu-pm=on, 5 of 5, and on 20/12 ran no guest
# after one, so that a sweep read eight ablations NOT CAUGHT by boots that
# printed nothing and never asked forty.  Host: physical keeps such a patch off
# a host whose processors say `hypervisor'.  Every patch whose Run: has the
# option is planned over two files in /proc/cpuinfo's place, one of a guest's
# processor and one of a physical one's, Intel's both, since
# 738-wake-without-the-store asks for Intel's as well: refused, 2, naming its
# Host:, over the first, and planned, 0, over the second -- a refusal alone
# would be another line's.  A patch that gives the option without the line is
# WRONG here, before a sweep boots it.
if wanted hostkind; then
	HK=$OUT/hostkind
	mkdir -p "$HK"
	printf 'vendor_id\t: GenuineIntel\nflags\t\t: fpu vme sse2 vmx monitor hypervisor lahf_lm\n' > "$HK/guest"
	printf 'vendor_id\t: GenuineIntel\nflags\t\t: fpu vme sse2 vmx monitor lahf_lm\n' > "$HK/physical"
	hk_patches=$(grep -l '^Run:.*cpu-pm=on' "$REPO"/ablations/*.patch)
	[ -n "$hk_patches" ] || say hostkind "no patch of ablations/ gives a guest its HLT and MWAIT" "NOT ASKED"
	for p in $hk_patches; do
		n=$(basename "$p" .patch)
		for h in guest physical; do
			UROS_ABLATE_CPUINFO="$HK/$h" UROS_ABLATE_REF_BUILD="$BUILD" \
				"$REPO/scripts/ablate.sh" --plan --accel kvm "$p" > "$HK/$n-$h.out" 2>&1
			echo $? > "$HK/$n-$h.rc"
		done
		grc=$(cat "$HK/$n-guest.rc") prc=$(cat "$HK/$n-physical.rc")
		if [ "$prc" != 0 ]; then
			say "hostkind $n" "on a physical host it was not planned either: exit $prc, $(tail -n 1 "$HK/$n-physical.out") ($HK), so a refusal on a guest would say nothing" "NOT ASKED"
		elif [ "$grc" = 2 ] && grep -q 'is asked on a host that is physical (its Host:), and this one is not' "$HK/$n-guest.out"; then
			say "hostkind $n" "refused, 2, on a host that is a guest itself, naming its Host:, and planned on one that is not" PASS
		else
			say "hostkind $n" "on a host that is a guest itself: exit $grc, $(grep -m1 -E '^ablate: (plan|.*Host:)' "$HK/$n-guest.out" | cut -c1-150) ($HK/$n-guest.out)" WRONG
		fi
	done
fi

# ── needsbuild ────────────────────────────────────────────────────────
# #988: ush-x86_64.py and ps2-input-x86_64.py type at a bundle that only a build
# configured for it starts, and the patches that run them said so in a Note at
# the most: the sweep of 20/12 gave twelve the preset's build, and each waited
# 300 s for a prompt nothing was to print and was said not to have run.  What a
# script needs is in a Needs: line of its own now, which it asks its build and
# ablate.sh asks the patch:
#   SCRIPT      over a stand-in whose cache has the options off: refused, 2,
#               naming its bundle's.  UROS_GRUB_I386_PC names no GRUB, so that
#               one which did not refuse would end at its disk, and boot
#               nothing;
#   check       a probe that runs ush-x86_64.py and has no Option: line: refused
#               by ablate.sh --check, 2, naming the option;
#   plan        and at its plan;
#   options     the same probe with the two lines: planned, 0, since a refusal
#               alone could be another line's.
if wanted needsbuild; then
	NB=$OUT/needsbuild
	mkdir -p "$NB"
	bundle_build "$NB/build" OFF
	for t in ush-x86_64.py:UROS_BUNDLE_USH ps2-input-x86_64.py:UROS_BUNDLE_PS2; do
		o=${t#*:} t=${t%%:*}
		UROS_GRUB_I386_PC="$NB/no-grub" python3 "$REPO/scripts/$t" --build "$NB/build" > "$NB/$t.out" 2>&1
		nrc=$?
		if [ $nrc = 2 ] && grep -q "was configured without .*-D$o=ON" "$NB/$t.out"; then
			say "needsbuild $t" "a build without its bundle: refused, 2, naming $o" PASS
		else
			say "needsbuild $t" "a build without its bundle: exit $nrc, $(tail -n 1 "$NB/$t.out" | cut -c1-150) ($NB/$t.out)" WRONG
		fi
	done
	cp "$REPO/ablations/README.md" "$NB/readme.new"
	echo "needsbuild probe" >> "$NB/readme.new"
	for k in without with; do
		{
			printf '%s\n' 'Kind: ablation' 'Issue: #988' \
				"Takes out: nothing -- harness-lifecycle-check.sh's probe for needsbuild, which runs ush-x86_64.py $k the options it needs"
			[ $k = without ] || printf 'Option: %s\n' -DOSFMK_BUILD_CHAR_SERVER=ON -DUROS_BUNDLE_USH=ON
			printf '%s\n' 'Script: scripts/ush-x86_64.py' 'Expect: never' ''
			diff -u --label a/ablations/README.md --label b/ablations/README.md \
				"$REPO/ablations/README.md" "$NB/readme.new" |
				sed '1i diff --git a/ablations/README.md b/ablations/README.md'
		} > "$NB/$k.patch"
	done
	nb_said='scripts/ush-x86_64.py, as the (fixed|ablated) arm has it over [0-9a-f]*, needs a build with -DOSFMK_BUILD_CHAR_SERVER=ON \(its Needs: line\), and no Option: line'
	for k in check plan; do
		"$REPO/scripts/ablate.sh" --$k "$NB/without.patch" > "$NB/$k.out" 2>&1
		nrc=$?
		if [ $nrc = 2 ] && grep -E -q "$nb_said" "$NB/$k.out"; then
			say "needsbuild $k" "a patch that runs ush-x86_64.py with no Option: line: refused by --$k, 2, naming the option" PASS
		else
			say "needsbuild $k" "a patch that runs ush-x86_64.py with no Option: line: --$k's exit $nrc, $(tail -n 1 "$NB/$k.out" | cut -c1-150) ($NB/$k.out)" WRONG
		fi
	done
	"$REPO/scripts/ablate.sh" --plan "$NB/with.patch" > "$NB/options.out" 2>&1
	nrc=$?
	if [ $nrc = 0 ]; then
		say "needsbuild options" "the same patch with the two Option: lines: planned, 0" PASS
	else
		say "needsbuild options" "the same patch with the two Option: lines: exit $nrc, $(tail -n 1 "$NB/options.out" | cut -c1-150) ($NB/options.out)" WRONG
	fi
fi

# ── handrun ───────────────────────────────────────────────────────────
# #975: 21 ablations are run by hand, with i386's harness, and their Run: line
# says how to whoever does: "i386 -- scripts/suite-i386.sh -r bundle-kvm-4".
# ablate.sh gave the line to run-x86_64.sh once both arms were built, and
# "'i386' is not a number" came back from it, a run not made, 3, in seven or
# eight of the eight jobs of each sweep of every patch.  ci/job.sh leaves them
# out of such a sweep, which merge-test-x86_64.sh -P asks; that ablate.sh
# refuses one is asked here, of the first of them, and beside it that the
# arguments given after -- are taken in the line's place: the refusal is the
# line's and not the patch's.
if wanted handrun; then
	HR=$OUT/handrun
	mkdir -p "$HR"
	hr_patch=""
	for p in "$REPO"/ablations/*.patch; do
		grep -q '^Run:[[:space:]]*[^-[:space:]]' "$p" && grep -qx 'Kind: ablation' "$p" && { hr_patch=$p; break; }
	done
	if [ -z "$hr_patch" ]; then
		say handrun "no ablation has a Run: line written for a person" "NOT ASKED"
	else
		n=$(basename "$hr_patch" .patch)
		"$REPO/scripts/ablate.sh" --plan "$hr_patch" > "$HR/line.out" 2>&1
		hrc=$?
		"$REPO/scripts/ablate.sh" --plan "$hr_patch" -- --entry 14 > "$HR/given.out" 2>&1
		grc=$?
		if [ $hrc = 2 ] && grep -q 'the Run: line is written for a person, not for run-x86_64.sh (#975): "i386' "$HR/line.out"; then
			say "handrun line" "$n, whose Run: line is a person's: refused at its plan, 2, the line said" PASS
		else
			say "handrun line" "$n, whose Run: line is a person's: exit $hrc, $(tail -n 1 "$HR/line.out" | cut -c1-150) ($HR/line.out)" WRONG
		fi
		if [ $grc = 0 ]; then
			say "handrun given" "$n given --entry 14 after --: planned, 0" PASS
		else
			say "handrun given" "$n given --entry 14 after --: exit $grc, $(tail -n 1 "$HR/given.out" | cut -c1-150) ($HR/given.out)" WRONG
		fi
	fi
fi

# ── sweepjobs ─────────────────────────────────────────────────────────
# #975: a sweep dispatched with eight jobs outgrew them: with 107 patches a job
# on 06/12 one was cut by its limit, with 114 on 13/12 three.  job.sh's plan
# says how many jobs the patches ask for, and campaign.yml's Plan step reads it:
# the step's own shell is taken from the workflow here, and run as GitHub runs
# it, bash -e, over a sweep of two patches:
#   raised  dispatched with one job, at one patch a job: two, the matrix [1,2];
#   kept    dispatched with two, at two patches a job, which ask for one: two.
if wanted sweepjobs; then
	SJ=$OUT/sweepjobs
	mkdir -p "$SJ"
	awk '/^      - name: Plan$/ { step = 1 }
	     step && /^        run: \|$/ { body = 1; next }
	     body && !/^          / && !/^$/ { exit }
	     body { print substr($0, 11) }' "$REPO/.github/workflows/campaign.yml" > "$SJ/plan.sh"
	for k in raised:1:1 kept:2:2; do
		per=${k##*:} jobs=${k%:*}
		jobs=${jobs#*:} k=${k%%:*}
		: > "$SJ/$k.output"
		(cd "$REPO" && env JOBS="$jobs" UROS_SWEEP_PER_JOB="$per" EVENT=workflow_dispatch NIGHTLY=false \
			ROUNDS= ENTRIES= SMP= MODE= ABLATE= BOOTS= MINUTES= \
			SWEEP="765-char-test-uncounted 769-merge-test-names-a-rotted-patch" \
			GITHUB_OUTPUT="$SJ/$k.output" GITHUB_STEP_SUMMARY="$SJ/$k.summary" \
			UROS_ABLATE_REF_BUILD="$BUILD" bash -e "$SJ/plan.sh") > "$SJ/$k.out" 2>&1
		jrc=$?
		if [ $jrc = 0 ] && grep -qx 'jobs=2' "$SJ/$k.output" && grep -qx 'matrix=\[1,2\]' "$SJ/$k.output"; then
			say "sweepjobs $k" "two patches at $per a job at the most, dispatched with $jobs: two jobs" PASS
		elif [ $jrc = 0 ] && [ -s "$SJ/plan.sh" ]; then
			say "sweepjobs $k" "two patches at $per a job at the most, dispatched with $jobs: $(grep -m1 '^matrix=' "$SJ/$k.output" || echo 'no matrix') ($SJ/$k.out)" WRONG
		else
			say "sweepjobs $k" "the Plan step could not be run: exit $jrc, $(tail -n 1 "$SJ/$k.out" | cut -c1-150) ($SJ/$k.out)" "NOT ASKED"
		fi
	done
fi

# ── sweepsays ─────────────────────────────────────────────────────────
# #975: what a sweep says of a patch, ci/sweep-verdict.sh's, from ablate.sh's
# exit status and its lines.  Nothing is booted or built: the lines are made
# by ablate.sh's own commands, taken from it as they are, so that one that is
# written another way there is not read here in its old words:
#   caught     the ablated boot CAUGHT beside a fixed one that PASSED, exit 0,
#              with the line that caught it (#1119);
#   missed     the ablated one NOT CAUGHT beside the same, exit 1;
#   fixed      the ablated one CAUGHT and the fixed one FAILED, exit 1, which
#              read "NOT CAUGHT, caught 1 of 1" of four patches on 27/12;
#   both       NOT CAUGHT and FAILED, exit 1: the two are said;
#   nopremise  CAUGHT beside a fixed one with NO PREMISE, exit 4;
#   nobuild    a tree that did not build, exit 3;
#   norun      a boot that the harness could not run, exit 3 too: the sweep
#              said of either "the tree did not build, or a boot could not be
#              made".
if wanted sweepsays; then
	SS=$OUT/sweepsays
	mkdir -p "$SS"
	ss_take() {	# WORDS: ablate.sh's line, or the die in it, with those words
		grep -F -m1 -- "$1" "$REPO/scripts/ablate.sh" | sed 's/^.*; \(die 3 "[^"]*"\);.*$/\1/; s/ ;;$//'
	}
	ss_boot=$(ss_take 'echo "ablate: $arm, $acc, $bsaid: $verdict (')
	ss_by=$(ss_take 'echo "ablate:   by: ')
	ss_caught=$(ss_take 'echo "ablate: ablated tree caught $caught of')
	ss_passed=$(ss_take 'echo "ablate: fixed tree passed $passed of')
	ss_premise=$(ss_take 'echo "ablate: the premise was missing in')
	ss_nobuild=$(ss_take 'die 3 "$arm: the tree does not build, ')
	ss_norun=$(ss_take 'die 3 "$arm, $acc, $bsaid: the harness could not run it')
	ss_lines() (	# ABLATED FIXED: a run of one boot an arm, with those verdicts
		# shellcheck disable=SC2034
		AB=1 acc=tcg b=1 bsaid="boot 1" ended="harness status 0" clock="" power="" rc=2 RUNDIR=$SS
		caught=0 missed=0 passed=0 failed=0 unpremised=0 unasked_fixed=0
		die() { echo "ablate: $2"; }
		case $2 in
		PASSED)	passed=1 ;;
		FAILED)	failed=1 ;;
		"NO PREMISE")	unpremised=1 ;;
		esac
		arm=ablated verdict=$1
		[ "$1" != nobuild ] || { eval "$ss_nobuild"; return; }
		arm=fixed verdict=$2
		eval "$ss_boot"
		arm=ablated verdict=$1
		case $1 in
		norun)		eval "$ss_norun"; return ;;
		CAUGHT)		caught=1 ;;
		*)		missed=1 ;;
		esac
		eval "$ss_boot"
		# shellcheck disable=SC2034
		by="its line -- WRONG"
		[ "$1" != CAUGHT ] || eval "$ss_by"
		eval "$ss_caught"
		eval "$ss_passed"
		eval "$ss_premise"
	)
	while IFS='|' read -r n ablated fixed status want; do
		ss_lines "$ablated" "$fixed" > "$SS/$n.out" 2>&1
		said=$("$REPO/scripts/ci/sweep-verdict.sh" "$status" "$SS/$n.out" 2>&1)
		# shellcheck disable=SC2053
		if [ -z "$ss_boot" ] || [ -z "$ss_by" ] || [ -z "$ss_caught" ] || [ -z "$ss_passed" ] || [ -z "$ss_premise" ] ||
		   [ -z "$ss_nobuild" ] || [ -z "$ss_norun" ]; then
			say "sweepsays $n" "a line of ablate.sh's that a sweep reads is no longer there as this check looks for it" "NOT ASKED"
		elif [[ $said == $want ]]; then
			say "sweepsays $n" "the ablated boot $ablated, the fixed one $fixed, exit $status: \"$said\"" PASS
		else
			say "sweepsays $n" "the ablated boot $ablated, the fixed one $fixed, exit $status: \"$said\" ($SS/$n.out)" WRONG
		fi
	done <<-'EOF'
	caught|CAUGHT|PASSED|0|0 CAUGHT, caught 1 of 1, by: its line -- WRONG
	missed|NOT CAUGHT|PASSED|1|1 NOT CAUGHT, caught 0 of 1
	fixed|CAUGHT|FAILED|1|1 FIXED TREE FAILED, in 1 boot(s), the ablated one caught 1 of 1
	both|NOT CAUGHT|FAILED|1|1 NOT CAUGHT, caught 0 of 1, and the FIXED TREE FAILED, in 1 boot(s)
	nopremise|CAUGHT|NO PREMISE|4|1 CAUGHT, caught 1 of 1, beside a boot that could not be asked: the fixed tree did not show the premise *
	nobuild|nobuild|not booted|3|3 not run: ablated: the tree does not build, see * (status 3)
	norun|norun|PASSED|3|3 not run to its end, after 1 boot(s): ablated, tcg, boot 1: the harness could not run it (status 2), see * (status 3)
	EOF
fi

# ── screensays ────────────────────────────────────────────────────────
# #1120: what fbcons-readback.py says of a screen.  Its rules are about what a
# screen has, which no kernel can be asked to show, so its machine is a
# stand-in, standin-screen.py: a wire and a screen of 40 columns, each a file's.
#   wraps     a text that begins on one row and ends on the next: --expect and
#             --once find it, once;
#   hidden    the same is on the screen for --absent, 1;
#   held      a screen of short rows, none long enough to look for in the log:
#             an --expect that holds is a pass, 0;
#   unheld    and one that does not is said, 1;
#   nothing   and with nothing asked, nothing was compared: 2;
#   stale     what --then-wait-for looks for was on the wire before the typing,
#             and nothing answers it: 2;
#   answered  and with an answer, 0;
#   dropped   options that the run would not look at: refused, 2.
# And of a screen that is not the wire's last lines, or not yet (#1112):
#   gone      it has lines from after a text and none from before it: nothing
#             was judged, 2, whichever way the text is asked for;
#   others    nor of what must be absent, where no line is the wire's;
#   kept      lines from both sides of a text and not the text: --absent holds, 0;
#   missing   and --expect does not, 1;
#   few       nor on a screen of a row or two, which nothing has left;
#   later     a text that the wire says once the screen is taken, one that has
#             all that is expected, and that is on the next: --absent does not
#             hold, 1;
#   mixed     a row drawn half way over another, and whole on the next: 0;
#   stray     and one that stays as it is, 1;
#   stops     --freeze is at the monitor before the wait, and stops the machine
#             within 2 ms of its text, in four runs of seven at least: the
#             others are the host's to be late.
if wanted screensays; then
	SC=$OUT/screensays
	mkdir -p "$SC/bin"
	ln -s "$REPO/scripts/standin-screen.py" "$SC/bin/qemu-system-x86_64"
	: > "$SC/none.iso"
	printf '%s\n' 'UrMach x86-64: a line on one row' \
		'a line of the wire that is longer than its screen, and goes on to the next row' > "$SC/wire"
	fold -w 40 "$SC/wire" > "$SC/screen"
	printf '%s\n' 'ok 1' 'ok 2' > "$SC/short"
	echo 'here is the answer' > "$SC/answer"
	sc_long='longer than its screen, and goes'
	sc_said='a line that the wire has'
	sc_lines() {	# FROM TO: that many lines of a log
		local i
		for ((i = $1; i <= $2; i++)); do printf 'line %02d of the log of this boot\n' "$i"; done
	}
	{ echo 'UrMach x86-64: a line on one row'; sc_lines 1 20; } > "$SC/log"
	sed "/^line 10 /a $sc_said" "$SC/log" > "$SC/logsaid"
	echo "$sc_said" > "$SC/said"
	sc_lines 11 20 > "$SC/after"
	sc_lines 6 15 > "$SC/round"
	{ sc_lines 6 10; echo "$sc_said"; sc_lines 11 15; } > "$SC/drawn"
	sc_lines 12 12 > "$SC/one"
	for ((i = 1; i <= 10; i++)); do echo "row $i, which another task draws"; done > "$SC/another"
	sed 's/^line 08 of the log/line 13 of the 08 of the/' "$SC/round" > "$SC/halfway"
	while IFS='|' read -r n wire screen next dumped answer status want opts; do
		opts=${opts//LONG/$sc_long}
		opts=${opts//SAID/$sc_said}
		IFS=, read -r -a sc_opts <<< "${opts//, /@}"
		mkdir -p "$SC/$n"
		PATH="$SC/bin:$PATH" STANDIN_WIRE="$SC/$wire" STANDIN_SCREEN="$SC/$screen" \
			STANDIN_NEXT="${next:+$SC/$next}" STANDIN_DUMPED="${dumped:+$SC/$dumped}" \
			STANDIN_ANSWER="${answer:+$SC/$answer}" \
			"$REPO/scripts/fbcons-readback.py" --build "$BUILD" --cdrom "$SC/none.iso" --out "$SC/$n" \
			--wait-for 'UrMach x86-64: a line' --budget 5 "${sc_opts[@]//@/, }" > "$SC/$n.out" 2>&1
		src=$?
		if [ $src = "$status" ] && grep -qF -- "$want" "$SC/$n.out"; then
			say "screensays $n" "${sc_opts[*]//@/, }: exit $src, \"$want\"" PASS
		else
			say "screensays $n" "${sc_opts[*]//@/, }: exit $src, $(tail -n 1 "$SC/$n.out" | cut -c1-150), where $status and \"$want\" are asked ($SC/$n.out)" WRONG
		fi
	done <<-'EOF'
	wraps|wire|screen||||0|on the wire and on one row of the screen, as asked|--expect,LONG,--once,LONG
	hidden|wire|screen||||1|the kernel printed for its log only are ON THE SCREEN|--absent,LONG
	held|wire|short||||0|PASS — the screen is as asked; comparing it with the serial log is NOT ASKED|--expect,ok 2
	unheld|wire|short||||1|expected texts are NOT ON THE SCREEN|--expect,ok 3
	nothing|wire|short||||2|nothing on screen is long enough to look for in the log — NOT ASKED|--settle,1
	stale|wire|screen||||2|and never saw 'a line on one row'|--send,x,--then-wait-for,a line on one row
	answered|wire|screen|||answer|0|distinctive rows read back off the panel appear verbatim|--send,x,--then-wait-for,the answer
	dropped-wait|wire|screen||||2|error: --then-wait-for waits for the answer|--then-wait-for,a line on one row
	dropped-expect|wire|screen||||2|error: --expect asks one look at the screen|--all-lines,--expect,LONG
	dropped-settle|wire|screen||||2|error: --settle lets the machine run on|--freeze,--settle,1
	dropped-send|wire|screen||||2|error: --send types at a machine that runs|--freeze,--send,x
	gone-expect|logsaid|after||||2|it has moved on|--settle,0.1,--expect,SAID
	gone-absent|logsaid|after||||2|it has moved on|--settle,0.1,--absent,SAID
	gone-once|logsaid|after||||2|it has moved on|--settle,0.1,--once,SAID
	others|logsaid|another||||2|or it is not the kernel's|--settle,0.1,--absent,SAID
	kept|logsaid|round||||0|on the wire and not on the screen, as asked|--settle,0.1,--absent,SAID
	missing|logsaid|round||||1|expected texts are NOT ON THE SCREEN|--settle,0.1,--expect,SAID
	few|logsaid|one||||1|expected texts are NOT ON THE SCREEN|--settle,0.1,--expect,SAID
	later|log|round|drawn|said||1|the kernel printed for its log only are ON THE SCREEN|--settle,0.1,--expect,line 15 of the log,--absent,SAID
	mixed|log|halfway|round|||0|distinctive rows read back off the panel appear verbatim|--settle,0.1
	stray|log|halfway||||1|rows are NOT in the serial log|--settle,0.1
	EOF
	for ((i = 1; i <= 7; i++)); do
		mkdir -p "$SC/stops$i"
		PATH="$SC/bin:$PATH" STANDIN_WIRE="$SC/log" STANDIN_SCREEN="$SC/round" \
			STANDIN_STOPPED="$SC/stops$i/stopped" \
			"$REPO/scripts/fbcons-readback.py" --build "$BUILD" --cdrom "$SC/none.iso" --out "$SC/stops$i" \
			--wait-for 'UrMach x86-64: a line' --budget 5 --freeze > "$SC/stops$i.out" 2>&1
	done
	cat "$SC"/stops?/stopped > "$SC/stops" 2>/dev/null
	sc_n=$(wc -l < "$SC/stops") sc_first=$(grep -c '^first ' "$SC/stops")
	sc_ms=$(awk '{ print $2 }' "$SC/stops" | sort -n | sed -n 4p)
	if [ "$sc_n" != 7 ]; then
		say "screensays stops" "$sc_n of 7 stand-ins were stopped ($SC/stops1.out)" "NOT ASKED"
	elif [ "$sc_first" = 7 ] && awk "BEGIN { exit !($sc_ms <= 2) }"; then
		say "screensays stops" "--freeze: at the monitor before the wait, and the stop $sc_ms ms after the text at the fourth of seven" PASS
	else
		say "screensays stops" "--freeze: at the monitor before the wait in $sc_first runs of 7, and the stop $sc_ms ms after the text at the fourth, where 2 are asked ($SC/stops)" WRONG
	fi
fi

# ── scriptfiles ───────────────────────────────────────────────────────
# #975: a Script: of ablate.sh's that keeps files keeps them beside its arm's
# log, which it is told in UROS_X86_64_LOG: that is what a sweep's job uploads.
# This script and census-release-check.sh kept theirs in the home directory,
# which stayed on the runner, and boot-log-disk-x86_64.sh in the arm's build,
# which ablate.sh takes away as it ends: 36 of the .out files of the sweep of
# 22/11 name files that nobody has.  Each is run as ablate.sh runs it, but with a
# home of this check's own and a qemu that does not start, and is asked for a
# directory beside that log and for nothing at home.  boot-log-disk's image and
# disks are to be in the build all the same: they are two hundred megabytes.
if wanted scriptfiles; then
	SF=$OUT/scriptfiles
	mkdir -p "$SF/home"
	no_qemu "$SF/bin"
	sf_builds=$(ls "$BUILD/log-disk" 2>/dev/null)
	for k in "lifecycle harness-lifecycle-check.sh --only sweepsays" \
		"census-release census-release-check.sh" "log-disk boot-log-disk-x86_64.sh"; do
		read -r dir tool args <<< "$k"
		# shellcheck disable=SC2086
		HOME=$SF/home PATH=$SF/bin:$PATH UROS_X86_64_LOG=$SF/arm.log \
			timeout 300 "$REPO/scripts/$tool" $args > "$SF/$dir.out" 2>&1
		rc=$?
		left=""
		[ -d "$SF/arm-$dir" ] || left="; no directory of its own beside the arm's log"
		[ ! -e "$SF/home/uros-tests" ] ||
			left="$left; at home: $(cd "$SF/home/uros-tests" && ls -d ./*/* | tr '\n' ' ')"
		rm -rf "$SF/home/uros-tests"
		if [ -n "$left" ]; then
			say "scriptfiles $tool" "as a Script:, told its arm's log, it ended by $rc$left ($SF/$dir.out)" WRONG
		else
			say "scriptfiles $tool" "as a Script:, its files beside its arm's log, and none at home" PASS
		fi
	done
	sf_beside=$(find "$SF/arm-log-disk" -name '*.img' -o -name '*.iso' -o -name 'log-after-*' 2>/dev/null | wc -l)
	sf_built=0
	for d in "$BUILD"/log-disk/*/; do
		[ -d "$d" ] || continue
		grep -qxF "$(basename "$d")" <<< "$sf_builds" && continue
		sf_built=$((sf_built + $(find "$d" -name '*.img' -o -name '*.iso' | wc -l)))
		drop_images "$d"
		rmdir "$d" 2>/dev/null
	done
	drop_images "$SF/arm-log-disk"
	if [ "$sf_beside" != 0 ]; then
		say "scriptfiles images" "boot-log-disk-x86_64.sh left $sf_beside images beside its arm's log, where a sweep's job would upload them" WRONG
	elif [ "$sf_built" = 0 ]; then
		say "scriptfiles images" "boot-log-disk-x86_64.sh made no image: $(tail -n 1 "$SF/log-disk.out" | cut -c1-150) ($SF/log-disk.out)" "NOT ASKED"
	else
		say "scriptfiles images" "boot-log-disk-x86_64.sh's image and disks, $sf_built files, in the build and not beside its arm's log" PASS
	fi
fi

# ── jobattempt ────────────────────────────────────────────────────────
# #975: a job that failed is run again under the same run and the same number,
# and what it uploads must not take the first attempt's place, which holds what
# it had failed on.  The step that names its files is taken from campaign.yml, as
# sweepjobs takes the Plan step, and run as GitHub runs it, bash -e; and the
# upload is to use that name, and to replace nothing.
if wanted jobattempt; then
	JA=$OUT/jobattempt
	mkdir -p "$JA"
	awk '/^      - name: Say what the job found$/ { step = 1 }
	     step && /^        run: \|$/ { body = 1; next }
	     body && !/^          / && !/^$/ { exit }
	     body { print substr($0, 11) }' "$REPO/.github/workflows/campaign.yml" > "$JA/found.sh"
	sed -n '/uses: actions\/upload-artifact/,/^      - name:/p' "$REPO/.github/workflows/campaign.yml" > "$JA/upload.yml"
	for k in 1:campaign-job-3-arch 2:campaign-job-3-arch-attempt-2; do
		n=${k%%:*}
		: > "$JA/$n.output"
		(cd "$JA" && env JOB_INDEX=3-arch GITHUB_RUN_ATTEMPT="$n" GITHUB_OUTPUT="$JA/$n.output" \
			GITHUB_STEP_SUMMARY="$JA/$n.summary" bash -e "$JA/found.sh") > "$JA/$n.out" 2>&1
		rc=$?
		if [ $rc != 0 ] || [ ! -s "$JA/found.sh" ]; then
			say "jobattempt $n" "campaign.yml's step that says what the job found could not be run: exit $rc, $(tail -n 1 "$JA/$n.out" | cut -c1-150) ($JA/$n.out)" "NOT ASKED"
		elif grep -qx "artifact=${k#*:}" "$JA/$n.output"; then
			say "jobattempt $n" "attempt $n of job 3-arch keeps its files as ${k#*:}" PASS
		else
			say "jobattempt $n" "attempt $n of job 3-arch keeps its files as $(sed -n 's/^artifact=//p' "$JA/$n.output"), and not as ${k#*:}" WRONG
		fi
	done
	if grep -qxF '          name: ${{ steps.found.outputs.artifact }}' "$JA/upload.yml" &&
	   ! grep -q '^          overwrite: *true' "$JA/upload.yml"; then
		say "jobattempt upload" "the upload uses the name that the step says, and replaces nothing" PASS
	else
		say "jobattempt upload" "the upload does not use the name that the step says, or takes another's place: $(grep -E '^          (name|overwrite):' "$JA/upload.yml" | tr -s ' ' | tr '\n' ',')" WRONG
	fi
fi

# ── sweepaccels ───────────────────────────────────────────────────────
# #975: job.txt said "accelerators: tcg" of a sweep that made 173 of its boots
# under KVM, for the Accel: lines of its patches.  A sweep of two, one with such
# a line, whose configure fails as jobfail's does, once job.txt is begun.
if wanted sweepaccels; then
	SA=$OUT/sweepaccels
	mkdir -p "$SA/build"
	echo "CMAKE_HOME_DIRECTORY:INTERNAL=/nonexistent/sweepaccels" > "$SA/build/CMakeCache.txt"
	UROS_BUILD_DIR=$SA/build UROS_ABLATE_REF_BUILD=$BUILD timeout 300 "$REPO/scripts/ci/job.sh" --no-install \
		--sweep "765-char-test-uncounted 769-merge-test-names-a-rotted-patch" --out "$SA/job" > "$SA/job.out" 2>&1
	rc=$?
	sa_said=$(sed -n 's/^kvm: .*; accelerators: //p' "$SA/job/job.txt" 2>/dev/null)
	if [ $rc != 3 ] || [ -z "$sa_said" ]; then
		say sweepaccels "job.sh wrote no job.txt that names accelerators: exit $rc, $(tail -n 1 "$SA/job.out" | cut -c1-150) ($SA/job.out)" "NOT ASKED"
	elif [ "$sa_said" = "kvm of 1 patch(es); tcg of 1 patch(es)" ]; then
		say sweepaccels "a sweep of two patches, one with an Accel: line: \"$sa_said\"" PASS
	else
		say sweepaccels "a sweep of two patches, one with \"Accel: kvm\": job.txt says \"$sa_said\"" WRONG
	fi
fi

echo "lifecycle: $pass PASS, $wrong WRONG, $unasked NOT ASKED -- $OUT"
[ $wrong = 0 ] || exit 1
# #1010: and a check NOT ASKED is not a pass either, as this file's header and
# the boot scripts beside it say.
[ $unasked = 0 ] || exit 4
exit 0
